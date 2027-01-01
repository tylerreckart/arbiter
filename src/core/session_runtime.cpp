// arbiter/src/core/session_runtime.cpp — see core/session_runtime.h

#include "core/session_runtime.h"

#include "core/cli_runner.h"
#include "json.h"
#include "message_codec.h"
#include "model_context.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace arbiter::core {

namespace {

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : std::string{};
}

} // namespace

AgentSpec SessionRuntime::make_default_index_spec() {
    AgentSpec spec;
    spec.id = "index";
    spec.description = "Intent-routed JIT orchestrator";
    spec.model = default_v2_model();
    spec.instructions =
        "You are Arbiter's interactive assistant. Use native tools when helpful "
        "and delegate complex sub-tasks via spawn_agent or spawn_parallel.";
    spec.tools = {
        "read_file",
        "write_file",
        "edit_file",
        "list_files",
        "glob",
        "grep",
        "workspace_map",
        "exec",
        "web_search",
        "fetch_url",
        "browse",
        "mcp_call",
        "memory",
        "todo",
        "schedule",
        "lesson",
        "artifact",
        "spawn_agent",
        "spawn_parallel",
        "spawn_pane",
    };
    spec.max_tokens = 8192;
    spec.max_turns = 16;
    spec.temperature = 0.2;
    return spec;
}

SessionRuntime::SessionRuntime(std::map<std::string, std::string> api_keys)
    : api_keys_(std::move(api_keys)),
      client_(api_keys_) {
    agents_["index"] = make_default_index_spec();
}

std::shared_ptr<ApiClient> SessionRuntime::make_side_client() const {
    return std::make_shared<ApiClient>(api_keys_);
}

void SessionRuntime::cancel() {
    client_.cancel();
}

void SessionRuntime::cancel_token(const std::shared_ptr<CancelToken>& token) {
    if (!token) return;
    token->request_cancel();
    client_.cancel(*token);
}

void SessionRuntime::clear_sticky_cancel() {
    client_.clear_hard_cancel();
}

void SessionRuntime::set_exec_disabled(bool disabled) {
    exec_disabled_.store(disabled, std::memory_order_relaxed);
}

bool SessionRuntime::exec_disabled() const {
    return exec_disabled_.load(std::memory_order_relaxed);
}

void SessionRuntime::set_pane_spawner(
    std::function<std::string(const std::string&, const std::string&)> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    pane_spawner_ = std::move(fn);
}

void SessionRuntime::load_agents(const std::string& agents_dir) {
    auto loaded = load_agent_specs_dir(agents_dir);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& spec : loaded) {
        if (spec.id.empty()) continue;
        if (spec.model.empty()) spec.model = default_v2_model();
        agents_[spec.id] = std::move(spec);
    }
    if (agents_.find("index") == agents_.end()) {
        agents_["index"] = make_default_index_spec();
    }
}

std::vector<std::string> SessionRuntime::list_agents() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> out;
    out.reserve(agents_.size());
    for (const auto& [id, _] : agents_) {
        if (id == "index") continue;
        out.push_back(id);
    }
    return out;
}

std::vector<std::string> SessionRuntime::list_agents_all() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> out;
    out.reserve(agents_.size());
    if (agents_.count("index")) out.push_back("index");
    for (const auto& [id, _] : agents_) {
        if (id == "index") continue;
        out.push_back(id);
    }
    return out;
}

bool SessionRuntime::has_agent(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mu_);
    return agents_.find(id) != agents_.end();
}

AgentSpec SessionRuntime::resolve_spec_locked(const std::string& id) const {
    auto it = agents_.find(id);
    if (it != agents_.end()) return it->second;
    if (id == "index") return make_default_index_spec();
    throw std::out_of_range("no agent '" + id + "'");
}

AgentSpec SessionRuntime::get_agent_spec(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mu_);
    return resolve_spec_locked(id);
}

std::string SessionRuntime::get_agent_model(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = agents_.find(id);
    if (it != agents_.end() && !it->second.model.empty()) {
        return it->second.model;
    }
    return default_v2_model();
}

void SessionRuntime::set_agent_model(const std::string& id, const std::string& model) {
    if (model.empty()) {
        throw std::invalid_argument("model cannot be empty");
    }
    std::lock_guard<std::mutex> lk(mu_);
    auto it = agents_.find(id);
    if (it == agents_.end()) {
        throw std::out_of_range("no agent '" + id + "'");
    }
    it->second.model = model;
}

