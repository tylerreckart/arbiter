#include "core/runtime.h"

#include "embed_route.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace arbiter::core {

namespace {

// Thread-local view of the active TurnOptions so nested native delegation
// tools (spawn_agent / spawn_parallel) inherit cancellation and event sinks.
thread_local const TurnOptions* tl_active_opts = nullptr;

struct ActiveOptsGuard {
    const TurnOptions* prev = nullptr;
    explicit ActiveOptsGuard(const TurnOptions* cur) : prev(tl_active_opts) {
        tl_active_opts = cur;
    }
    ~ActiveOptsGuard() { tl_active_opts = prev; }
    ActiveOptsGuard(const ActiveOptsGuard&) = delete;
    ActiveOptsGuard& operator=(const ActiveOptsGuard&) = delete;
};

struct TeardownGuard {
    std::function<void()> fn;
    ~TeardownGuard() {
        if (fn) fn();
    }
};

bool is_cancelled(const TurnOptions& opts, const ApiClient& client) {
    if (client.hard_cancelled()) return true;
    if (opts.cancel && opts.cancel->is_cancelled()) return true;
    return false;
}

void emit_event(const TurnOptions& opts, const RuntimeEvent& ev) {
    if (opts.on_event) opts.on_event(ev);
}

std::string truncate_preview(const std::string& s, size_t max_chars = 240) {
    if (s.size() <= max_chars) return s;
    return s.substr(0, max_chars) + "...";
}

// UTF-8-safe head+tail truncation for oversized tool outputs so both leading
// headers and trailing errors/summaries survive into the model context.
std::string truncate_tool_output(std::string output,
                                 size_t max_chars,
                                 bool& was_truncated) {
    was_truncated = false;
    if (max_chars == 0 || output.size() <= max_chars) return output;

    was_truncated = true;
    const size_t total = output.size();

    auto snap_utf8_end = [&](size_t pos) {
        while (pos > 0 &&
               (static_cast<unsigned char>(output[pos]) & 0xC0) == 0x80) {
            --pos;
        }
        return pos;
    };
    auto snap_utf8_start = [&](size_t pos) {
        while (pos < output.size() &&
               (static_cast<unsigned char>(output[pos]) & 0xC0) == 0x80) {
            ++pos;
        }
        return pos;
    };

    if (max_chars < 160) {
        return output.substr(0, snap_utf8_end(max_chars));
    }

    // Reserve space for the middle marker using worst-case digit counts.
    const std::string sample_marker =
        "\n\n...[truncated " + std::to_string(total) + " of " +
        std::to_string(total) +
        " chars; narrow query or use offset/limit]...\n\n";
    if (sample_marker.size() >= max_chars) {
        return output.substr(0, snap_utf8_end(max_chars));
    }

    const size_t budget = max_chars - sample_marker.size();
    const size_t head_len = snap_utf8_end((budget * 3) / 4);
    const size_t tail_budget = budget > head_len ? (budget - head_len) : 0;
    const size_t tail_start = snap_utf8_start(total - tail_budget);
    const size_t omitted = tail_start > head_len ? (tail_start - head_len) : 0;

    const std::string marker =
        "\n\n...[truncated " + std::to_string(omitted) + " of " +
        std::to_string(total) +
        " chars; narrow query or use offset/limit]...\n\n";

    std::string out;
    out.reserve(head_len + marker.size() + (total - tail_start));
    out.append(output, 0, head_len);
    out.append(marker);
    out.append(output, tail_start, total - tail_start);
    return out;
}

std::vector<std::string> parse_string_list(const JsonValue& obj, const char* key) {
    std::vector<std::string> out;
    auto v = obj.get(key);
    if (!v || !v->is_array()) return out;
    for (const auto& item : v->as_array()) {
        if (item && item->is_string() && !item->as_string().empty()) {
            out.push_back(item->as_string());
        }
    }
    return out;
}

std::atomic<uint64_t> g_jit_seq{1};

std::string next_jit_id(const std::string& prefix) {
    return prefix + "-" + std::to_string(g_jit_seq.fetch_add(1, std::memory_order_relaxed));
}

} // namespace

CoreRuntime::CoreRuntime(ApiClient& client,
                         ToolRegistry registry,
                         JitConfig jit_cfg,
                         IntentConfig intent_cfg,
                         IntentRouteConfig route_cfg)
    : client_(client),
      registry_(std::move(registry)),
      jit_cfg_(std::move(jit_cfg)),
      intent_cfg_(std::move(intent_cfg)),
      route_cfg_(std::move(route_cfg)) {
    if (intent_cfg_.mode == "off") {
        intent_cfg_.mode = "heuristic";
    }
    register_jit_delegation_tools();
}

