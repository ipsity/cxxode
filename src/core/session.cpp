#include "core/session.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <random>
#include <set>

namespace ode {

namespace fs = std::filesystem;

session_log::~session_log() { close(); }

void session_log::close() {
    if (file_) std::fclose(file_);
    file_ = nullptr;
}

bool session_log::open(const fs::path& path) {
    close();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    seq_ = 0;
    write_failed_ = false;
    bool needs_newline = false;
    {
        std::ifstream in(path, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) ++seq_;
        if (seq_) {
            in.clear();
            in.seekg(-1, std::ios::end);
            needs_newline = in.get() != '\n';
        }
    }
#ifdef _WIN32
    file_ = _wfopen(path.c_str(), L"ab");
#else
    file_ = std::fopen(path.c_str(), "ab");
#endif
    path_ = path;
    if (file_ && needs_newline && (std::fputc('\n', file_) == EOF || std::fflush(file_) != 0)) close();
    return file_ != nullptr;
}

bool session_log::append(const json& line) {
    if (!file_ || write_failed_) return false;
    auto text = line.dump(-1, ' ', false, json::error_handler_t::replace);
    text += '\n';
    if (std::fwrite(text.data(), 1, text.size(), file_) != text.size() || std::fflush(file_) != 0) {
        write_failed_ = true;
        return false;
    }
    ++seq_;
    return true;
}

bool session_log::append_message(const message& m, bool tool_refs) {
    return append({{"v", tool_refs ? 2 : 1}, {"type", "message"}, {"message", to_json(m, !tool_refs)}});
}

bool session_log::append_execution(std::size_t assistant_index, tool_execution_record& record) {
    auto stored = to_json(record);
    stored["session_seq"] = seq_ + 1;
    if (!append({{"v", 2}, {"type", "tool_execution"}, {"assistant_index", assistant_index},
                 {"record", std::move(stored)}})) return false;
    record.session_seq = seq_;
    if (record.read_only && !record.failed() && record.raw_text.size() >= 4096) {
        // The execution line is the archive body. Only its locator is indexed separately.
        const auto ref = "session:" + path_.stem().string() + ":" + std::to_string(record.session_seq);
        if (append({{"v", 2}, {"type", "archive"}, {"assistant_index", assistant_index},
                    {"call_id", record.call_id}, {"session_seq", record.session_seq}, {"ref", ref}})) {
            record.archive_ref = ref;
        }
    }
    return true;
}

fs::path sessions_dir(const fs::path& workspace) {
    auto text = workspace.lexically_normal().generic_u8string();
    std::string slug;
    for (const auto c : text) {
        const auto u = static_cast<unsigned char>(c);
        slug += std::isalnum(u) || u >= 0x80 ? static_cast<char>(c) : '-';
    }
    return ode_home() / "sessions" / fs::path(std::u8string(slug.begin(), slug.end()));
}

std::string new_session_id() {
    const auto now = std::chrono::system_clock::now();
    const auto t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::random_device rd;
    char suffix[8];
    std::snprintf(suffix, sizeof(suffix), "%04x", rd() & 0xffff);
    return std::string(stamp) + "-" + suffix;
}

loaded_session load_session(const fs::path& path) {
    loaded_session out;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        auto value = json::parse(line, nullptr, false);
        if (value.is_discarded() || !value.is_object()) continue;
        try {
            const auto type = value.value("type", "");
            if (type == "message" && value.contains("message")) {
                auto m = message_from_json(value["message"]);
                if (value.value("v", 1) == 2 && !out.messages.empty()) {
                    for (auto& b : m.blocks) {
                        if (b.type != block::kind::tool_result) continue;
                        const auto* r = find_execution(out.executions, out.messages.size() - 1, b.id);
                        b = r ? block::make_tool_result(b.id, r->raw_text, r->failed()) :
                            block::make_tool_result(b.id, "[Tool result unavailable; execution status unknown]", true);
                    }
                }
                out.messages.push_back(std::move(m));
            } else if (type == "meta") {
                out.model = value.value("model", out.model);
                out.prefer_receipts = value.value("prefer_receipts", out.prefer_receipts);
            } else if (type == "tool_execution") {
                const auto index = value.at("assistant_index").get<std::size_t>();
                if (index >= out.messages.size()) continue;
                auto record = tool_execution_from_json(value.at("record"));
                const auto calls = out.messages[index].tool_uses();
                if (std::ranges::any_of(calls, [&](const block* b) { return b->id == record.call_id && b->name == record.tool_name; })) {
                    auto id = record.call_id;
                    out.executions[index].try_emplace(std::move(id), std::move(record));
                }
            } else if (type == "archive") {
                const auto index = value.at("assistant_index").get<std::size_t>();
                const auto id = value.at("call_id").get<std::string>();
                if (const auto* record = find_execution(out.executions, index, id);
                    record && record->session_seq == value.at("session_seq").get<std::size_t>()) {
                    out.executions.at(index).at(id).archive_ref = value.at("ref").get<std::string>();
                }
            } else if (type == "compact" && value.contains("message")) {
                // Legacy checkpoints covered everything written before this event.
                if (!out.messages.empty()) out.checkpoints = {{0, out.messages.size(), message_from_json(value.at("message"))}};
            } else if (type == "compaction") {
                const auto begin = value.at("begin").get<std::size_t>();
                const auto end = value.at("end").get<std::size_t>();
                const auto position = std::ranges::lower_bound(out.checkpoints, begin, {}, &compaction_checkpoint::begin);
                if (begin < end && end <= out.messages.size() &&
                    (begin == 0 || starts_user_turn(out.messages[begin]) ||
                     (position != out.checkpoints.begin() && std::prev(position)->end == begin)) &&
                    (end == out.messages.size() || starts_user_turn(out.messages[end])) &&
                    (position == out.checkpoints.begin() || std::prev(position)->end <= begin) &&
                    (position == out.checkpoints.end() || end <= position->begin)) {
                    auto summary = message_from_json(value.at("message"));
                    const auto prefer_receipts = value.value("prefer_receipts", out.prefer_receipts);
                    if (summary.from == message::role::user && !summary.plain_text().empty()) {
                        out.checkpoints.insert(position, {begin, end, std::move(summary)});
                        out.prefer_receipts = prefer_receipts;
                    }
                }
            }
        } catch (const json::exception&) {
            // Skip a malformed event without discarding earlier valid history.
        }
    }
    return out;
}

