#pragma once
// arbiter/include/core/agent_spec.h — Minimal v2 agent specification.
//
// Clean-break 2.0 replacement for Constitution.  No brevity tiers, voice
// modes, rule essays, advisor gates, or presence configs: an agent is a
// model id, an optional short instruction string, and a fail-closed native
// tool allowlist.

#include "intent.h"

#include <string>
#include <vector>

namespace arbiter::core {

inline constexpr int kAgentSpecVersion = 2;

struct AgentSpec {
    std::string id;
    std::string description;                   // 1-line role summary for intent centroids
    std::string model;                         // provider-routed model id
    std::string instructions;                  // optional system prompt; empty = none
    std::vector<std::string> tools;            // fail-closed allowlist (tool names or "*")
    std::vector<std::string> routing_examples; // optional centroid anchors for bge-small
    std::vector<std::string> event_types;      // optional fnmatch globs for event routing
    int    max_tokens  = 4096;
    int    max_turns   = 12;                   // max model calls in one tool loop
    double temperature = 0.2;

    [[nodiscard]] bool allows_tool(const std::string& name) const;

    [[nodiscard]] std::string to_json() const;
    static AgentSpec from_json(const std::string& json_str);
    static AgentSpec from_file(const std::string& path);
};

// Bridge a v2 AgentSpec into the existing intent / embedding router roster.
IntentRosterEntry to_roster_entry(const AgentSpec& spec);

// Compute a child JIT agent's tool allowlist from its parent's allowlist.
// Security invariant: a child can never acquire a tool the parent does not
// hold.  When `requested` is empty, the child inherits the parent's allowed
// tools (minus delegation tools if `allow_spawn` is false).
std::vector<std::string> attenuate_tools(
    const std::vector<std::string>& parent_allowlist,
    const std::vector<std::string>& requested,
    const std::vector<std::string>& registered_tools,
    bool allow_spawn);

} // namespace arbiter::core