void CoreRuntime::register_profile(AgentSpec spec) {
    if (spec.id.empty()) return;
    if (profiles_.find(spec.id) == profiles_.end()) {
        profile_order_.push_back(spec.id);
    }
    std::string key = spec.id;
    profiles_[key] = std::move(spec);
}

const AgentSpec* CoreRuntime::find_profile(const std::string& id) const {
    auto it = profiles_.find(id);
    return it == profiles_.end() ? nullptr : &it->second;
}

std::vector<AgentSpec> CoreRuntime::profiles() const {
    std::vector<AgentSpec> out;
    out.reserve(profile_order_.size());
    for (const auto& id : profile_order_) {
        auto it = profiles_.find(id);
        if (it != profiles_.end()) out.push_back(it->second);
    }
    return out;
}

void CoreRuntime::register_jit_delegation_tools() {
    if (!registry_.has("spawn_agent")) {
        registry_.register_tool(
            ToolDefinition{
                "spawn_agent",
                "Spawn an ephemeral JIT sub-agent with a scoped subset of your tools to complete a focused subtask.",
                R"({"type":"object","properties":{"task":{"type":"string","description":"Concrete subtask for the ephemeral sub-agent"},"tools":{"type":"array","items":{"type":"string"},"description":"Optional subset of your allowed tools to grant the sub-agent"},"model":{"type":"string","description":"Optional model override"},"instructions":{"type":"string","description":"Optional short system instruction for the sub-agent"}},"required":["task"]})",
            },
            [this](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string task = args.get_string("task");
                if (task.empty()) return {false, "ERR: spawn_agent requires 'task'", {}};
                if (ctx.depth + 1 > jit_cfg_.max_depth) {
                    return {false, "ERR: max JIT spawn depth (" +
                                   std::to_string(jit_cfg_.max_depth) + ") exceeded", {}};
                }

                const auto requested = parse_string_list(args, "tools");
                const bool allow_child_spawn = (ctx.depth + 1 < jit_cfg_.max_depth);

                AgentSpec child;
                child.id = next_jit_id("jit");
                child.description = "Ephemeral JIT child of " + ctx.agent_id;
                child.model = args.get_string("model");
                if (child.model.empty()) {
                    child.model = !jit_cfg_.default_model.empty()
                        ? jit_cfg_.default_model
                        : jit_cfg_.strong_model;
                }
                child.instructions = args.get_string("instructions");
                child.tools = attenuate_tools(
                    ctx.caller_tools, requested, registry_.names(), allow_child_spawn);
                child.max_tokens = jit_cfg_.max_tokens;
                child.max_turns = jit_cfg_.max_turns;
                child.temperature = jit_cfg_.temperature;

                TurnOptions child_opts;
                if (tl_active_opts) {
                    child_opts = *tl_active_opts;
                    child_opts.on_text_delta = nullptr;  // don't interleave child prose on parent stream
                    child_opts.stream = false;
                    child_opts.user_parts.clear();
                    child_opts.compaction_state = nullptr;  // ephemeral child owns its own history
                }
                child_opts.workspace_root = ctx.workspace_root;
                child_opts.depth = ctx.depth + 1;
                if (!child_opts.confirm) child_opts.confirm = ctx.confirm;

                TurnResult res = run_ephemeral(child, task, child_opts);
                if (!res.ok) {
                    return {false, "ERR: sub-agent failed: " + res.error, {}};
                }
                return {true, res.content, {}};
            });
    }

    if (!registry_.has("spawn_parallel")) {
        registry_.register_tool(
            ToolDefinition{
                "spawn_parallel",
                "Spawn multiple ephemeral JIT sub-agents concurrently to work on independent subtasks.",
                R"({"type":"object","properties":{"tasks":{"type":"array","items":{"type":"object","properties":{"task":{"type":"string"},"tools":{"type":"array","items":{"type":"string"}},"model":{"type":"string"},"instructions":{"type":"string"}},"required":["task"]}}},"required":["tasks"]})",
            },
            [this](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                auto arr = args.get("tasks");
                if (!arr || !arr->is_array() || arr->as_array().empty()) {
                    return {false, "ERR: spawn_parallel requires non-empty 'tasks' array", {}};
                }
                if (ctx.depth + 1 > jit_cfg_.max_depth) {
                    return {false, "ERR: max JIT spawn depth (" +
                                   std::to_string(jit_cfg_.max_depth) + ") exceeded", {}};
                }
                const auto& items = arr->as_array();
                if (static_cast<int>(items.size()) > jit_cfg_.max_parallel) {
                    return {false, "ERR: spawn_parallel capped at " +
                                   std::to_string(jit_cfg_.max_parallel) + " tasks", {}};
                }

                const bool allow_child_spawn = (ctx.depth + 1 < jit_cfg_.max_depth);
                std::vector<std::pair<AgentSpec, std::string>> batch;
                batch.reserve(items.size());
                for (const auto& item : items) {
                    if (!item || !item->is_object()) {
                        return {false, "ERR: each spawn_parallel entry must be an object", {}};
                    }
                    const std::string task = item->get_string("task");
                    if (task.empty()) {
                        return {false, "ERR: each spawn_parallel entry requires 'task'", {}};
                    }
                    AgentSpec child;
                    child.id = next_jit_id("jit");
                    child.description = "Parallel JIT child of " + ctx.agent_id;
                    child.model = item->get_string("model");
                    if (child.model.empty()) {
                        child.model = !jit_cfg_.default_model.empty()
                            ? jit_cfg_.default_model
                            : jit_cfg_.strong_model;
                    }
                    child.instructions = item->get_string("instructions");
                    child.tools = attenuate_tools(
                        ctx.caller_tools,
                        parse_string_list(*item, "tools"),
                        registry_.names(),
                        allow_child_spawn);
                    child.max_tokens = jit_cfg_.max_tokens;
                    child.max_turns = jit_cfg_.max_turns;
                    child.temperature = jit_cfg_.temperature;
                    batch.emplace_back(std::move(child), task);
                }

                TurnOptions child_opts;
                if (tl_active_opts) {
                    child_opts = *tl_active_opts;
                    child_opts.on_text_delta = nullptr;
                    child_opts.stream = false;
                    child_opts.user_parts.clear();
                    child_opts.compaction_state = nullptr;  // parallel children must not share parent compaction state
                }
                child_opts.workspace_root = ctx.workspace_root;
                child_opts.depth = ctx.depth + 1;
                if (!child_opts.confirm) child_opts.confirm = ctx.confirm;

                auto results = run_parallel(batch, child_opts);
                auto out_arr = jarr();
                bool any_ok = false;
                for (size_t i = 0; i < results.size(); ++i) {
                    auto entry = jobj();
                    auto& em = entry->as_object_mut();
                    em["agent_id"] = jstr(results[i].agent_id);
                    em["ok"] = jbool(results[i].ok);
                    em["output"] = jstr(results[i].ok ? results[i].content : results[i].error);
                    if (results[i].ok) any_ok = true;
                    out_arr->as_array_mut().push_back(entry);
                }
                return {any_ok, json_serialize(*out_arr), {}};
            });
    }
}

