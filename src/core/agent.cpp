#include "core/agent.hpp"

#include <algorithm>
#include <future>
#include <mutex>

namespace ode {
namespace {

constexpr int max_rounds_without_user = 200;
constexpr std::size_t max_parallel_tools = 4;

void take_steering(agent_events& events, std::vector<std::string>& steering) {
    if (events.take_steering) {
        for (auto& note : events.take_steering()) steering.push_back(std::move(note));
    }
}

std::string stop_text(stop_reason stop) {
    switch (stop) {
        case stop_reason::max_tokens: return "The reply hit the output token limit.";
        case stop_reason::refusal: return "The model declined to continue.";
        default: return {};
    }
}

} // namespace

agent::agent(provider& model_provider, std::vector<tool> tools, permission_rules& rules, fs::path root,
             agent_hooks hooks)
    : provider_(model_provider), tools_(std::move(tools)), rules_(rules), root_(std::move(root)), hooks_(std::move(hooks)) {}

const tool* agent::find_tool(std::string_view name) const {
    return tools_.find(name);
}

model_request agent::request() const {
    model_request r;
    r.model = model;
    r.system = system;
    r.messages = projection().messages;
    r.max_tokens = std::clamp<std::size_t>(context_window / 8, 1, 16384);
    for (const auto& t : tools_.model_tools()) r.tools.push_back({t.name, t.description, t.schema});
    return r;
}

context_projection agent::projection() const {
    return project_context(messages, executions_, checkpoints_, context_settings, prefer_receipts_);
}

void agent::restore_session(loaded_session state) {
    messages = std::move(state.messages);
    executions_ = std::move(state.executions);
    checkpoints_ = std::move(state.checkpoints);
    prefer_receipts_ = state.prefer_receipts;
    refresh_context_size();
}

void agent::refresh_context_size() {
    usage_baseline_.reset();
    context_tokens = estimate_input_tokens(request());
}

std::size_t agent::budget_input(std::size_t estimated) const {
    if (!usage_baseline_) return estimated;
    const auto [actual, baseline] = *usage_baseline_;
    return estimated >= baseline ? actual + (estimated - baseline) : actual - std::min(actual, baseline - estimated);
}

model_reply agent::send(const model_request& request, stream_events stream, agent_events& events,
                        cancel_token& cancel, std::chrono::steady_clock::time_point build_started, bool compact) {
    if (!events.request_finished) return provider_.send(request, stream, cancel);

    using clock = std::chrono::steady_clock;
    using milliseconds = std::chrono::milliseconds;
    const auto started = clock::now();
    const auto build_elapsed = std::chrono::duration_cast<milliseconds>(started - build_started);
    const auto elapsed = [&] { return std::chrono::duration_cast<milliseconds>(clock::now() - started); };
    std::optional<milliseconds> first_output;
    const auto record_first = [&](std::string_view output) {
        if (!output.empty() && !first_output) first_output = elapsed();
    };
    stream_events timed;
    timed.text = [&](std::string_view text) {
        record_first(text);
        if (stream.text) stream.text(text);
    };
    timed.thinking = [&](std::string_view text, std::string_view signature) {
        record_first(text);
        if (stream.thinking) stream.thinking(text, signature);
    };
    timed.tool_started = [&](const std::string& name) {
        record_first(name);
        if (stream.tool_started) stream.tool_started(name);
    };
    timed.tool_arguments = [&](const std::string& name, std::string_view delta) {
        if (stream.tool_arguments) stream.tool_arguments(name, delta);
    };
    auto reply = provider_.send(request, timed, cancel);
    events.request_finished({build_elapsed, elapsed(), first_output, compact, reply.timing});
    return reply;
}

void agent::append(message m) {
    if (log) {
        const bool has_results = std::ranges::any_of(m.blocks, [](const block& b) { return b.type == block::kind::tool_result; });
        log->append_message(m, has_results);
    }
    messages.push_back(std::move(m));
}

turn_result agent::run(std::string user_text, agent_events& events, cancel_token& cancel, turn_options options) {
    auto result = run_turn(std::move(user_text), events, cancel, options);
    if (events.turn_finished) events.turn_finished(result);
    return result;
}

turn_result agent::run_turn(std::string user_text, agent_events& events, cancel_token& cancel, turn_options options) {
    std::string hook_context;
    if (hooks_.prompt) {
        auto v = hooks_.prompt(user_text, cancel);
        if (events.notice && !v.warning.empty()) events.notice(v.warning);
        if (!v.allow) return {stop_reason::error, v.message.empty() ? "Prompt blocked by hook" : v.message};
        hook_context = std::move(v.additional_context);
    }
    const auto active_begin = messages.size();
    bool auto_compact_failed = false;
    std::optional<std::size_t> attempted_at;
    const auto compact_if_needed = [&](model_request& pending, std::size_t upcoming, bool force = false) {
        if (cancel.cancelled()) return false;
        context_tokens = budget_input(estimate_input_tokens(pending));
        const auto budget = context_tokens + upcoming + pending.max_tokens + context_window / 20;
        if (auto_compact_ratio <= 0 || (!force && (auto_compact_failed || attempted_at == messages.size() ||
            static_cast<double>(budget) <= static_cast<double>(context_window) * auto_compact_ratio))) return true;
        attempted_at = messages.size();
        const auto checkpoints_before = checkpoints_.size();
        const auto receipts_before = prefer_receipts_;
        const auto target = force ? std::size_t{} : static_cast<std::size_t>(context_window * auto_compact_ratio);
        const auto result = compact_history(events, cancel, {}, active_begin, target, upcoming);
        if (result.stop == stop_reason::cancelled || cancel.cancelled()) return false;
        if (result.stop == stop_reason::end_turn) {
            if (checkpoints_.size() != checkpoints_before || prefer_receipts_ != receipts_before) {
                pending = request();
                if (events.compacted) events.compacted();
            }
        } else {
            auto_compact_failed = true;
            if (events.notice) events.notice("自动压缩失败，继续使用原上下文");
        }
        return true;
    };

    message user{message::role::user, {}};
    if (!pending_note_.empty()) user.blocks.push_back(block::make_text(pending_note_));
    user.blocks.push_back(block::make_text(std::move(user_text)));
    if (!hook_context.empty()) user.blocks.push_back(block::make_text(std::move(hook_context)));
    // Include the prompt in the budget without making it eligible for summarization.
    {
        auto initial = request();
        if (!compact_if_needed(initial, estimate_tokens(user))) return {stop_reason::cancelled, "Cancelled."};
    }
    pending_note_.clear();
    append(std::move(user));
    turn_backup local_backup;
    auto& backup = options.shared_backup ? *options.shared_backup : local_backup;
    const auto keep_backup = [&] {
        if (!local_backup.originals.empty()) backups_.push_back(std::move(local_backup));
    };
    const auto finish = [&](turn_result r) {
        keep_backup();
        context_tokens = budget_input(estimate_input_tokens(request()));
        return r;
    };

    bool stop_hook_active = false;
    bool overflow_retried = false;
    for (int round = 0; round < max_rounds_without_user; ++round) {
        const auto build_started = std::chrono::steady_clock::now();
        auto pending = request();
        if (round != 0 && !compact_if_needed(pending, 0)) return finish({stop_reason::cancelled, "Cancelled."});
        if (events.request_started) events.request_started();
        stream_events stream;
        stream.text = events.text;
        std::map<std::string, std::size_t> argument_bytes;
        if (events.tool_preparing) {
            stream.tool_started = [&, preparing = events.tool_preparing](const std::string& name) {
                argument_bytes[name] = 0;
                preparing(name);
            };
        }
        if (events.tool_argument_progress) {
            stream.tool_arguments = [&, progress = events.tool_argument_progress](const std::string& name, std::string_view delta) {
                argument_bytes[name] += delta.size();
                progress(name, argument_bytes[name]);
            };
        }
        stream.thinking = [&events](std::string_view text, std::string_view sig) {
            if (events.thinking) events.thinking(text, sig);
        };
        const auto estimated = estimate_input_tokens(pending);
        auto reply = send(pending, std::move(stream), events, cancel, build_started);
        if (reply.tokens.context()) {
            total.input += reply.tokens.input;
            total.output += reply.tokens.output;
            total.cache_read += reply.tokens.cache_read;
            total.cache_write += reply.tokens.cache_write;
            if (reply.complete && (reply.tokens.input || reply.tokens.cache_read || reply.tokens.cache_write)) {
                usage_baseline_ = {{reply.tokens.context(), estimated + estimate_tokens(reply.content)}};
            }
            context_tokens = reply.tokens.context();
            if (events.usage_updated) events.usage_updated(reply.tokens);
        }
        if (reply.context_overflow && !overflow_retried && !cancel.cancelled() && reply.content.blocks.empty()) {
            overflow_retried = true;
            const auto before = checkpoints_.size();
            const auto receipts_before = prefer_receipts_;
            if (!compact_if_needed(pending, 0, true)) return finish({stop_reason::cancelled, "Cancelled."});
            if (before != checkpoints_.size() || receipts_before != prefer_receipts_) continue;
        }
        if (!reply.complete || (reply.output_limited && !reply.content.tool_uses().empty())) {
            // Keep what the user already saw, but never execute tool calls from a truncated reply.
            const auto shown = reply.content.plain_text();
            if (!shown.empty()) append(message{message::role::assistant, {block::make_text(shown + "\n[reply interrupted]")}});
            if (reply.output_limited && !cancel.cancelled()) {
                pending = request();
                if (!compact_if_needed(pending, 0, true)) return finish({stop_reason::cancelled, "Cancelled."});
            }
            if (cancel.cancelled() || reply.stop == stop_reason::cancelled) return finish({stop_reason::cancelled, reply.error});
            if (reply.complete && reply.output_limited) return finish({stop_reason::max_tokens, stop_text(stop_reason::max_tokens)});
            return finish({stop_reason::error, reply.error});
        }
        append(reply.content);
        if (reply.stop == stop_reason::max_tokens || reply.output_limited) {
            pending = request();
            if (!compact_if_needed(pending, 0, true)) return finish({stop_reason::cancelled, "Cancelled."});
        }

        std::vector<std::string> steering;
        take_steering(events, steering);
        if (reply.stop != stop_reason::tool_use) {
            if (cancel.cancelled()) return finish({stop_reason::cancelled, "Cancelled."});
            if (steering.empty() && hooks_.stop && reply.stop == stop_reason::end_turn) {
                auto v = hooks_.stop(stop_hook_active, cancel);
                if (events.notice && !v.warning.empty()) events.notice(v.warning);
                if (cancel.cancelled()) return finish({stop_reason::cancelled, "Cancelled."});
                if (!v.allow) {
                    stop_hook_active = true;
                    steering.push_back(v.message.empty() ? "Continue working as requested by the Stop hook." : std::move(v.message));
                }
            }
            if (steering.empty()) return finish({reply.stop, stop_text(reply.stop)});
            message next{message::role::user, {}};
            for (auto& s : steering) next.blocks.push_back(block::make_text(std::move(s)));
            append(std::move(next));
            continue;
        }

        message results{message::role::user, {}};
        run_tools(reply.content, events, cancel, results, backup, options.allowed_tools, steering);
        take_steering(events, steering);
        for (auto& s : steering) {
            results.blocks.push_back(block::make_text("[The user added while you were working]\n" + s));
        }
        append(std::move(results));
        if (cancel.cancelled()) {
            return finish({stop_reason::cancelled, "Cancelled."});
        }
    }
    return finish({stop_reason::error,
                   "Stopped after " + std::to_string(max_rounds_without_user) + " rounds without user input."});
}

void agent::run_tools(const message& reply, agent_events& events, cancel_token& cancel, message& results,
                      turn_backup& backup, std::span<const std::string> allowed_tools, std::vector<std::string>& steering) {
    const auto calls = reply.tool_uses();
    const auto write_target_for = [&](const tool* t, const block& call) -> std::optional<write_target> {
        if (!t || !t->parallel_file_write || !tool_input_error(*t, call.input).empty()) return std::nullopt;
        {
            std::lock_guard lock(permission_mutex_);
            if (rules_.check(*t, call.input, root_, allowed_tools) != verdict::allow) return std::nullopt;
        }
        return parallel_write_target(root_, resolve(root_, call.input.at("file_path").get_ref<const std::string&>()));
    };

    std::size_t i = 0;
    while (i < calls.size()) {
        if (cancel.cancelled()) {
            commit_tool(*calls[i], {"[Interrupted by the user]", true, {}, {}, {}, tool_result_status::cancelled}, results, events);
            ++i;
            continue;
        }
        std::size_t end = i + 1;
        const auto* first = find_tool(calls[i]->name);
        const bool file_writes = first && first->access == tool_access::write;
        if (first && first->access == tool_access::read) {
            while (end < calls.size() && end - i < max_parallel_tools) {
                const auto* t = find_tool(calls[end]->name);
                if (!t || t->access != tool_access::read) break;
                ++end;
            }
        } else if (file_writes && !hooks_.pre_tool && !hooks_.post_tool) {
            if (auto target = write_target_for(first, *calls[i])) {
                std::vector<write_target> targets{std::move(*target)};
                while (end < calls.size() && end - i < max_parallel_tools) {
                    auto next = write_target_for(find_tool(calls[end]->name), *calls[end]);
                    if (!next || !std::ranges::all_of(targets, [&](const write_target& prior) {
                        return independent_write_targets(prior, *next);
                    })) break;
                    targets.push_back(std::move(*next));
                    ++end;
                }
            }
        }
        if (first && first->access != tool_access::read) {
            take_steering(events, steering);
            if (!steering.empty()) {
                for (; i < calls.size(); ++i) {
                    commit_tool(*calls[i], {"Skipped because the user added instructions. Reconsider this call using the new instructions.",
                                           true, {}, {}, {}, tool_result_status::cancelled}, results, events);
                }
                break;
            }
        }
        if (end - i == 1) {
            auto out = run_one(*calls[i], events, cancel, backup, seen_, allowed_tools);
            commit_tool(*calls[i], std::move(out), results, events);
        } else {
            run_tool_batch(std::span(calls).subspan(i, end - i), events, cancel, results, backup, allowed_tools, file_writes);
        }
        i = end;
    }
}

void agent::commit_tool(const block& call, tool_output out, message& results, agent_events& events) {
    const auto* t = find_tool(call.name);
    tool_execution_record record{call.id, call.name, call.input, classify_tool_result(out), std::move(out.text),
                                 std::move(out.summary), std::move(out.detail), out.elapsed, 0, {}, 0,
                                 t && t->access == tool_access::read && !t->delegates_tool_permissions, out.exit_code};
    record.raw_bytes = out.raw_bytes.value_or(record.raw_text.size());
    const auto assistant_index = messages.size() - 1;
    if (log && !log->append_execution(assistant_index, record) && events.notice)
        events.notice("Could not save tool execution to the session log.");
    results.blocks.push_back(block::make_tool_result(call.id, record.raw_text, record.failed()));
    auto id = record.call_id;
    const auto [it, inserted] = executions_[assistant_index].try_emplace(std::move(id), std::move(record));
    if (inserted && events.tool_completed) events.tool_completed(it->second);
}

void agent::run_tool_batch(std::span<const block* const> calls, agent_events& events, cancel_token& cancel,
                           message& results, turn_backup& backup, std::span<const std::string> allowed_tools,
                           bool file_writes, std::span<tool_output> outputs,
                           std::optional<std::chrono::steady_clock::time_point> deadline) {
    // Each call records its own file stamps and backups until its result is collected.
    std::mutex callback_mutex;
    agent_events serial = events;
    const auto serialize = [&callback_mutex](auto& callback) {
        return [&callback_mutex, &callback](auto&&... args) {
            std::lock_guard lock(callback_mutex);
            return callback(std::forward<decltype(args)>(args)...);
        };
    };
    if (events.tool_started) serial.tool_started = serialize(events.tool_started);
    if (events.tool_finished) serial.tool_finished = serialize(events.tool_finished);
    if (events.tool_completed) serial.tool_completed = serialize(events.tool_completed);
    if (events.tool_progress) serial.tool_progress = serialize(events.tool_progress);
    if (events.notice) serial.notice = serialize(events.notice);
    if (events.ask) serial.ask = serialize(events.ask);

    std::vector<std::map<fs::path, file_stamp>> stamps(calls.size());
    std::vector<turn_backup> backups(calls.size());
    if (file_writes) {
        for (std::size_t i = 0; i < calls.size(); ++i) {
            const auto path = resolve(root_, calls[i]->input.at("file_path").get_ref<const std::string&>());
            if (const auto prior = seen_.find(path); prior != seen_.end()) stamps[i].insert(*prior);
        }
    }
    std::vector<std::future<tool_output>> pending;
    pending.reserve(calls.size());
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const auto run = [&, i] {
            if (cancel.cancelled()) return tool_output{"[Interrupted by the user]", true, {}, {}, {}, tool_result_status::cancelled};
            return run_one(*calls[i], serial, cancel, backups[i], stamps[i], allowed_tools, deadline, outputs.empty());
        };
        // A deferred call still returns a result if the system cannot start another thread.
        pending.push_back(std::async(std::launch::async | std::launch::deferred, run));
    }
    for (std::size_t i = 0; i < calls.size(); ++i) {
        auto out = pending[i].get();
        if (outputs.empty()) commit_tool(*calls[i], std::move(out), results, serial);
        else outputs[i] = std::move(out);
        for (auto& [path, original] : backups[i].originals) backup.remember(path, std::move(original));
        for (const auto& [path, stamp] : stamps[i]) seen_[path] = stamp;
    }
}

