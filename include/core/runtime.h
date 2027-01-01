#pragma once
// arbiter/include/core/runtime.h — Minimal v2 CoreRuntime.
//
// Unifies native JSON tool calling, latency-first intent routing,
// capability-attenuated JIT agent synthesis, parallel ephemeral fan-out, and
// reconcile ΔS waves in a single small module with zero dependency on legacy
// constitutions, advisor gates, presence, or Writ DSL parsing.

#include "api_client.h"
#include "context_compaction.h"
#include "core/agent_spec.h"
#include "core/jit_synthesizer.h"
#include "core/tool_registry.h"
#include "intent.h"
#include "intent_route.h"
#include "reconcile.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace arbiter::core {

struct RuntimeEvent {
    enum class Kind {
        TurnStart,
        TextDelta,
        ThinkingDelta,
        ToolStart,
        ToolEnd,
        TurnEnd,
        IntentRouted,
        AgentSpawned,
        AgentTeardown,
        ContextCompacted,
    };

    Kind        kind = Kind::TurnStart;
    std::string agent_id;
    std::string model;
    std::string text;          // delta text, tool output preview, or error note
    std::string tool_call_id;
    std::string tool_name;
    std::string tool_args;
    bool        ok = true;
    int         stream_id = 0; // unique per run_turn invocation (safe across parallel spawns)
    int         turn = 0;
    int         depth = 0;
    int         input_tokens = 0;
    int         output_tokens = 0;
    bool        has_cost = false;
    double      cost_usd = 0;
    Intent      intent;        // populated on IntentRouted
};

using EventCallback = std::function<void(const RuntimeEvent&)>;

struct TurnOptions {
    std::string                  workspace_root;
    int                          depth  = 0;
    bool                         stream = false;
    std::vector<ContentPart>     user_parts; // optional multimodal parts (e.g. images) for the user message
    std::shared_ptr<CancelToken> cancel;
    ConfirmFn                    confirm;
    StreamCallback               on_text_delta;
    EventCallback                on_event;
    // Per-tool output budget (head+tail truncation before appending to history). 0 = unlimited.
    size_t                       max_tool_output_chars = 64 * 1024;
    // Concurrency cap for parallel read-only tool batches within a single turn.
    // 0 = default (jit_cfg.max_parallel); 1 = strictly sequential.
    int                          max_parallel_tools = 0;
    // Optional mid-turn context compaction inside multi-step tool loops.
    const CompactionConfig*      compaction_config = nullptr;
    CompactionState*             compaction_state  = nullptr;
    std::string                  compaction_model;
};

struct TurnResult {
    bool        ok = false;
    std::string content;
    std::string thinking;
    std::string error;
    std::string error_type;
    std::string agent_id;
    std::string model;
    int         stream_id = 0;
    int         turns_used = 0;
    int         tool_calls_executed = 0;
    int         input_tokens = 0;
    int         last_input_tokens = 0; // input tokens of the most recent API request (context fill)
    int         output_tokens = 0;
    bool        has_cost = false;
    double      cost_usd = 0;
    bool        budget_exhausted = false;
    int         tool_outputs_truncated = 0;
    int         compactions_performed = 0;
    Intent      intent;
};

class CoreRuntime {
public:
    CoreRuntime(ApiClient& client,
                ToolRegistry registry,
                JitConfig jit_cfg = {},
                IntentConfig intent_cfg = {},
                IntentRouteConfig route_cfg = {});

    // Optional lightweight AgentSpec profiles.  CoreRuntime works with zero
    // registered profiles by synthesizing JIT agents directly from intents
    // and reconcile clauses.
    void register_profile(AgentSpec spec);
    [[nodiscard]] const AgentSpec* find_profile(const std::string& id) const;
    [[nodiscard]] std::vector<AgentSpec> profiles() const;

    ToolRegistry& registry() { return registry_; }
    const ToolRegistry& registry() const { return registry_; }

    // Pluggable routing seams (used by tests or custom embedders/Luna).
    void set_embed_router(EmbedDecideFn fn) { embed_router_ = std::move(fn); }
    void set_luna_router(LunaDecideFn fn)   { luna_router_ = std::move(fn); }
    void set_intent_llm(IntentLlmFn fn)     { intent_llm_ = std::move(fn); }
    void set_use_process_embed_router(bool v) { use_process_embed_router_ = v; }

    // Unified streaming / non-streaming native JSON tool loop.
    // Appends the user message, assistant turns, and tool results into `history`.
    TurnResult run_turn(const AgentSpec& spec,
                        std::vector<Message>& history,
                        const std::string& user_message,
                        const TurnOptions& opts = {});

    // Run an ephemeral JIT agent with a fresh local history and guaranteed
    // AgentSpawned / AgentTeardown lifecycle events.
    TurnResult run_ephemeral(const AgentSpec& spec,
                             const std::string& task,
                             const TurnOptions& opts = {});

    // Concurrent ephemeral fan-out across N (AgentSpec, task) pairs, bounded
    // by jit_cfg.max_parallel.  Returns results in input order.
    std::vector<TurnResult> run_parallel(
        const std::vector<std::pair<AgentSpec, std::string>>& tasks,
        const TurnOptions& opts = {});

    // Latency-first intent classification/routing over registered profiles
    // (or default_jit_intent_roster() when no profiles are registered).
    IntentRouteOutcome route(const std::string& text,
                             const std::string& requested_agent = "",
                             bool fresh_ingress = true);

    // Intent-routed ingress: routes intent, picks a registered profile or
    // synthesizes a JIT AgentSpec, applies difficulty-based model selection,
    // and executes either against `history` (stateful) or ephemerally (JIT).
    TurnResult dispatch(const std::string& message,
                        std::vector<Message>* history = nullptr,
                        const std::string& requested_agent = "",
                        const TurnOptions& opts = {});

    // Reconcile integration: runs arbiter::run_reconcile() with hooks.agent_turn
    // wired to JIT clause synthesis + run_ephemeral() (no static constitutions).
    ReconcileResult reconcile(const ReconcileSpec& spec,
                              ReconcileHooks hooks = {},
                              const TurnOptions& opts = {});

private:
    void register_jit_delegation_tools();
    std::vector<IntentRosterEntry> build_roster() const;

    ApiClient&        client_;
    ToolRegistry      registry_;
    JitConfig         jit_cfg_;
    IntentConfig      intent_cfg_;
    IntentRouteConfig route_cfg_;
    IntentRouteCache  route_cache_;

    std::vector<std::string>           profile_order_;
    std::map<std::string, AgentSpec>   profiles_;

    EmbedDecideFn    embed_router_;
    LunaDecideFn     luna_router_;
    IntentLlmFn      intent_llm_;
    bool             use_process_embed_router_ = false;
    std::atomic<int> next_stream_id_{1};
};

} // namespace arbiter::core
