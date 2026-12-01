#pragma once

#include "base/files.hpp"
#include "provider/message.hpp"
#include "tools/tool.hpp"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ode {

// Append-only JSON Lines log. A crash loses at most the line being written;
// load() drops an incomplete last line.
class session_log {
public:
    session_log() = default;
    ~session_log();
    session_log(const session_log&) = delete;
    session_log& operator=(const session_log&) = delete;

    bool open(const std::filesystem::path& path);
    void close();
    bool is_open() const { return file_ != nullptr; }
    const std::filesystem::path& path() const { return path_; }
    bool append(const json& line);
    bool append_message(const message& m, bool tool_refs = false);
    bool append_execution(std::size_t assistant_index, tool_execution_record& record);

private:
    std::FILE* file_ = nullptr;
    std::filesystem::path path_;
    std::size_t seq_ = 0;
    bool write_failed_ = false;
};

struct session_info {
    std::filesystem::path path;
    std::string id;
    std::string title;  // first user message, shortened
    std::filesystem::file_time_type modified;
};

struct compaction_checkpoint {
    std::size_t begin = 0;
    std::size_t end = 0;  // exclusive source message index
    message summary;
};

using tool_executions = std::map<std::size_t, std::map<std::string, tool_execution_record, std::less<>>>;

struct loaded_session {
    std::vector<message> messages; // source indices are immutable; projection repairs missing results
    std::string model;
    tool_executions executions;
    std::vector<compaction_checkpoint> checkpoints;
    bool prefer_receipts = false;
};

bool starts_user_turn(const message& m);
const tool_execution_record* find_execution(const tool_executions& executions, std::size_t index, std::string_view id);

std::filesystem::path sessions_dir(const std::filesystem::path& workspace);
std::string new_session_id();
loaded_session load_session(const std::filesystem::path& path);
std::vector<session_info> list_sessions(const std::filesystem::path& workspace);

// Every tool_use needs a matching tool_result; patch gaps left by a crash or cancel.
void close_dangling_tool_calls(std::vector<message>& messages, const tool_executions& executions = {},
                               std::size_t source_offset = 0);

} // namespace ode