std::vector<tool_output> agent::invoke_tool_batch(const std::vector<tool_invocation>& requests,
                                                  agent_events& events, cancel_token& cancel,
                                                  turn_backup& backup, std::map<fs::path, file_stamp>& seen,
                                                  std::span<const std::string> allowed_tools,
                                                  std::optional<std::chrono::steady_clock::time_point> deadline) {
    std::vector<tool_output> outputs(requests.size());
    std::size_t begin = 0;
    while (begin < requests.size()) {
        if (cancel.cancelled()) {
            outputs[begin++] = {"[Interrupted by the user]", true, "已取消", {}};
            continue;
        }
        if (requests[begin].name == "codemode") {
            outputs[begin++] = {"CodeMode scripts cannot invoke codemode recursively.", true, "拒绝递归", {}};
            continue;
        }
        const auto* first = find_tool(requests[begin].name);
        std::size_t end = begin + 1;
        const bool file_writes = first && first->access == tool_access::write;
        const bool mcp_calls = requests[begin].name.starts_with("mcp__");
        if (first && first->access == tool_access::read) {
            while (end < requests.size() && end - begin < max_parallel_tools) {
                const auto* next = find_tool(requests[end].name);
                if (!next || next->access != tool_access::read || requests[end].name == "codemode") break;
                ++end;
            }
        } else if (mcp_calls) {
            while (end < requests.size() && end - begin < max_parallel_tools &&
                   requests[end].name.starts_with("mcp__") && find_tool(requests[end].name)) ++end;
        } else if (file_writes && !hooks_.pre_tool && !hooks_.post_tool) {
            std::vector<write_target> targets;
            const auto target_for = [&](std::size_t index) -> std::optional<write_target> {
                const auto* candidate = find_tool(requests[index].name);
                if (!candidate || !candidate->parallel_file_write ||
                    !tool_input_error(*candidate, requests[index].input).empty()) return std::nullopt;
                {
                    std::lock_guard lock(permission_mutex_);
                    if (rules_.check(*candidate, requests[index].input, root_, allowed_tools) != verdict::allow) return std::nullopt;
                }
                const auto path = requests[index].input.value("file_path", std::string{});
                if (path.empty()) return std::nullopt;
                return parallel_write_target(root_, resolve(root_, path));
            };
            if (auto target = target_for(begin)) {
                targets.push_back(std::move(*target));
                while (end < requests.size() && end - begin < max_parallel_tools) {
                    auto next = target_for(end);
                    if (!next || !std::ranges::all_of(targets, [&](const write_target& prior) {
                            return independent_write_targets(prior, *next);
                        })) break;
                    targets.push_back(std::move(*next));
                    ++end;
                }
            }
        }

        if (end - begin == 1) {
            const auto call = block::make_tool_use(std::to_string(begin), requests[begin].name, requests[begin].input);
            outputs[begin] = run_one(call, events, cancel, backup, seen, allowed_tools, deadline, false);
        } else {
            std::vector<block> blocks;
            std::vector<const block*> calls;
            blocks.reserve(end - begin);
            calls.reserve(end - begin);
            for (std::size_t i = begin; i < end; ++i) {
                blocks.push_back(block::make_tool_use(std::to_string(i), requests[i].name, requests[i].input));
            }
            for (const auto& call : blocks) calls.push_back(&call);
            message ignored;
            run_tool_batch(calls, events, cancel, ignored, backup, allowed_tools, file_writes,
                           std::span(outputs).subspan(begin, end - begin), deadline);
        }
        begin = end;
    }
    return outputs;
}