std::vector<session_info> list_sessions(const fs::path& workspace) {
    std::vector<session_info> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(sessions_dir(workspace), ec)) {
        if (entry.path().extension() != ".jsonl") continue;
        session_info info{entry.path(), entry.path().stem().string(), {}, entry.last_write_time(ec)};
        std::ifstream in(entry.path(), std::ios::binary);
        std::string line;
        for (int i = 0; i < 50 && std::getline(in, line) && info.title.empty(); ++i) {
            auto value = json::parse(line, nullptr, false);
            if (value.is_object() && value.value("type", "") == "message") {
                const auto m = message_from_json(value["message"]);
                if (m.from == message::role::user) info.title = m.plain_text().substr(0, 80);
            }
        }
        out.push_back(std::move(info));
    }
    std::ranges::sort(out, std::greater{}, &session_info::modified);
    return out;
}

bool starts_user_turn(const message& m) {
    return m.from == message::role::user && std::ranges::none_of(m.blocks, [](const block& b) {
        return b.type == block::kind::tool_result;
    });
}

const tool_execution_record* find_execution(const tool_executions& executions, std::size_t index, std::string_view id) {
    const auto turn = executions.find(index);
    if (turn == executions.end()) return nullptr;
    const auto record = turn->second.find(id);
    return record == turn->second.end() ? nullptr : &record->second;
}

void close_dangling_tool_calls(std::vector<message>& messages, const tool_executions& executions, std::size_t source_offset) {
    std::vector<message> repaired;
    repaired.reserve(messages.size());
    for (std::size_t i = 0; i < messages.size(); ++i) {
        auto& current = messages[i];
        const auto calls = current.from == message::role::assistant ? current.tool_uses() : std::vector<const block*>{};
        if (current.from == message::role::user) {
            std::erase_if(current.blocks, [](const block& b) { return b.type == block::kind::tool_result; });
            if (current.blocks.empty()) continue;
        }
        if (calls.empty()) {
            repaired.push_back(std::move(current));
            continue;
        }
        message results{message::role::user, {}};
        const auto index = i;
        auto* next = i + 1 < messages.size() && messages[i + 1].from == message::role::user &&
                     !starts_user_turn(messages[i + 1]) ? &messages[i + 1] : nullptr;
        std::set<std::string> added;
        for (const auto* c : calls) {
            if (!added.insert(c->id).second) continue;
            const auto matches = [&](const block& b) { return b.type == block::kind::tool_result && b.id == c->id; };
            const auto found = next ? std::ranges::find_if(next->blocks, matches) : std::vector<block>::iterator{};
            if (next && found != next->blocks.end()) {
                results.blocks.push_back(std::move(*found));
            } else if (const auto* r = find_execution(executions, source_offset + index, c->id)) {
                results.blocks.push_back(block::make_tool_result(c->id, r->raw_text, r->failed()));
            } else {
                results.blocks.push_back(block::make_tool_result(c->id, "[Interrupted: no tool result was recorded; execution status unknown]", true));
            }
        }
        if (next) {
            for (auto& b : next->blocks) if (b.type != block::kind::tool_result) results.blocks.push_back(std::move(b));
            ++i;
        }
        std::erase_if(current.blocks, [&](const block& b) {
            return b.type == block::kind::tool_use && !added.erase(b.id);
        });
        repaired.push_back(std::move(current));
        repaired.push_back(std::move(results));
    }
    messages = std::move(repaired);
}

} // namespace ode
