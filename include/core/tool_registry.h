#pragma once
// arbiter/include/core/tool_registry.h — Native JSON tool registry with
// fail-closed capability allowlists.

#include "api_client.h"
#include "commands.h"

#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace arbiter::core {

struct ToolResult {
    bool ok = true;
    std::string output;
    std::vector<ContentPart> attachments;
};

struct ToolContext {
    std::string agent_id;
    std::string workspace_root;
    int         depth = 0;
    std::vector<std::string> caller_tools;  // calling agent's allowlist (for JIT attenuation)
    std::atomic<bool>* cancel = nullptr;
    ConfirmFn   confirm;
};

using ToolHandler = std::function<ToolResult(const JsonValue& args, const ToolContext& ctx)>;
using ToolConcurrencyPredicate = std::function<bool(const JsonValue& args)>;

struct ToolOptions {
    bool concurrent_safe = false;
    // Optional per-call predicate (e.g. read-only actions on multi-action tools).
    // When set, overrides `concurrent_safe` for calls with valid JSON object args.
    ToolConcurrencyPredicate is_concurrent_safe;
};

class ToolRegistry {
public:
    void register_tool(ToolDefinition def, ToolHandler handler, ToolOptions opts = {});
    bool unregister_tool(const std::string& name);
    [[nodiscard]] bool has(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> names() const;

    // True iff `call` is registered and safe to run concurrently with other
    // concurrent-safe tool calls in the same model turn. Fail-closed.
    [[nodiscard]] bool is_concurrent_safe(const ToolCall& call) const;

    // Return provider-facing tool definitions permitted by `allowlist`.
    // Fail-closed: empty allowlist returns no tools; "*" exposes all tools.
    [[nodiscard]] std::vector<ToolDefinition> definitions_for(
        const std::vector<std::string>& allowlist) const;

    // Validate `allowlist`, parse `call.arguments` as a JSON object, and invoke
    // the registered handler.  Never throws: errors return ToolResult{false, "ERR: ..."}.
    [[nodiscard]] ToolResult invoke(const ToolCall& call,
                                    const std::vector<std::string>& allowlist,
                                    const ToolContext& ctx) const;

private:
    struct Entry {
        ToolDefinition definition;
        ToolHandler    handler;
        ToolOptions    options;
    };
    // Preserve registration order in definitions_for() so prompt prefixes
    // remain stable across turns (maximizing provider prompt cache hits).
    std::vector<std::string> order_;
    std::map<std::string, Entry> tools_;
};

} // namespace arbiter::core
