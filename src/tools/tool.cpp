#include "tools/tool.hpp"

namespace ode {
namespace {

constexpr const char* status_names[] = {"success", "error", "cancelled", "timeout", "unknown"};

} // namespace

const char* tool_status_name(tool_result_status status) {
    return status_names[static_cast<int>(status)];
}

tool_result_status tool_status_from_name(std::string_view name) {
    for (std::size_t i = 0; i < std::size(status_names); ++i) {
        if (name == status_names[i]) return static_cast<tool_result_status>(i);
    }
    return tool_result_status::unknown;
}

tool_result_status classify_tool_result(const tool_output& output) {
    return output.status.value_or(output.is_error ? tool_result_status::error : tool_result_status::success);
}

json to_json(const tool_execution_record& record) {
    json value{
        {"call_id", record.call_id},
        {"tool", record.tool_name},
        {"input", record.input},
        {"status", tool_status_name(record.status)},
        {"raw_text", record.raw_text},
        {"summary", record.display_summary},
        {"detail", record.display_detail},
        {"raw_bytes", record.raw_bytes},
        {"session_seq", record.session_seq},
        {"read_only", record.read_only},
    };
    if (record.exit_code) value["exit_code"] = *record.exit_code;
    if (record.elapsed) value["elapsed_ms"] = record.elapsed->count();
    else value["elapsed_ms"] = nullptr;
    if (!record.archive_ref.empty()) value["archive_ref"] = record.archive_ref;
    return value;
}

tool_execution_record tool_execution_from_json(const json& value) {
    tool_execution_record record;
    record.call_id = value.value("call_id", "");
    record.tool_name = value.value("tool", "");
    if (value.contains("input")) record.input = value["input"];
    record.status = tool_status_from_name(value.value("status", "unknown"));
    record.raw_text = value.value("raw_text", "");
    record.display_summary = value.value("summary", "");
    record.display_detail = value.value("detail", "");
    if (value.contains("elapsed_ms") && value["elapsed_ms"].is_number_integer())
        record.elapsed = std::chrono::milliseconds(value["elapsed_ms"].get<std::int64_t>());
    record.raw_bytes = value.value("raw_bytes", std::size_t{});
    if (record.raw_bytes == 0) record.raw_bytes = record.raw_text.size();
    record.archive_ref = value.value("archive_ref", "");
    record.session_seq = value.value("session_seq", std::size_t{});
    record.read_only = value.value("read_only", false);
    if (value.contains("exit_code")) record.exit_code = value.at("exit_code").get<int>();
    return record;
}

} // namespace ode