void SessionRuntime::create_agent(const std::string& id, AgentSpec spec,
                                  const std::string& agents_dir) {
    if (id.empty()) {
        throw std::invalid_argument("agent id cannot be empty");
    }
    spec.id = id;
    if (spec.model.empty()) spec.model = default_v2_model();
    if (!agents_dir.empty()) {
        std::error_code ec;
        fs::create_directories(agents_dir, ec);
        std::ofstream f(agents_dir + "/" + id + ".json");
        if (f) {
            f << spec.to_json() << "\n";
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    agents_[id] = std::move(spec);
}

void SessionRuntime::remove_agent(const std::string& id,
                                  const std::string& agents_dir) {
    if (id == "index") return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        agents_.erase(id);
    }
    if (!agents_dir.empty()) {
        std::error_code ec;
        fs::remove(agents_dir + "/" + id + ".json", ec);
    }
}

std::string SessionRuntime::global_status() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream ss;
    ss << "runtime: v2 CoreRuntime (native JSON tools, JIT synthesis)\n";
    ss << "exec:    " << (exec_disabled_.load() ? "disabled" : "enabled") << "\n";
    ss << "agents:  " << agents_.size() << "\n";
    for (const auto& [id, spec] : agents_) {
        ss << "  " << id << "  model=" << spec.model
           << "  tools=" << spec.tools.size() << "\n";
    }
    return ss.str();
}

bool SessionRuntime::has_conversation_loaded(const std::string& conv_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    return loaded_conversations_.count(conv_id) > 0;
}

std::vector<Message> SessionRuntime::get_agent_history(
    const std::string& conv_id, const std::string& agent_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto cit = conversations_.find(conv_id);
    if (cit == conversations_.end()) return {};
    auto ait = cit->second.find(agent_id.empty() ? "index" : agent_id);
    if (ait == cit->second.end()) return {};
    return ait->second.messages;
}

void SessionRuntime::reset_history(const std::string& conv_id,
                                   const std::string& agent_id) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string key = agent_id.empty() ? "index" : agent_id;
    if (agents_.find(key) == agents_.end()) {
        throw std::out_of_range("no agent '" + key + "'");
    }
    auto cit = conversations_.find(conv_id);
    if (cit != conversations_.end()) {
        cit->second.erase(key);
    }
}

void SessionRuntime::reset_all_histories(const std::string& conv_id) {
    std::lock_guard<std::mutex> lk(mu_);
    conversations_.erase(conv_id);
    loaded_conversations_.insert(conv_id);
}

void SessionRuntime::erase_conversation_histories(const std::string& conv_id) {
    std::lock_guard<std::mutex> lk(mu_);
    conversations_.erase(conv_id);
    loaded_conversations_.erase(conv_id);
}

bool SessionRuntime::compact_history(const std::string& conv_id,
                                     const std::string& agent_id,
                                     std::string* notice_out) {
    const std::string key = agent_id.empty() ? "index" : agent_id;
    AgentSpec spec;
    std::vector<Message> hist;
    CompactionState st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        spec = resolve_spec_locked(key);
        auto cit = conversations_.find(conv_id);
        if (cit == conversations_.end()) return false;
        auto ait = cit->second.find(key);
        if (ait == cit->second.end()) return false;
        hist = ait->second.messages;
        st = ait->second.compaction;
    }

    auto cfg = compaction_config_from_env();
    const size_t prev_covered = st.covered_until;
    if (!run_compaction(client_, spec.model, hist, st, cfg)) return false;

    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& ah = conversations_[conv_id][key];
        ah.compaction = st;
    }
    if (notice_out) {
        const size_t compacted = st.covered_until > prev_covered
            ? (st.covered_until - prev_covered) : 0;
        *notice_out = "Compacted " + std::to_string(compacted) +
                      " message(s) for " + key + ".";
    }
    return true;
}

static std::shared_ptr<JsonValue> messages_to_json(const std::vector<Message>& msgs) {
    return json_parse(encode_messages_json(msgs));
}

static std::vector<Message> messages_from_json(const JsonValue* arr) {
    if (!arr) return {};
    return decode_messages_json(json_serialize(*arr));
}