TurnResult CoreRuntime::run_turn(const AgentSpec& spec,
                                 std::vector<Message>& history,
                                 const std::string& user_message,
                                 const TurnOptions& opts) {
    TurnResult out;
    out.agent_id = spec.id;
    out.model = !spec.model.empty() ? spec.model : jit_cfg_.default_model;

    if (out.model.empty()) {
        out.ok = false;
        out.error = "No model configured for agent '" + spec.id + "'";
        out.error_type = "config_error";
        return out;
    }

    std::optional<RequestCancelScope> cancel_scope;
    if (opts.cancel) {
        cancel_scope.emplace(client_, opts.cancel);
    }
    ActiveOptsGuard opts_guard(&opts);

    if (is_cancelled(opts, client_)) {
        out.ok = false;
        out.error = "request cancelled";
        out.error_type = "cancelled";
        return out;
    }

    const int sid = next_stream_id_.fetch_add(1);
    out.stream_id = sid;

    Message user_msg;
    user_msg.role = "user";
    user_msg.content = user_message;
    if (!opts.user_parts.empty()) {
        user_msg.parts = opts.user_parts;
    }
    history.push_back(std::move(user_msg));

    {
        RuntimeEvent ev;
        ev.kind = RuntimeEvent::Kind::TurnStart;
        ev.agent_id = spec.id;
        ev.model = out.model;
        ev.stream_id = sid;
        ev.turn = 0;
        ev.depth = opts.depth;
        emit_event(opts, ev);
    }

    auto finish = [&](int turn_idx) -> TurnResult {
        RuntimeEvent ev;
        ev.kind = RuntimeEvent::Kind::TurnEnd;
        ev.agent_id = spec.id;
        ev.model = out.model;
        ev.stream_id = sid;
        ev.ok = out.ok;
        ev.text = out.ok ? out.content : out.error;
        ev.turn = turn_idx;
        ev.depth = opts.depth;
        ev.input_tokens = out.input_tokens;
        ev.output_tokens = out.output_tokens;
        ev.has_cost = out.has_cost;
        ev.cost_usd = out.cost_usd;
        emit_event(opts, ev);
        return out;
    };

    const auto tool_defs = registry_.definitions_for(spec.tools);
    const int max_tool_turns = std::max(1, spec.max_turns);
    const bool use_stream = opts.stream || static_cast<bool>(opts.on_text_delta);
    const int max_parallel_tools = std::max(
        1, opts.max_parallel_tools > 0 ? opts.max_parallel_tools : jit_cfg_.max_parallel);

    CompactionState local_compaction;
    CompactionState* comp_state = opts.compaction_state
        ? opts.compaction_state
        : (opts.compaction_config ? &local_compaction : nullptr);
    const std::string comp_model = !opts.compaction_model.empty()
        ? opts.compaction_model
        : out.model;
    const std::string pinned_task = user_message.empty()
        ? std::string{}
        : ("Active user request:\n" + compaction_boundary_content(user_message));
    int last_prompt_tokens = 0;
    size_t last_sent_chars = 0;

    for (int turn = 0; turn <= max_tool_turns; ++turn) {
        if (is_cancelled(opts, client_)) {
            out.ok = false;
            out.error = "request cancelled";
            out.error_type = "cancelled";
            return finish(turn);
        }

        const bool final_synthesis_only = (turn == max_tool_turns);
        if (final_synthesis_only) {
            out.budget_exhausted = true;
        }

        std::vector<Message> model_view =
            (comp_state && !comp_state->summary.empty())
                ? build_model_messages(history, *comp_state)
                : history;
        size_t model_chars = model_view_char_count(model_view);

        if (turn > 0 && opts.compaction_config && opts.compaction_config->enabled && comp_state) {
            const size_t uncompacted_len =
                history.size() > comp_state->covered_until
                    ? (history.size() - comp_state->covered_until)
                    : 0;
            // Account for assistant + tool output appended since the previous
            // request so large tool batches cannot slip past a known-window
            // token check before the next API call is sent.
            int estimated_prompt_tokens = last_prompt_tokens;
            if (estimated_prompt_tokens > 0 && model_chars > last_sent_chars) {
                const size_t added_chars = model_chars - last_sent_chars;
                const size_t added_tokens = (added_chars + 3) / 4;
                const size_t max_add = static_cast<size_t>(
                    std::numeric_limits<int>::max() - estimated_prompt_tokens);
                estimated_prompt_tokens +=
                    static_cast<int>(std::min(added_tokens, max_add));
            }
            if (should_auto_compact(*opts.compaction_config,
                                    estimated_prompt_tokens,
                                    out.model,
                                    uncompacted_len,
                                    model_chars)) {
                const size_t prev_covered = comp_state->covered_until;
                CompactionUsage comp_usage;
                const bool compacted_ok = run_compaction(
                    client_, comp_model, history, *comp_state,
                    *opts.compaction_config, pinned_task,
                    /*allow_mid_turn=*/true, &comp_usage);
                out.input_tokens += comp_usage.input_tokens;
                out.output_tokens += comp_usage.output_tokens;
                if (comp_usage.has_cost) {
                    out.has_cost = true;
                    out.cost_usd += comp_usage.cost_usd;
                }
                if (compacted_ok) {
                    model_view = build_model_messages(history, *comp_state);
                    model_chars = model_view_char_count(model_view);
                    last_prompt_tokens = 0;
                    out.compactions_performed++;
                    const size_t compacted = comp_state->covered_until > prev_covered
                        ? (comp_state->covered_until - prev_covered)
                        : 0;
                    RuntimeEvent cev;
                    cev.kind = RuntimeEvent::Kind::ContextCompacted;
                    cev.agent_id = spec.id;
                    cev.model = out.model;
                    cev.stream_id = sid;
                    cev.turn = turn;
                    cev.depth = opts.depth;
                    cev.text = "Compacted " + std::to_string(compacted) +
                               " earlier tool-loop messages (generation " +
                               std::to_string(comp_state->generation) + ").";
                    emit_event(opts, cev);
                }
            }
        }

        last_sent_chars = model_chars;

        ApiRequest req;
        req.model = out.model;
        req.system_prompt = spec.instructions;
        req.messages = std::move(model_view);
        req.max_tokens = spec.max_tokens;
        req.temperature = spec.temperature;
        if (!final_synthesis_only && !tool_defs.empty()) {
            req.tools = tool_defs;
            req.tool_choice = "auto";
        }

        ApiResponse resp;
        if (use_stream) {
            resp = client_.stream(req, [&](const std::string& delta) {
                if (opts.on_text_delta) opts.on_text_delta(delta);
                if (opts.on_event) {
                    RuntimeEvent tev;
                    tev.kind = RuntimeEvent::Kind::TextDelta;
                    tev.agent_id = spec.id;
                    tev.model = out.model;
                    tev.stream_id = sid;
                    tev.text = delta;
                    tev.turn = turn;
                    tev.depth = opts.depth;
                    opts.on_event(tev);
                }
            });
        } else {
            resp = client_.complete(req);
        }

        out.turns_used++;
        out.input_tokens += resp.input_tokens;
        if (resp.input_tokens > 0) {
            last_prompt_tokens = resp.input_tokens;
            out.last_input_tokens = resp.input_tokens;
        }
        out.output_tokens += resp.output_tokens;
        if (resp.has_cost) {
            out.has_cost = true;
            out.cost_usd += resp.cost_usd;
        }
        if (!resp.reasoning.empty()) {
            if (!out.thinking.empty()) out.thinking += "\n";
            out.thinking += resp.reasoning;
            RuntimeEvent rev;
            rev.kind = RuntimeEvent::Kind::ThinkingDelta;
            rev.agent_id = spec.id;
            rev.model = out.model;
            rev.stream_id = sid;
            rev.text = resp.reasoning;
            rev.turn = turn;
            rev.depth = opts.depth;
            emit_event(opts, rev);
        }

        if (!resp.ok) {
            out.ok = false;
            out.error = resp.error;
            out.error_type = resp.error_type;
            return finish(turn);
        }

        Message asst;
        asst.role = "assistant";
        asst.content = resp.content;
        asst.thinking = resp.reasoning;
        asst.tool_calls = resp.tool_calls;
        history.push_back(std::move(asst));

        if (resp.tool_calls.empty() || final_synthesis_only) {
            out.ok = true;
            out.content = resp.content;
            return finish(turn);
        }

        ToolContext tctx;
        tctx.agent_id = spec.id;
        tctx.workspace_root = opts.workspace_root;
        tctx.depth = opts.depth;
        tctx.caller_tools = spec.tools;
        tctx.cancel = opts.cancel ? opts.cancel->cancel_flag() : nullptr;
        tctx.confirm = opts.confirm;

        std::vector<ContentPart> extra_attachments;

        auto emit_tool_start = [&](const ToolCall& tc) {
            RuntimeEvent ev;
            ev.kind = RuntimeEvent::Kind::ToolStart;
            ev.agent_id = spec.id;
            ev.model = out.model;
            ev.stream_id = sid;
            ev.tool_call_id = tc.id;
            ev.tool_name = tc.name;
            ev.tool_args = tc.arguments;
            ev.turn = turn;
            ev.depth = opts.depth;
            emit_event(opts, ev);
        };

        auto commit_tool_result = [&](const ToolCall& tc, ToolResult tres) {
            out.tool_calls_executed++;
            bool truncated = false;
            std::string bounded = truncate_tool_output(
                std::move(tres.output), opts.max_tool_output_chars, truncated);
            if (truncated) out.tool_outputs_truncated++;
            const std::string preview = truncate_preview(bounded);

            Message tmsg;
            tmsg.role = "tool";
            tmsg.tool_call_id = tc.id;
            tmsg.tool_name = tc.name;
            tmsg.tool_is_error = !tres.ok;
            tmsg.content = std::move(bounded);
            history.push_back(std::move(tmsg));

            RuntimeEvent ev;
            ev.kind = RuntimeEvent::Kind::ToolEnd;
            ev.agent_id = spec.id;
            ev.model = out.model;
            ev.stream_id = sid;
            ev.tool_call_id = tc.id;
            ev.tool_name = tc.name;
            ev.tool_args = tc.arguments;
            ev.ok = tres.ok;
            ev.text = preview;
            ev.turn = turn;
            ev.depth = opts.depth;
            emit_event(opts, ev);

            for (auto& att : tres.attachments) {
                extra_attachments.push_back(std::move(att));
            }
        };

        // Partition tool calls into contiguous runs: runs of >= 2 concurrent-safe
        // (read-only) calls execute in parallel while preserving exact causality
        // around mutating calls and deterministic history/event ordering.
        const size_t total_calls = resp.tool_calls.size();
        auto append_cancelled_replies_from = [&](size_t start_idx) {
            for (size_t j = start_idx; j < total_calls; ++j) {
                const auto& rem = resp.tool_calls[j];
                Message tmsg;
                tmsg.role = "tool";
                tmsg.tool_call_id = rem.id;
                tmsg.tool_name = rem.name;
                tmsg.tool_is_error = true;
                tmsg.content = "ERR: cancelled";
                history.push_back(std::move(tmsg));
            }
        };

        for (size_t idx = 0; idx < total_calls; ) {
            if (is_cancelled(opts, client_)) {
                append_cancelled_replies_from(idx);
                out.ok = false;
                out.error = "request cancelled";
                out.error_type = "cancelled";
                return finish(turn);
            }

            const bool first_safe =
                max_parallel_tools > 1 && registry_.is_concurrent_safe(resp.tool_calls[idx]);
            size_t end = idx + 1;
            if (first_safe) {
                while (end < total_calls &&
                       registry_.is_concurrent_safe(resp.tool_calls[end])) {
                    ++end;
                }
            }

            const size_t wave_len = end - idx;
            if (wave_len == 1) {
                const auto& tc = resp.tool_calls[idx];
                emit_tool_start(tc);
                ToolResult tres = registry_.invoke(tc, spec.tools, tctx);
                commit_tool_result(tc, std::move(tres));
            } else {
                for (size_t k = 0; k < wave_len; ++k) {
                    emit_tool_start(resp.tool_calls[idx + k]);
                }

                std::vector<ToolResult> wave_results(wave_len);
                std::atomic<size_t> cursor{0};
                const size_t workers_n = std::min(
                    wave_len, static_cast<size_t>(max_parallel_tools));
                std::vector<std::thread> workers;
                workers.reserve(workers_n);
                for (size_t w = 0; w < workers_n; ++w) {
                    workers.emplace_back([&]() {
                        for (;;) {
                            const size_t k = cursor.fetch_add(1, std::memory_order_relaxed);
                            if (k >= wave_len) break;
                            if (is_cancelled(opts, client_)) {
                                wave_results[k] = ToolResult{false, "ERR: cancelled", {}};
                                continue;
                            }
                            wave_results[k] = registry_.invoke(
                                resp.tool_calls[idx + k], spec.tools, tctx);
                        }
                    });
                }
                for (auto& th : workers) th.join();

                // Always commit every call in the wave (pairing every ToolStart
                // with a ToolEnd and preserving tool_call -> tool_result parity).
                for (size_t k = 0; k < wave_len; ++k) {
                    commit_tool_result(resp.tool_calls[idx + k], std::move(wave_results[k]));
                }

                if (is_cancelled(opts, client_)) {
                    append_cancelled_replies_from(end);
                    out.ok = false;
                    out.error = "request cancelled";
                    out.error_type = "cancelled";
                    return finish(turn);
                }
            }
            idx = end;
        }

        if (!extra_attachments.empty()) {
            Message att_msg;
            att_msg.role = "user";
            ContentPart lead;
            lead.kind = ContentPart::TEXT;
            lead.text = "Tool attachments:";
            att_msg.parts.push_back(std::move(lead));
            for (auto& att : extra_attachments) {
                att_msg.parts.push_back(std::move(att));
            }
            history.push_back(std::move(att_msg));
        }
    }

    out.ok = false;
    out.error = "Tool loop terminated unexpectedly";
    out.error_type = "internal_error";
    return finish(max_tool_turns);
}

