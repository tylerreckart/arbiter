#pragma once
// arbiter/include/core/jit_synthesizer.h — Pure deterministic JIT AgentSpec
// synthesis from classified intents and reconcile residual state clauses.
//
// No static persona JSON files and no LLM overhead are required to mint a
// capability-scoped ephemeral agent.

#include "core/agent_spec.h"
#include "intent.h"
#include "intent_route.h"
#include "reconcile.h"

#include <string>
#include <vector>

namespace arbiter::core {

struct JitConfig {
    std::string default_model;
    std::string cheap_model;
    std::string strong_model;
    int    max_tokens   = 4096;
    int    max_turns    = 12;
    double temperature  = 0.2;
    int    max_depth    = 3;   // max nested spawn_agent depth
    int    max_parallel = 8;   // max concurrent children in spawn_parallel / run_parallel
};

// Default virtual intent roster used when no explicit AgentSpec profiles are
// registered, allowing bge-small / heuristic / Luna intent routing to classify
// requests and feed directly into JIT synthesis.
std::vector<IntentRosterEntry> default_jit_intent_roster();

// Synthesize an ephemeral AgentSpec for a classified Intent.
// Tools are deterministically scoped to the intent kind and intersected with
// `available_tools`.  When `route_cfg` is provided and `difficulty_known` is
// true (or cheap/strong models are configured), selects the model tier via
// select_executor_model().
AgentSpec synthesize_for_intent(const Intent& intent,
                                const JitConfig& cfg,
                                const std::vector<std::string>& available_tools,
                                double difficulty = 0.5,
                                bool difficulty_known = false,
                                const IntentRouteConfig* route_cfg = nullptr);

// Synthesize an ephemeral AgentSpec for a reconcile wave's residual clauses.
// Tool permissions are derived purely from the clause checkers present in the
// cover slice, removing any coupling to static starter agent names.
AgentSpec synthesize_for_clauses(const std::vector<StateClause>& clauses,
                                 const std::string& clone_id,
                                 const JitConfig& cfg,
                                 const std::vector<std::string>& available_tools);

} // namespace arbiter::core