std::string SessionRuntime::session_to_json(const std::string& conv_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto root = jobj();
    auto& rm = root->as_object_mut();
    rm["version"] = jnum(2);

    auto agents_obj = jobj();
    auto comp_obj = jobj();
    std::shared_ptr<JsonValue> index_arr = jarr();

    auto cit = conversations_.find(conv_id);
    if (cit != conversations_.end()) {
        for (const auto& [aid, ah] : cit->second) {
            if (aid == "index") {
                index_arr = messages_to_json(ah.messages);
            } else {
                agents_obj->as_object_mut()[aid] = messages_to_json(ah.messages);
            }
            if (!ah.compaction.summary.empty()) {
                comp_obj->as_object_mut()[aid] = compaction_to_json(ah.compaction);
            }
        }
    }

    rm["index"] = std::move(index_arr);
    rm["agents"] = std::move(agents_obj);
    rm["compaction"] = std::move(comp_obj);
    return json_serialize(*root);
}

bool SessionRuntime::load_session_json(const std::string& conv_id,
                                       const std::string& raw) {
    if (raw.empty()) return false;
    std::shared_ptr<JsonValue> root;
    try {
        root = json_parse(raw);
    } catch (...) {
        return false;
    }
    if (!root || !root->is_object()) return false;

    std::map<std::string, AgentHistory> loaded;
    if (auto idx = root->get("index"); idx && idx->is_array()) {
        loaded["index"].messages = messages_from_json(idx.get());
    }
    if (auto agents = root->get("agents"); agents && agents->is_object()) {
        for (const auto& [aid, arr] : agents->as_object()) {
            if (!arr || !arr->is_array()) continue;
            loaded[aid].messages = messages_from_json(arr.get());
        }
    }
    if (auto comp = root->get("compaction"); comp && comp->is_object()) {
        for (const auto& [aid, cv] : comp->as_object()) {
            if (!cv) continue;
            loaded[aid].compaction = compaction_from_json(cv.get());
        }
    }

    bool any_msgs = false;
    for (const auto& [_, ah] : loaded) {
        if (!ah.messages.empty()) { any_msgs = true; break; }
    }

    std::lock_guard<std::mutex> lk(mu_);
    conversations_[conv_id] = std::move(loaded);
    loaded_conversations_.insert(conv_id);
    return any_msgs;
}