tool_output agent::run_one(const block& call, agent_events& events, cancel_token& cancel, turn_backup& backup,
                           std::map<fs::path, file_stamp>& seen, std::span<const std::string> allowed_tools,
                           std::optional<std::chrono::steady_clock::time_point> deadline, bool declared_call) {
    const auto* t = find_tool(call.name);
    if (!t) return {"Unknown tool: " + call.name, true, "未知工具", {}};
    return run_tool(*t, call.input, events, cancel, &backup, seen, allowed_tools, deadline,
                    !declared_call || !events.tool_completed);
}

tool_output agent::run_tool(const tool& t, const json& input, agent_events& events, cancel_token& cancel,
                            turn_backup* backup, std::map<fs::path, file_stamp>& seen,
                            std::span<const std::string> allowed_tools,
                            std::optional<std::chrono::steady_clock::time_point> deadline, bool notify_legacy) {
    if (deadline && std::chrono::steady_clock::now() >= *deadline)
        return {"CodeMode execution deadline exceeded", true, "timeout", {}, {}, tool_result_status::timeout};
    if (auto error = tool_input_error(t, input); !error.empty()) return {std::move(error), true, "参数错误", {}};
    tool_output out;
    const auto blocked = [&](std::string reason, tool_result_status status = tool_result_status::error) {
        tool_output denied{std::move(reason), true, "已拒绝", {}, {}, status};
        if (events.tool_started) events.tool_started(t, input);
        if (notify_legacy && events.tool_finished) events.tool_finished(t, input, denied);
        return denied;
    };
    auto hook = hooks_.pre_tool ? hooks_.pre_tool(t, input, cancel) : hook_verdict{};
    if (events.notice && !hook.warning.empty()) events.notice(hook.warning);
    if (cancel.cancelled()) return blocked("[Interrupted by the user]", tool_result_status::cancelled);
    if (!hook.allow) return blocked(hook.message.empty() ? "Blocked by hook" : std::move(hook.message));

    auto permission = [&] {
        std::lock_guard lock(permission_mutex_);
        return rules_.check(t, input, root_, allowed_tools);
    }();
    if (permission != verdict::deny) {
        if (hook.tool_permission == hook_verdict::permission::ask) permission = verdict::ask;
        if (hook.tool_permission == hook_verdict::permission::allow) permission = verdict::allow;
    }
    switch (permission) {
        case verdict::deny:
            return blocked(rules_.mode() == permission_mode::plan
                ? "Plan mode is read-only. Describe the change instead; the user can switch modes with Shift+Tab."
                : "Denied by a permission rule.");
        case verdict::ask: {
            const auto a = events.ask ? events.ask(t, input) : answer::no;
            if (a == answer::no) {
                return blocked("The user declined this tool call. Ask what they want instead, or try another approach.");
            }
            if (a == answer::always) {
                std::lock_guard lock(permission_mutex_);
                rules_.allow.push_back(permission_rules::always_rule(t, input));
            }
            break;
        }
        case verdict::allow: break;
    }

    if (cancel.cancelled()) return blocked("[Interrupted by the user]", tool_result_status::cancelled);
    if (events.tool_started) events.tool_started(t, input);
    auto ctx = make_context(t.access, events, cancel, backup, seen, allowed_tools,
                            t.delegates_tool_permissions, deadline);
    const auto started = std::chrono::steady_clock::now();
    try {
        out = t.run(input, ctx);
    } catch (const std::exception& e) {
        out = {std::string("Tool failed: ") + e.what(), true, "失败", {}};
    }
    out.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

    if (cancel.cancelled() && out.is_error && !out.status) out.status = tool_result_status::cancelled;
    if (notify_legacy && events.tool_finished) events.tool_finished(t, input, out);

    if (hooks_.post_tool && !cancel.cancelled()) {
        const auto post = hooks_.post_tool(t, input, out, cancel);
        if (events.notice && !post.warning.empty()) events.notice(post.warning);
        if (!post.allow && !post.message.empty()) out.text += "\n[PostToolUse hook] " + post.message;
        if (!post.additional_context.empty()) out.text += "\n" + post.additional_context;
    }
    if (!hook.additional_context.empty()) out.text += "\n" + hook.additional_context;

    return out;
}

