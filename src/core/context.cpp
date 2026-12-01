#include "core/context.hpp"

#include <algorithm>

namespace ode {
namespace {

std::string receipt(const tool_execution_record& r) {
    json facts{{"tool", r.tool_name}, {"call_id", r.call_id}, {"status", tool_status_name(r.status)},
               {"bytes", r.raw_bytes}, {"session_seq", r.session_seq}, {"archive_ref", r.archive_ref}};
    if (r.input.is_object()) {
        for (const auto* key : {"file_path", "path", "pattern"}) {
            if (r.input.contains(key) && r.input.at(key).is_string()) facts[key] = r.input.at(key);
        }
    }
    return "[Archived tool result] " + facts.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string_view utf8_prefix(std::string_view text, std::size_t count) {
    if (text.size() <= count) return text;
    while (count && (static_cast<unsigned char>(text[count]) & 0xc0) == 0x80) --count;
    return text.substr(0, count);
}

} // namespace

std::size_t recent_tool_boundary(const std::vector<message>& source, std::size_t rounds) {
    if (!rounds) return source.size();
    auto oldest = source.size();
    for (std::size_t i = source.size(); i-- > 0;) {
        if (source[i].from == message::role::assistant && !source[i].tool_uses().empty()) {
            oldest = i;
            if (--rounds == 0) break;
        }
    }
    return oldest;
}

context_projection project_context_range(const std::vector<message>& source, const tool_executions& executions,
                                         std::size_t begin, std::size_t end, std::size_t protect, bool prefer_receipts) {
    context_projection out;
    out.messages.reserve(end - begin);
    for (auto i = begin; i < end; ++i) {
        out.messages.push_back(source[i]);
        if (i == begin || i - 1 >= protect || source[i - 1].from != message::role::assistant) continue;
        for (auto& b : out.messages.back().blocks) {
            if (b.type != block::kind::tool_result || b.is_error || b.text.size() < 4096) continue;
            const auto* r = find_execution(executions, i - 1, b.id);
            if (!r || r->failed() || !r->read_only || r->archive_ref.empty()) continue;
            auto replacement = receipt(*r);
            if (!prefer_receipts) {
                replacement += "\n[Beginning of output]\n";
                replacement += utf8_prefix(b.text, 1024);
            }
            if (replacement.size() < b.text.size()) {
                b.text = std::move(replacement);
                out.reduced = true;
            }
        }
    }
    close_dangling_tool_calls(out.messages, executions, begin);
    return out;
}

context_projection project_context(const std::vector<message>& source, const tool_executions& executions,
                                   std::span<const compaction_checkpoint> checkpoints, const context_policy& policy,
                                   bool prefer_receipts) {
    context_projection out;
    const auto protect = recent_tool_boundary(source, policy.keep_recent_tool_rounds);
    const auto append_range = [&](std::size_t begin, std::size_t end) {
        auto part = project_context_range(source, executions, begin, end, protect, prefer_receipts);
        out.reduced |= part.reduced;
        out.messages.insert(out.messages.end(), std::make_move_iterator(part.messages.begin()), std::make_move_iterator(part.messages.end()));
    };
    std::size_t cursor = 0;
    for (const auto& c : checkpoints) {
        if (c.begin < cursor || c.end > source.size() || c.begin >= c.end) continue;
        append_range(cursor, c.begin);
        out.messages.push_back(c.summary);
        cursor = c.end;
    }
    append_range(cursor, source.size());
    return out;
}

// Cheap, conservative for typical English/code; no provider tokenizer is available offline.
std::size_t estimate_tokens(std::string_view text) {
    std::size_t ascii = 0, multi = 0;
    for (unsigned char c : text) {
        if (c < 0x80) ++ascii;
        else if ((c & 0xc0) != 0x80) ++multi;
    }
    return (ascii + 2) / 3 + multi;
}

std::size_t estimate_tokens(const message& m) {
    std::size_t tokens = 4;
    for (const auto& b : m.blocks) {
        tokens += 4 + estimate_tokens(b.text) + estimate_tokens(b.id) + estimate_tokens(b.name);
        if (!b.input.is_null()) tokens += estimate_tokens(b.input.dump(-1, ' ', false, json::error_handler_t::replace));
        if (b.type == block::kind::image) tokens += std::clamp<std::size_t>(b.data.size() / 512, 256, 4096);
    }
    return tokens;
}

std::size_t estimate_input_tokens(const model_request& r) {
    std::size_t tokens = estimate_tokens(r.system);
    for (const auto& m : r.messages) tokens += estimate_tokens(m);
    for (const auto& t : r.tools) {
        tokens += 8 + estimate_tokens(t.name) + estimate_tokens(t.description) +
                  estimate_tokens(t.parameters.dump(-1, ' ', false, json::error_handler_t::replace));
    }
    return tokens;
}

} // namespace ode
