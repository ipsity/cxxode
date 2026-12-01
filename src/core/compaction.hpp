#pragma once

#include "core/context.hpp"

namespace ode {

struct compaction_plan {
    std::size_t begin, end;
    std::size_t original_tokens;
    model_request request;
};

struct compaction_hooks {
    std::function<bool(const compaction_plan&, cancel_token&)> before_compact;
    std::function<model_reply(const compaction_plan&, cancel_token&)> summarize;
    std::function<void(const compaction_checkpoint&)> after_compact;
};

std::optional<compaction_plan> prepare_compaction(const std::vector<message>& source, const tool_executions& executions,
    std::span<const compaction_checkpoint> checkpoints, const context_policy& policy, std::size_t protected_from,
    std::size_t window, std::string_view model, std::string_view focus, bool prefer_receipts = false);
std::optional<compaction_checkpoint> finish_compaction(const compaction_plan& plan, const model_reply& reply);

} // namespace ode
