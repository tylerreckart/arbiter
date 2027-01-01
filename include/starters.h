#pragma once
// arbiter/include/starters.h
//
// Registry of starter example agents shared between `arbiter --init` and the
// onboarding flows.  Each entry carries a default v2 AgentSpec plus a short
// blurb suitable for menu display.

#include "core/agent_spec.h"

#include <string>
#include <string_view>
#include <vector>

namespace arbiter {

struct StarterAgent {
    std::string     id;       // "scout", "vera", …
    std::string     blurb;    // one-line description shown in menus
    core::AgentSpec config;   // defaults (id, model, instructions, tools, …)
};

// Job-title starter ids replaced by personal callsigns. `--init --force`
// deletes these files so an upgrade does not load the old roster beside
// the new one. Without --force they are left alone (the user may have
// customized them).
inline constexpr std::string_view kRetiredStarterIds[] = {
    "research", "reviewer", "writer", "devops", "planner",
    "backend", "frontend", "marketer", "social",
};

// Returns a fresh copy of every starter's default spec.
std::vector<StarterAgent> starter_agents();

// Verbatim source-tree JSON for a given starter id, or empty when no such
// starter is bundled.
std::string starter_json(const std::string& id);

} // namespace arbiter
