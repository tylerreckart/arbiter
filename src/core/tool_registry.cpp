#include "core/tool_registry.h"

#include <algorithm>
#include <exception>

namespace arbiter::core {

namespace {

bool allowlist_permits(const std::vector<std::string>& allowlist,
                       const std::string& name) {
    if (allowlist.empty() || name.empty()) return false;
    for (const auto& entry : allowlist) {
        if (entry == "*" || entry == name) return true;
    }
    return false;
}

} // namespace

void ToolRegistry::register_tool(ToolDefinition def,
                                 ToolHandler handler,
                                 ToolOptions opts) {
    if (def.name.empty() || !handler) return;
    if (tools_.find(def.name) == tools_.end()) {
        order_.push_back(def.name);
    }
    std::string key = def.name;
    tools_[key] = Entry{std::move(def), std::move(handler), std::move(opts)};
}

bool ToolRegistry::unregister_tool(const std::string& name) {
    auto it = tools_.find(name);
    if (it == tools_.end()) return false;
    tools_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), name), order_.end());
    return true;
}

bool ToolRegistry::has(const std::string& name) const {
    return tools_.find(name) != tools_.end();
}

std::vector<std::string> ToolRegistry::names() const {
    return order_;
}

bool ToolRegistry::is_concurrent_safe(const ToolCall& call) const {
    auto it = tools_.find(call.name);
    if (it == tools_.end()) return false;
    const auto& opts = it->second.options;
    if (!opts.is_concurrent_safe) {
        return opts.concurrent_safe;
    }
    try {
        auto args = call.arguments.empty() ? jobj() : json_parse(call.arguments);
        if (!args || !args->is_object()) return false;
        return opts.is_concurrent_safe(*args);
    } catch (...) {
        return false;
    }
}

std::vector<ToolDefinition> ToolRegistry::definitions_for(
    const std::vector<std::string>& allowlist) const {
    std::vector<ToolDefinition> out;
    if (allowlist.empty()) return out;
    out.reserve(order_.size());
    for (const auto& name : order_) {
        if (!allowlist_permits(allowlist, name)) continue;
        auto it = tools_.find(name);
        if (it != tools_.end()) out.push_back(it->second.definition);
    }
    return out;
}

ToolResult ToolRegistry::invoke(const ToolCall& call,
                                const std::vector<std::string>& allowlist,
                                const ToolContext& ctx) const {
    if (call.name.empty()) {
        return {false, "ERR: empty tool name", {}};
    }
    if (!allowlist_permits(allowlist, call.name)) {
        return {false, "ERR: tool '" + call.name + "' is not permitted for this agent", {}};
    }
    auto it = tools_.find(call.name);
    if (it == tools_.end()) {
        return {false, "ERR: unknown tool '" + call.name + "'", {}};
    }
    if (ctx.cancel && ctx.cancel->load(std::memory_order_acquire)) {
        return {false, "ERR: cancelled", {}};
    }

    std::shared_ptr<JsonValue> args;
    try {
        args = call.arguments.empty() ? jobj() : json_parse(call.arguments);
    } catch (const std::exception& e) {
        return {false, std::string("ERR: invalid JSON arguments for '") +
                       call.name + "': " + e.what(), {}};
    }
    if (!args || !args->is_object()) {
        return {false, "ERR: tool arguments for '" + call.name + "' must be a JSON object", {}};
    }

    try {
        return it->second.handler(*args, ctx);
    } catch (const std::exception& e) {
        return {false, std::string("ERR: tool '") + call.name + "' failed: " + e.what(), {}};
    } catch (...) {
        return {false, "ERR: tool '" + call.name + "' threw unknown exception", {}};
    }
}

} // namespace arbiter::core
