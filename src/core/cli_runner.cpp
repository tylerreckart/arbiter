#include "core/cli_runner.h"

#include "core/builtin_tools.h"
#include "embed_route.h"
#include "intent_route.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>

namespace arbiter::core {

namespace {

namespace fs = std::filesystem;

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return (v && v[0] != '\0') ? std::string(v) : std::string{};
}

bool is_auto_agent_id(const std::string& id) {
    return id.empty() || id == "auto" || id == "jit" || id == "index";
}

} // namespace

std::vector<AgentSpec> load_agent_specs_dir(const std::string& dir) {
    std::vector<AgentSpec> out;
    if (dir.empty()) return out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".json") continue;
        try {
            AgentSpec spec = AgentSpec::from_file(entry.path().string());
            if (!spec.id.empty()) out.push_back(std::move(spec));
        } catch (...) {
            // Skip legacy v1 constitutions or invalid files without aborting.
        }
    }
    std::sort(out.begin(), out.end(),
              [](const AgentSpec& a, const AgentSpec& b) { return a.id < b.id; });
    return out;
}

std::string default_v2_model() {
    std::string env = env_or_empty("ARBITER_DEFAULT_MODEL");
    if (!env.empty()) return env;
    return "~openai/gpt-sol-latest";
}

TurnResult run_oneshot_v2(ApiClient& client,
                          const OneshotOptions& opts,
                          StreamCallback on_delta,
                          EventCallback on_event) {
    ToolRegistry reg;
    BuiltinToolsConfig bcfg;
    bcfg.allow_host_exec = opts.allow_host_exec;
    bcfg.allow_fetch = opts.allow_fetch;
    bcfg.search_invoker = opts.search_invoker;
    bcfg.mcp_invoker = opts.mcp_invoker;
    bcfg.confirm = opts.confirm;
    register_builtin_tools(reg, bcfg);
    if (opts.register_extra_tools) {
        opts.register_extra_tools(reg);
    }

    IntentRouteConfig rcfg = intent_route_config_from_env();
    JitConfig jcfg;
    jcfg.default_model = !opts.model.empty() ? opts.model : default_v2_model();
    jcfg.cheap_model   = !opts.cheap_model.empty() ? opts.cheap_model : rcfg.cheap_model;
    jcfg.strong_model  = !opts.strong_model.empty() ? opts.strong_model : rcfg.strong_model;

    IntentConfig icfg;
    icfg.mode = "heuristic";

    CoreRuntime rt(client, std::move(reg), jcfg, icfg, rcfg);

    for (auto& spec : load_agent_specs_dir(opts.agents_dir)) {
        if (!opts.model.empty()) spec.model = opts.model;
        rt.register_profile(std::move(spec));
    }

    // Enable local bge-small embedding routing when configured and not under a
    // scripted test transport.
    if (!client.has_scripted_transport() &&
        router_mode_from_env() != RouterMode::Heuristic &&
        EmbeddingRouter::instance().prepare()) {
        rt.set_use_process_embed_router(true);
    }

    const std::string requested = is_auto_agent_id(opts.agent_id) ? std::string{} : opts.agent_id;

    const CompactionConfig ccfg = compaction_config_from_env();
    TurnOptions topts;
    topts.workspace_root = opts.workspace_root;
    topts.stream = opts.stream;
    topts.on_text_delta = std::move(on_delta);
    topts.on_event = std::move(on_event);
    topts.compaction_config = &ccfg;

    return rt.dispatch(opts.message, /*history=*/nullptr, requested, topts);
}

} // namespace arbiter::core
