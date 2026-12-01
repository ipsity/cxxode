#pragma once

#include "core/session.hpp"
#include "provider/provider.hpp"

#include <span>

namespace ode {

struct context_policy {
    std::size_t keep_recent_tokens = 4096;
    std::size_t keep_recent_tool_rounds = 2;
};

struct context_projection {
    std::vector<message> messages;
    bool reduced = false;
};

context_projection project_context(const std::vector<message>& source, const tool_executions& executions,
                                   std::span<const compaction_checkpoint> checkpoints, const context_policy& policy,
                                   bool prefer_receipts = false);
context_projection project_context_range(const std::vector<message>& source, const tool_executions& executions,
                                         std::size_t begin, std::size_t end, std::size_t recent_tool_from, bool prefer_receipts);
std::size_t recent_tool_boundary(const std::vector<message>& source, std::size_t rounds);
std::size_t estimate_tokens(std::string_view text);
std::size_t estimate_tokens(const message& m);
std::size_t estimate_input_tokens(const model_request& r);

} // namespace ode
