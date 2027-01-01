#pragma once
// arbiter/include/core/cli_runner.h — v2 CoreRuntime runner for CLI --send.

#include "api_client.h"
#include "commands.h"
#include "core/agent_spec.h"
#include "core/runtime.h"

#include <string>
#include <vector>

namespace arbiter::core {

// Load all valid v2 AgentSpec JSON files from `dir` (sorted by id).
// Legacy v1 constitution files or malformed JSON files are skipped cleanly.
std::vector<AgentSpec> load_agent_specs_dir(const std::string& dir);

// Default executor model for v2 surfaces when neither caller nor profile
// specifies one: ARBITER_DEFAULT_MODEL if set, else openrouter/anthropic/claude-sonnet-4-6.
std::string default_v2_model();

struct OneshotOptions {
    std::string agent_id;       // "", "auto", "jit", or "index" => intent-routed JIT
    std::string message;
    std::string model;          // optional model override
    std::string cheap_model;    // optional cheap tier (env ARBITER_INTENT_CHEAP_MODEL)
    std::string strong_model;   // optional strong tier (env ARBITER_INTENT_STRONG_MODEL)
    std::string agents_dir;     // optional directory of v2 AgentSpec *.json profiles
    std::string workspace_root; // empty => process cwd
    bool        allow_host_exec = false;
    bool        allow_fetch     = true;
    bool        stream          = true;
    SearchInvoker search_invoker;
    MCPInvoker    mcp_invoker;
    ConfirmFn     confirm;
    std::function<void(ToolRegistry&)> register_extra_tools;
};

// Execute a single CLI --send turn through CoreRuntime (native JSON tools,
// intent routing, and JIT synthesis; no legacy Orchestrator or Constitution).
TurnResult run_oneshot_v2(ApiClient& client,
                          const OneshotOptions& opts,
                          StreamCallback on_delta = nullptr,
                          EventCallback on_event = nullptr);

} // namespace arbiter::core