tool_context agent::make_context(tool_access access, agent_events& events, cancel_token& cancel, turn_backup* backup,
                                 std::map<fs::path, file_stamp>& seen, std::span<const std::string> allowed_tools,
                                 bool delegates_tool_permissions,
                                 std::optional<std::chrono::steady_clock::time_point> deadline) {
    return {root_, &cancel, access == tool_access::read && !delegates_tool_permissions ? nullptr : backup,
            &seen, events.tool_progress, events.ask, allowed_tools, deadline,
            [this, access, delegates_tool_permissions, &events, &cancel, backup, &seen, allowed_tools]
            (std::string_view name, const json& input,
             std::optional<std::chrono::steady_clock::time_point> child_deadline) -> tool_output {
                if (cancel.cancelled()) return {"[Interrupted by the user]", true, "已取消", {}, {}, tool_result_status::cancelled};
                if (name == "codemode") return {"CodeMode scripts cannot invoke codemode recursively.", true, "拒绝递归", {}};
                const auto builtin = find_tool(name);
                if (!builtin) return {"Tool is unavailable: " + std::string(name), true, "不可用", {}};
                if (!delegates_tool_permissions && builtin->access > access)
                    return {"Operation exceeds the tool's declared access.", true, "已拒绝", {}};
                return run_tool(*builtin, input, events, cancel, backup, seen, allowed_tools, child_deadline);
            }, events.notice,
            [this](std::string_view query, std::size_t limit, bool activate) {
                return tools_.search(query, limit, activate);
            },
            [this](std::string_view name) -> std::optional<tool_search_result> {
                const auto* found = find_tool(name);
                if (!found || found->name == "codemode") return std::nullopt;
                return tool_search_result{found->name, found->description, found->schema};
            },
            [this, &events, &cancel, backup, &seen, allowed_tools]
            (const std::vector<tool_invocation>& calls,
             std::optional<std::chrono::steady_clock::time_point> child_deadline) {
                return invoke_tool_batch(calls, events, cancel, *backup, seen, allowed_tools, child_deadline);
            }};
}