TurnResult SessionRuntime::run_turn(const std::string& conv_id,
                                    const std::string& agent_id,
                                    const std::string& prompt,
                                    const SessionTurnOptions& opts) {
    const std::string target_id = agent_id.empty() ? "index" : agent_id;

    // Snapshot catalog, spawner, and target history under mu_.
    AgentSpec target_spec;
    std::vector<AgentSpec> all_specs;
    std::vector<Message> full_history;
    CompactionState compaction;
    int last_input_tokens = 0;
    std::function<std::string(const std::string&, const std::string&)> spawner;
    {
        std::lock_guard<std::mutex> lk(mu_);
        target_spec = resolve_spec_locked(target_id);
        for (const auto& [id, spec] : agents_) {
            if (id != "index") all_specs.push_back(spec);
        }
        auto& ah = conversations_[conv_id][target_id];
        full_history = ah.messages;
        compaction = ah.compaction;
        last_input_tokens = ah.last_input_tokens;
        loaded_conversations_.insert(conv_id);
        spawner = pane_spawner_;
    }

    // Build per-turn tool registry.
    ToolRegistry registry;
    BuiltinToolsConfig bcfg = opts.tools_cfg;
    if (exec_disabled_.load(std::memory_order_relaxed) && !bcfg.exec_invoker) {
        bcfg.allow_host_exec = false;
    }
    if (opts.confirm && !bcfg.confirm) {
        bcfg.confirm = opts.confirm;
    }
    register_builtin_tools(registry, bcfg);
    if (opts.register_extra_tools) {
        opts.register_extra_tools(registry);
    }

    if (spawner) {
        registry.register_tool(
            ToolDefinition{
                "spawn_pane",
                "Open a parallel interactive TUI pane running a named agent on a sub-task.",
                R"({"type":"object","properties":{"agent":{"type":"string","description":"Agent id to run in the new pane"},"message":{"type":"string","description":"Task prompt for the spawned pane"}},"required":["agent","message"]})",
            },
            [spawner](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string a = args.get_string("agent");
                const std::string m = args.get_string("message");
                if (a.empty() || m.empty()) {
                    return {false, "ERR: spawn_pane requires 'agent' and 'message'", {}};
                }
                std::string out = spawner(a, m);
                bool ok = out.rfind("ERR:", 0) != 0;
                return {ok, std::move(out), {}};
            });
    }

    JitConfig jcfg;
    jcfg.default_model = target_spec.model.empty() ? default_v2_model() : target_spec.model;
    jcfg.cheap_model = env_or_empty("ARBITER_INTENT_CHEAP_MODEL");
    jcfg.strong_model = env_or_empty("ARBITER_INTENT_STRONG_MODEL");

    IntentConfig icfg;
    icfg.mode = opts.enable_intent_routing ? "auto" : "off";
    icfg.apply_routing = opts.enable_intent_routing;

    CoreRuntime rt(client_, std::move(registry), jcfg, icfg);
    rt.set_use_process_embed_router(opts.enable_intent_routing);
    for (auto& s : all_specs) {
        rt.register_profile(std::move(s));
    }

    // Build model-facing history view and run automatic context compaction
    // when history approaches the model's context window.
    sanitize_compaction_state(compaction, full_history.size());
    std::vector<Message> model_history =
        compaction.summary.empty()
            ? full_history
            : build_model_messages(full_history, compaction);
    const CompactionConfig ccfg = compaction_config_from_env();
    if (should_auto_compact(ccfg, last_input_tokens, jcfg.default_model,
                            full_history.size(),
                            model_view_char_count(model_history))) {
        if (run_compaction(client_, jcfg.default_model, full_history,
                           compaction, ccfg)) {
            model_history = build_model_messages(full_history, compaction);
            last_input_tokens = 0;
            std::lock_guard<std::mutex> lk(mu_);
            auto& ah = conversations_[conv_id][target_id];
            ah.compaction = compaction;
            ah.last_input_tokens = 0;
        }
    }
    const size_t base_model_count = model_history.size();
    const size_t prior_start =
        compaction.summary.empty()
            ? 0
            : std::min(compaction.covered_until, full_history.size());
    const size_t kept_from_full = full_history.size() - prior_start;
    const size_t prefix_len =
        base_model_count >= kept_from_full ? (base_model_count - kept_from_full) : 0;
    size_t synced_model_count = base_model_count;

    // Record tool traces + thinking emitted during this turn so transcript
    // replay after conversation switch preserves them faithfully.
    std::vector<ToolTraceEntry> turn_traces;
    std::string turn_thinking;
    std::mutex trace_mu;

    // Commit any messages appended to `model_history` since the last sync
    // into durable conversation history so mid-turn tool steps survive crashes.
    auto sync_progress = [&](bool final_pass) {
        if (model_history.size() <= synced_model_count) return;
        std::vector<Message> delta(
            model_history.begin() + static_cast<std::ptrdiff_t>(synced_model_count),
            model_history.end());
        synced_model_count = model_history.size();
        if (final_pass) {
            for (auto it = delta.rbegin(); it != delta.rend(); ++it) {
                if (it->role == "assistant") {
                    std::lock_guard<std::mutex> lk(trace_mu);
                    if (!turn_thinking.empty() && it->thinking.empty()) {
                        it->thinking = turn_thinking;
                    }
                    if (!turn_traces.empty() && it->tool_trace.empty()) {
                        it->tool_trace = turn_traces;
                    }
                    break;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& ah = conversations_[conv_id][target_id];
            for (auto& m : delta) {
                ah.messages.push_back(std::move(m));
            }
        }
        if (opts.on_checkpoint) {
            try { opts.on_checkpoint(); } catch (...) {}
        }
    };

    CompactionState mid_turn_compaction;
    TurnOptions topts;
    topts.workspace_root = opts.workspace_root;
    topts.stream = opts.stream;
    topts.user_parts = opts.user_parts;
    topts.cancel = opts.cancel;
    topts.confirm = opts.confirm;
    topts.on_text_delta = opts.on_text_delta;
    topts.compaction_config = &ccfg;
    topts.compaction_state = &mid_turn_compaction;
    topts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::ThinkingDelta && !ev.text.empty()) {
            std::lock_guard<std::mutex> lk(trace_mu);
            turn_thinking += ev.text;
        } else if (ev.kind == RuntimeEvent::Kind::ToolEnd) {
            {
                std::lock_guard<std::mutex> lk(trace_mu);
                ToolTraceEntry te;
                te.id = ev.tool_call_id;
                te.label = ev.tool_name;
                te.kind = ev.tool_name;
                te.detail = ev.tool_args;
                te.ok = ev.ok;
                te.result_preview = ev.text.size() > 200
                    ? ev.text.substr(0, 197) + "..."
                    : ev.text;
                turn_traces.push_back(std::move(te));
            }
            if (ev.depth == 0) {
                sync_progress(/*final_pass=*/false);
            }
        }
        if (opts.on_event) opts.on_event(ev);
    };

    TurnResult res;
    if (target_id == "index" && opts.enable_intent_routing) {
        res = rt.dispatch(prompt, &model_history, "", topts);
    } else {
        res = rt.run_turn(target_spec, model_history, prompt, topts);
    }

    // Commit any remaining messages appended during this turn and attach
    // thinking/tool traces to the final assistant message for replay.
    sync_progress(/*final_pass=*/true);
    bool compaction_updated = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& ah = conversations_[conv_id][target_id];
        if (mid_turn_compaction.generation > 0 &&
            !mid_turn_compaction.summary.empty() &&
            mid_turn_compaction.covered_until >= prefix_len) {
            const size_t durable_covered =
                prior_start + (mid_turn_compaction.covered_until - prefix_len);
            if (durable_covered <= ah.messages.size()) {
                ah.compaction.summary = mid_turn_compaction.summary;
                ah.compaction.covered_until = durable_covered;
                ah.compaction.generation =
                    compaction.generation + mid_turn_compaction.generation;
                if (durable_covered < ah.messages.size()) {
                    ah.compaction.boundary_role = ah.messages[durable_covered].role;
                    ah.compaction.boundary_content = compaction_boundary_content(
                        strip_compaction_preambles(
                            ah.messages[durable_covered].content));
                } else {
                    ah.compaction.boundary_role.clear();
                    ah.compaction.boundary_content.clear();
                }
                ah.compaction.boundary_db_id = 0;
                compaction_updated = true;
            }
        }
        const int effective_last_tokens =
            res.last_input_tokens > 0 ? res.last_input_tokens : res.input_tokens;
        if (effective_last_tokens > 0) {
            ah.last_input_tokens = effective_last_tokens;
        }
        // If final_pass had no new messages beyond the last mid-turn checkpoint,
        // still attach captured thinking/tool traces onto the last assistant msg.
        for (auto it = ah.messages.rbegin(); it != ah.messages.rend(); ++it) {
            if (it->role == "assistant") {
                std::lock_guard<std::mutex> tlk(trace_mu);
                if (!turn_thinking.empty() && it->thinking.empty()) {
                    it->thinking = turn_thinking;
                }
                if (!turn_traces.empty() && it->tool_trace.empty()) {
                    it->tool_trace = turn_traces;
                }
                break;
            }
        }
    }
    if (compaction_updated && opts.on_checkpoint) {
        try { opts.on_checkpoint(); } catch (...) {}
    }

    return res;
}