TurnResult CoreRuntime::run_ephemeral(const AgentSpec& spec,
                                      const std::string& task,
                                      const TurnOptions& opts) {
    const std::string model = !spec.model.empty() ? spec.model : jit_cfg_.default_model;
    {
        RuntimeEvent ev;
        ev.kind = RuntimeEvent::Kind::AgentSpawned;
        ev.agent_id = spec.id;
        ev.model = model;
        ev.depth = opts.depth;
        emit_event(opts, ev);
    }

    bool teardown_ok = false;
    std::string teardown_note;
    TeardownGuard guard{[&] {
        RuntimeEvent ev;
        ev.kind = RuntimeEvent::Kind::AgentTeardown;
        ev.agent_id = spec.id;
        ev.model = model;
        ev.ok = teardown_ok;
        ev.text = teardown_note;
        ev.depth = opts.depth;
        emit_event(opts, ev);
    }};

    std::vector<Message> ephemeral_history;
    TurnResult res = run_turn(spec, ephemeral_history, task, opts);
    teardown_ok = res.ok;
    teardown_note = res.ok ? "" : res.error;
    return res;
}

std::vector<TurnResult> CoreRuntime::run_parallel(
    const std::vector<std::pair<AgentSpec, std::string>>& tasks,
    const TurnOptions& opts) {
    std::vector<TurnResult> results(tasks.size());
    if (tasks.empty()) return results;

    if (static_cast<int>(tasks.size()) > jit_cfg_.max_parallel) {
        for (size_t i = 0; i < tasks.size(); ++i) {
            results[i].ok = false;
            results[i].agent_id = tasks[i].first.id;
            results[i].error = "parallel batch exceeds max_parallel (" +
                               std::to_string(jit_cfg_.max_parallel) + ")";
            results[i].error_type = "limit_exceeded";
        }
        return results;
    }

    // Serialize event callbacks across worker threads so callers do not need
    // their own mutex inside opts.on_event.
    std::mutex event_mu;
    TurnOptions shared_opts = opts;
    shared_opts.stream = false;
    shared_opts.on_text_delta = nullptr;
    if (opts.on_event) {
        shared_opts.on_event = [&event_mu, cb = opts.on_event](const RuntimeEvent& ev) {
            std::lock_guard<std::mutex> lk(event_mu);
            cb(ev);
        };
    }

    std::vector<std::thread> threads;
    threads.reserve(tasks.size());
    for (size_t i = 0; i < tasks.size(); ++i) {
        threads.emplace_back([this, &tasks, &results, &shared_opts, i]() {
            results[i] = run_ephemeral(tasks[i].first, tasks[i].second, shared_opts);
        });
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    return results;
}

std::vector<IntentRosterEntry> CoreRuntime::build_roster() const {
    if (profiles_.empty()) {
        return default_jit_intent_roster();
    }
    std::vector<IntentRosterEntry> roster;
    roster.reserve(profile_order_.size());
    for (const auto& id : profile_order_) {
        auto it = profiles_.find(id);
        if (it != profiles_.end()) roster.push_back(to_roster_entry(it->second));
    }
    return roster;
}

IntentRouteOutcome CoreRuntime::route(const std::string& text,
                                      const std::string& requested_agent,
                                      bool fresh_ingress) {
    IntentInput in;
    in.text = text;
    in.requested_agent = requested_agent;
    in.roster = build_roster();

    // Resolve embedder: explicit test/custom seam, or process-wide bge-small
    // router when opted in and ready.
    EmbedDecideFn embed = embed_router_;
    if (!embed && use_process_embed_router_ && EmbeddingRouter::instance().ready()) {
        const double temp = route_cfg_.embed_temperature;
        embed = [temp](const DecisionRequest& req) {
            return EmbeddingRouter::instance().decide(req, temp);
        };
    }

    if (embed || route_cfg_.live || luna_router_) {
        auto outcome = route_intent_live(
            in, intent_cfg_, route_cfg_, route_cache_,
            luna_router_, /*context_load=*/{}, embed);
        if (!fresh_ingress) {
            outcome.intent.target_agent.clear();
        }
        return outcome;
    }

    IntentRouteOutcome outcome;
    outcome.intent = resolve_intent(in, intent_cfg_, intent_llm_);
    outcome.timings.tier = outcome.intent.source.empty() ? "fallback" : outcome.intent.source;
    if (!fresh_ingress) {
        outcome.intent.target_agent.clear();
    }
    return outcome;
}

TurnResult CoreRuntime::dispatch(const std::string& message,
                                 std::vector<Message>* history,
                                 const std::string& requested_agent,
                                 const TurnOptions& opts) {
    const bool fresh_ingress = (history == nullptr || history->empty());
    IntentRouteOutcome routed = route(message, requested_agent, fresh_ingress);

    {
        RuntimeEvent ev;
        ev.kind = RuntimeEvent::Kind::IntentRouted;
        ev.agent_id = routed.intent.target_agent;
        ev.intent = routed.intent;
        ev.depth = opts.depth;
        emit_event(opts, ev);
    }

    // 1. Explicit registered profile.
    // 2. Routed registered profile.
    // 3. Synthesized ephemeral JIT AgentSpec (zero static catalog required).
    AgentSpec spec;
    const AgentSpec* picked = nullptr;
    if (!requested_agent.empty()) {
        picked = find_profile(requested_agent);
    }
    if (!picked && !routed.intent.target_agent.empty()) {
        picked = find_profile(routed.intent.target_agent);
    }

    if (picked) {
        spec = *picked;
        if (spec.model.empty()) spec.model = jit_cfg_.default_model;
        if (routed.timings.difficulty_known) {
            IntentRouteConfig effective = route_cfg_;
            if (effective.cheap_model.empty()) effective.cheap_model = jit_cfg_.cheap_model;
            if (effective.strong_model.empty()) effective.strong_model = jit_cfg_.strong_model;
            std::string chosen = select_executor_model(
                spec.model, jit_cfg_.strong_model,
                routed.timings.difficulty, true, effective);
            if (!chosen.empty()) spec.model = std::move(chosen);
        }
    } else {
        // When routing matched a virtual JIT roster id (e.g. "code", "research",
        // "ops", "review", "plan"), carry that into intent.kind if unknown so
        // synthesis scopes the toolset accurately.
        Intent effective_intent = routed.intent;
        if ((effective_intent.kind.empty() || effective_intent.kind == "unknown") &&
            !effective_intent.target_agent.empty()) {
            effective_intent.kind = effective_intent.target_agent;
        }
        spec = synthesize_for_intent(
            effective_intent,
            jit_cfg_,
            registry_.names(),
            routed.timings.difficulty,
            routed.timings.difficulty_known,
            &route_cfg_);
    }

    TurnResult res = history
        ? run_turn(spec, *history, message, opts)
        : run_ephemeral(spec, message, opts);
    res.intent = routed.intent;
    return res;
}

ReconcileResult CoreRuntime::reconcile(const ReconcileSpec& spec,
                                       ReconcileHooks hooks,
                                       const TurnOptions& opts) {
    if (!hooks.agent_turn && !hooks.implement) {
        hooks.agent_turn = [this, opts](const ReconcileAgentCover& cover,
                                        const StateContract& contract,
                                        const std::string& workspace_root,
                                        std::atomic<bool>* cancel) -> ReconcileAgentTurn {
            ReconcileAgentTurn turn;
            turn.agent_id = cover.agent_id;
            turn.clone_id = cover.clone_id;

            AgentSpec worker;
            if (const AgentSpec* prof = find_profile(cover.agent_id)) {
                worker = *prof;
                worker.id = cover.clone_id.empty() ? prof->id : cover.clone_id;
                if (worker.model.empty()) worker.model = jit_cfg_.default_model;
            } else {
                std::unordered_set<std::string> wanted(
                    cover.clause_ids.begin(), cover.clause_ids.end());
                std::vector<StateClause> slice;
                for (const auto& c : contract.clauses) {
                    if (wanted.count(c.id)) slice.push_back(c);
                }
                worker = synthesize_for_clauses(
                    slice, cover.clone_id, jit_cfg_, registry_.names());
            }

            TurnOptions child_opts = opts;
            child_opts.workspace_root = workspace_root;
            child_opts.stream = false;
            child_opts.on_text_delta = nullptr;
            child_opts.compaction_state = nullptr;
            if (cancel && cancel->load(std::memory_order_acquire)) {
                turn.ok = false;
                turn.note = "cancelled";
                return turn;
            }
            // Bridge reconcile's raw atomic<bool>* cancel flag if no CancelToken
            // was supplied by the caller.
            if (cancel && !child_opts.cancel) {
                child_opts.cancel = std::make_shared<CancelToken>();
            }
            std::atomic<bool> stop_watch{false};
            std::thread watcher;
            if (cancel && child_opts.cancel) {
                watcher = std::thread([cancel, tok = child_opts.cancel, &stop_watch]() {
                    while (!stop_watch.load(std::memory_order_acquire)) {
                        if (cancel->load(std::memory_order_acquire)) {
                            tok->request_cancel();
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                });
            }

            TurnResult res = run_ephemeral(worker, cover.prompt, child_opts);

            stop_watch.store(true, std::memory_order_release);
            if (watcher.joinable()) watcher.join();

            turn.ok = res.ok;
            turn.note = res.ok ? res.content : res.error;
            return turn;
        };
    }

    return arbiter::run_reconcile(spec, hooks);
}

} // namespace arbiter::core