tool_output agent::run_local(const std::function<tool_output(tool_context&)>& action,
                             agent_events& events, cancel_token& cancel) {
    turn_backup backup;
    auto ctx = make_context(tool_access::execute, events, cancel, &backup, seen_, {});
    tool_output out;
    try {
        out = action(ctx);
    } catch (const std::exception& e) {
        out = {e.what(), true, "失败", {}};
    }
    if (!backup.originals.empty()) backups_.push_back(std::move(backup));
    return out;
}

void agent::set_extensions(tool_registry tools, agent_hooks hooks) {
    tools_ = std::move(tools);
    hooks_ = std::move(hooks);
    refresh_context_size();
}

std::vector<std::string> agent::undo(std::vector<std::string>* failed) {
    if (failed) failed->clear();
    if (backups_.empty()) return {};
    auto result = restore_report(backups_.back(), root_);
    if (failed) *failed = result.failed;
    if (result.failed.empty()) backups_.pop_back();
    else {
        turn_backup remaining;
        for (const auto& [path, original] : backups_.back().originals) {
            if (std::ranges::find(result.failed, display_path(root_, path)) != result.failed.end()) {
                remaining.originals.emplace(path, original);
            }
        }
        backups_.back() = std::move(remaining);
    }
    seen_.clear();
    pending_note_ = "[The user undid your file changes from an earlier turn. Restored: ";
    for (std::size_t i = 0; i < result.restored.size(); ++i) pending_note_ += (i ? ", " : "") + result.restored[i];
    pending_note_ += ". Re-read files before editing them.]";
    return result.restored;
}