std::string SessionRuntime::help_topic(const std::string& topic) {
    if (topic == "send")    return "/send <agent> <message> — send a turn directly to a named agent";
    if (topic == "ask")     return "/ask <message> — dispatch a turn through the intent-routed index orchestrator";
    if (topic == "use")     return "/use <agent> — switch the focused pane's active agent";
    if (topic == "agents")  return "/agents — list loaded v2 AgentSpec profiles";
    if (topic == "status")  return "/status — show v2 CoreRuntime and loaded agent status";
    if (topic == "tokens")  return "/tokens — display token usage summary";
    if (topic == "create")  return "/create <id> — create a new v2 AgentSpec JSON profile";
    if (topic == "remove")  return "/remove <id> — remove a loaded agent profile";
    if (topic == "reset")   return "/reset [agent] — clear conversation history for an agent";
    if (topic == "compact") return "/compact [agent] — summarize older turns to reclaim context window";
    if (topic == "model")   return "/model [agent] [model-id] — inspect or change an agent's model";
    if (topic == "pane")    return "/pane <agent> <message> — open a parallel split pane running an agent";
    if (topic == "loop")    return "/loop <agent> <prompt> — run an agent in a background autonomous loop";
    if (topic == "loops")   return "/loops — list running and suspended background loops";
    if (topic == "chat")    return "/chat list|new|switch|search|title|delete|purge — manage conversations";
    if (topic == "diff")    return "/diff review|list|apply|reject|undo — manage streamed unified diff proposals";
    if (topic == "attach")  return "/attach <path>|list|clear — stage images for the next turn";
    if (topic == "fetch")   return "/fetch <url> — fetch readable page text and send to the active agent";
    if (topic == "search")  return "/search <query> [top=N] — web search and send results to the active agent";
    if (topic == "find")    return "/find <text> | /find next|prev — search pane scrollback";
    if (topic == "theme")   return "/theme [name] — browse and switch TUI color themes";
    return {};
}

} // namespace arbiter::core
