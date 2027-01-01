#include "core/jit_synthesizer.h"

#include <algorithm>
#include <unordered_set>

namespace arbiter::core {

namespace {

std::vector<std::string> intersect_available(
    const std::vector<std::string>& desired,
    const std::vector<std::string>& available) {
    if (available.empty()) return desired;
    std::unordered_set<std::string> avail_set(available.begin(), available.end());
    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    for (const auto& name : desired) {
        if (avail_set.count(name) && seen.insert(name).second) {
            out.push_back(name);
        }
    }
    return out;
}

std::string pick_model(const JitConfig& cfg,
                       double difficulty,
                       bool difficulty_known,
                       const IntentRouteConfig* route_cfg) {
    std::string base = cfg.default_model;
    if (base.empty()) base = cfg.strong_model;
    if (base.empty()) base = cfg.cheap_model;

    if (route_cfg) {
        IntentRouteConfig effective = *route_cfg;
        if (effective.cheap_model.empty()) effective.cheap_model = cfg.cheap_model;
        if (effective.strong_model.empty()) effective.strong_model = cfg.strong_model;
        std::string override_model = select_executor_model(
            base, cfg.strong_model, difficulty, difficulty_known, effective);
        if (!override_model.empty()) return override_model;
    } else if (difficulty_known) {
        if (difficulty >= 0.5 && !cfg.strong_model.empty()) return cfg.strong_model;
        if (difficulty < 0.5 && !cfg.cheap_model.empty()) return cfg.cheap_model;
    }
    return base;
}

} // namespace

std::vector<IntentRosterEntry> default_jit_intent_roster() {
    return {
        IntentRosterEntry{
            "research",
            "Research and information gathering",
            "Read files, fetch URLs, and search the web to answer questions accurately.",
            {"read_file", "list_files", "glob", "grep", "fetch_url", "web_search", "browse"},
            {"look up documentation", "research how this works", "search the web for"},
        },
        IntentRosterEntry{
            "review",
            "Code and architecture review",
            "Inspect workspace files for bugs, security issues, and design flaws.",
            {"read_file", "list_files", "glob", "grep"},
            {"review this code", "audit for bugs", "check for security issues"},
        },
        IntentRosterEntry{
            "code",
            "Software implementation and debugging",
            "Read, edit, and test files in the workspace to implement changes or fix bugs.",
            {"read_file", "write_file", "edit_file", "list_files", "glob", "grep", "exec"},
            {"implement a feature", "fix this bug", "refactor the module", "write unit tests"},
        },
        IntentRosterEntry{
            "ops",
            "Build, shell, and infrastructure operations",
            "Run commands, inspect logs, and diagnose build or runtime failures.",
            {"read_file", "list_files", "glob", "grep", "exec"},
            {"run the tests", "fix the build error", "check git status and logs"},
        },
        IntentRosterEntry{
            "plan",
            "Decomposition and parallel task coordination",
            "Break complex multi-step work into focused subtasks and delegate as needed.",
            {"read_file", "list_files", "glob", "grep", "spawn_agent", "spawn_parallel"},
            {"plan out the architecture", "break this down into tasks", "coordinate multiple changes"},
        },
    };
}

AgentSpec synthesize_for_intent(const Intent& intent,
                                const JitConfig& cfg,
                                const std::vector<std::string>& available_tools,
                                double difficulty,
                                bool difficulty_known,
                                const IntentRouteConfig* route_cfg) {
    AgentSpec spec;
    const std::string kind = intent.kind.empty() ? "general" : intent.kind;
    spec.id = "jit-" + kind;
    spec.description = "Ephemeral JIT worker (" + kind + ")";
    spec.model = pick_model(cfg, difficulty, difficulty_known, route_cfg);
    spec.max_tokens = cfg.max_tokens;
    spec.max_turns = cfg.max_turns;
    spec.temperature = cfg.temperature;

    std::vector<std::string> desired;
    if (kind == "research" || kind == "market") {
        desired = {"read_file", "list_files", "glob", "grep",
                   "fetch_url", "web_search", "browse", "mcp_call",
                   "memory", "artifact"};
    } else if (kind == "review") {
        desired = {"read_file", "list_files", "glob", "grep", "exec", "memory", "lesson"};
    } else if (kind == "plan" || kind == "multi") {
        desired = {"read_file", "write_file", "edit_file", "list_files", "glob", "grep", "exec",
                   "spawn_agent", "spawn_parallel", "fetch_url", "web_search", "browse",
                   "memory", "todo", "schedule", "lesson", "artifact"};
    } else if (kind == "ops") {
        desired = {"read_file", "write_file", "edit_file", "list_files", "glob", "grep", "exec",
                   "memory", "todo", "schedule", "lesson"};
    } else if (kind == "write" || kind == "social") {
        desired = {"read_file", "write_file", "edit_file", "list_files", "glob", "grep",
                   "fetch_url", "browse", "memory", "artifact", "todo"};
    } else if (kind == "backend" || kind == "frontend" || kind == "code") {
        desired = {"read_file", "write_file", "edit_file", "list_files", "glob", "grep",
                   "exec", "spawn_agent", "memory", "todo", "lesson", "artifact"};
    } else {
        // Unknown / general: expose available non-destructive + workspace + domain tools.
        desired = {"read_file", "write_file", "edit_file", "list_files", "glob", "grep", "exec",
                   "fetch_url", "web_search", "browse", "mcp_call",
                   "memory", "todo", "schedule", "lesson", "artifact",
                   "spawn_agent", "spawn_parallel"};
    }

    spec.tools = intersect_available(desired, available_tools);
    // Keep instructions minimal — trust modern models + native tool schemas.
    if (!intent.brief.empty()) {
        spec.instructions = "Focus: " + intent.brief;
    }
    return spec;
}

AgentSpec synthesize_for_clauses(const std::vector<StateClause>& clauses,
                                 const std::string& clone_id,
                                 const JitConfig& cfg,
                                 const std::vector<std::string>& available_tools) {
    AgentSpec spec;
    spec.id = clone_id.empty() ? "jit-reconcile" : clone_id;
    spec.description = "Ephemeral JIT reconcile worker";
    spec.model = !cfg.strong_model.empty() ? cfg.strong_model : cfg.default_model;
    if (spec.model.empty()) spec.model = cfg.cheap_model;
    spec.max_tokens = cfg.max_tokens;
    spec.max_turns = cfg.max_turns;
    spec.temperature = cfg.temperature;

    bool needs_write = false;
    bool needs_exec = false;
    for (const auto& c : clauses) {
        if (c.checker == "file.exists" || c.checker == "workspace.mentions" ||
            c.checker == "artifact.exists" || c.checker == "named.capability" ||
            c.checker == "expr.holds") {
            needs_write = true;
        }
        if (c.checker == "verification.pass" || c.checker == "named.capability" ||
            c.checker == "expr.holds") {
            needs_exec = true;
        }
    }
    // Always allow read_file, list_files, glob, and grep so the worker can inspect the workspace.
    std::vector<std::string> desired = {"read_file", "list_files", "glob", "grep"};
    if (needs_write || clauses.empty()) {
        desired.push_back("write_file");
        desired.push_back("edit_file");
    }
    if (needs_exec || clauses.empty()) desired.push_back("exec");

    spec.tools = intersect_available(desired, available_tools);
    spec.instructions =
        "Satisfy the listed workspace state clauses using the provided tools. "
        "Keep changes minimal and verifiable.";
    return spec;
}

} // namespace arbiter::core