turn_result agent::compact(agent_events& events, cancel_token& cancel, std::string_view focus) {
    return compact_history(events, cancel, focus, messages.size());
}

turn_result agent::compact_history(agent_events& events, cancel_token& cancel, std::string_view focus,
                                  std::size_t protected_from, std::size_t target, std::size_t upcoming) {
    if (cancel.cancelled()) return {stop_reason::cancelled, "Cancelled."};
    const auto build_started = std::chrono::steady_clock::now();
    bool shrink_receipts = false;
    const auto commit_receipts = [&]() -> turn_result {
        if (log && !log->append({{"v", 2}, {"type", "meta"}, {"prefer_receipts", true}}))
            return {stop_reason::error, "Could not save the context projection settings."};
        prefer_receipts_ = true;
        refresh_context_size();
        return {stop_reason::end_turn, {}, true};
    };
    if (!prefer_receipts_) {
        auto r = request();
        const auto before = estimate_input_tokens(r);
        r.messages = project_context(messages, executions_, checkpoints_, context_settings, true).messages;
        const auto after = estimate_input_tokens(r);
        shrink_receipts = after < before;
        if (shrink_receipts && target && after + upcoming + r.max_tokens + context_window / 20 <= target)
            return commit_receipts();
    }
    const auto plan = prepare_compaction(messages, executions_, checkpoints_, context_settings, protected_from,
                                         context_window, model, focus, prefer_receipts_);
    if (!plan) return shrink_receipts ? commit_receipts() : turn_result{};
    if (compaction_callbacks.before_compact && !compaction_callbacks.before_compact(*plan, cancel)) {
        return cancel.cancelled() ? turn_result{stop_reason::cancelled, "Cancelled."}
                                  : turn_result{stop_reason::error, "Compaction blocked by hook."};
    }
    if (cancel.cancelled()) return {stop_reason::cancelled, "Cancelled."};
    auto reply = compaction_callbacks.summarize ? compaction_callbacks.summarize(*plan, cancel)
                                              : send(plan->request, {}, events, cancel, build_started, true);
    if (cancel.cancelled() || reply.stop == stop_reason::cancelled) return {stop_reason::cancelled, "Cancelled."};
    total.input += reply.tokens.input;
    total.output += reply.tokens.output;
    total.cache_read += reply.tokens.cache_read;
    total.cache_write += reply.tokens.cache_write;
    auto checkpoint = finish_compaction(*plan, reply);
    if (!checkpoint) return {stop_reason::error, reply.error.empty() ? "The summary was incomplete, invalid, or did not reduce context." : reply.error};
    if (log && !log->append({{"v", 2}, {"type", "compaction"}, {"begin", checkpoint->begin},
                            {"end", checkpoint->end}, {"message", to_json(checkpoint->summary)},
                            {"prefer_receipts", prefer_receipts_ || shrink_receipts}})) {
        return {stop_reason::error, "Could not save the compaction checkpoint."};
    }
    const auto position = std::ranges::lower_bound(checkpoints_, checkpoint->begin, {}, &compaction_checkpoint::begin);
    const auto added = checkpoints_.insert(position, std::move(*checkpoint));
    prefer_receipts_ = prefer_receipts_ || shrink_receipts;
    refresh_context_size();
    if (compaction_callbacks.after_compact) compaction_callbacks.after_compact(*added);
    return {stop_reason::end_turn, {}, true};
}

} // namespace ode
