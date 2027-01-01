#include "repl/session.h"
#include "repl/session_internal.h"
#include "cli.h"
#include "cli_helpers.h"
#include "core/session_runtime.h"
#include "core/domain_tools.h"
#include "commands.h"
#include "markdown.h"
#include "stream_renderer.h"
#include "render_policy.h"
#include "styled_text.h"
#include "api_server.h"
#include "tenant_store.h"
#include "scheduler.h"
#include "notification_bus.h"
#include "repl/queues.h"
#include "loop_manager.h"
#include "tui/tui.h"
#include "tui/tui_design.h"
#include "tui/stream_filter.h"
#include "tui/tty_guard.h"
#include "tui/confirm_keys.h"
#include "tui/interactive_prompt.h"
#include "tui/prompt_bridge.h"
#include "tui/sidebar.h"
#include "tui/history_sidebar.h"
#include "tui/menu.h"
#include "tui/clipboard.h"
#include "tui/opentui/session.h"
#include "tui/opentui/sidebar_frame.h"
#include "tui/opentui/history_sidebar_frame.h"
#include "tui/opentui/menu_frame.h"
#include "tui/opentui/mouse_decode.h"
#include "tui/opentui/mouse_hit.h"
#include "repl/pane.h"
#include "repl/layout.h"
#include "repl/layout_snapshot.h"
#include "repl/pane_history.h"
#include "repl/prompt_attachments.h"
#include "repl/repl_argv.h"
#include "repl/conversation_store.h"
#include "repl/conversation_titling.h"
#include "repl/transcript_replay.h"
#include "diff/apply.h"
#include "theme.h"
#include "config.h"

#include <iostream>
#include <string>
#include <string_view>
#include <cstdlib>
#include <csignal>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_set>
#include <vector>
#include <ctime>
#include <cstdio>
#include <unistd.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/ioctl.h>

namespace fs = std::filesystem;

namespace arbiter {

std::unique_ptr<Pane> ReplSession::make_pane() {

        auto p = std::make_unique<Pane>();
        // Wire pump wakeup so any output push wakes the drain thread
        // immediately rather than waiting for the next 30ms tick.
        p->output_queue.set_notify_fn([this](){
            if (pump_notify) pump_notify();
        });
        // Streamed ```diff pauses the producer until the user answers —
        // same blocking contract as permission confirms.
        Pane* raw = p.get();
        p->output_queue.set_diff_review_hooks(
            [raw](const std::string& patch) -> int {
                if (!raw) return 0;
                auto prop = raw->diff_proposals.add_patch(patch);
                if (!prop) return 0;
                if (prop->status != arbiter::DiffProposalStatus::Pending &&
                    prop->status != arbiter::DiffProposalStatus::Failed) {
                    return 0;
                }
                return prop->id;
            },
            [this, raw](int id, const std::string& patch) {
                if (!raw || !layout_ptr) return;
                auto prop = raw->diff_proposals.get(id);
                if (!prop) return;
                if (prop->status != arbiter::DiffProposalStatus::Pending &&
                    prop->status != arbiter::DiffProposalStatus::Failed) {
                    return;
                }
                std::string summary = diff_apply_summary_for(*raw);
                if (!prop->error.empty()) {
                    summary = "Previously failed: " + prop->error;
                }
                const auto decision = interactive_prompts.request_diff_review(
                    id, prop->path, summary, patch_preview_lines(patch), raw);
                // AllowAll may already have applied on the main thread.
                auto cur = raw->diff_proposals.get(id);
                if (!cur) return;
                if (decision == InteractiveDecision::Allow ||
                    decision == InteractiveDecision::AllowAll) {
                    if (cur->status == arbiter::DiffProposalStatus::Pending ||
                        cur->status == arbiter::DiffProposalStatus::Failed) {
                        handle_diff_decision(*raw, id, decision);
                    }
                } else if (decision == InteractiveDecision::Deny) {
                    handle_diff_decision(*raw, id, decision);
                }
                // Cancel: leave pending so /diff can resume later.
            });
        p->current_agent = "index";
        p->current_model = orch.get_agent_model(p->current_agent);
        // New splits inherit the focused pane's conversation (same buffer in
        // a new window).  The very first pane binds to the store's active id.
        if (layout_ptr) {
            p->conversation_id = layout_ptr->focused().conversation_id;
        } else {
            p->conversation_id = conversation_active_id();
        }
        pane_history_init(*p);

        p->editor.set_shared_history(shared_history);
        p->editor.set_max_history(1000);
        p->editor.set_palette_items(palette_items);
        p->editor.set_present_fn([this]() { if (pump_notify) pump_notify(); });

        p->editor.set_completion_provider(
            [this](const std::string& buf, const std::string& tok)
            -> std::vector<std::string> {
                auto match = [&](const std::vector<std::string>& candidates) {
                    std::vector<std::string> out;
                    for (auto& c : candidates)
                        if (c.substr(0, tok.size()) == tok) out.push_back(c);
                    return out;
                };
                std::string cmd;
                {
                    std::istringstream iss(buf);
                    iss >> cmd;
                    if (!cmd.empty() && cmd[0] == '/') cmd = cmd.substr(1);
                }
                bool only_cmd = (buf.find(' ') == std::string::npos);
                if (only_cmd || buf.empty()) {
                    return match({"/send","/ask","/use","/agents","/status","/tokens",
                                  "/create","/remove","/reset","/compact","/model",
                                  "/pane","/find",
                                  "/loop","/loops","/log","/watch",
                                  "/kill","/suspend","/resume","/inject",
                                  "/fetch","/attach","/mem","/search","/browse",
                                  "/todo","/schedule","/exec","/diff","/write",
                                  "/read","/list","/map","/mcp","/a2a","/lesson",
                                  "/plan","/theme","/verbose","/accept-edits","/prompts",
                                  "/chat","/quit","/help"});
                }
                if (cmd == "diff") {
                    return match({"review","list","apply","reject","undo"});
                }
                if (cmd == "attach") {
                    return match({"clear","list"});
                }
                if (cmd == "accept-edits") {
                    return match({"on","off"});
                }
                if (cmd == "send" || cmd == "use" || cmd == "loop" || cmd == "model" ||
                    cmd == "reset" || cmd == "compact" || cmd == "pane") {
                    auto agents = orch.list_agents();
                    agents.push_back("index");
                    return match(agents);
                }
                if (cmd == "kill"    || cmd == "suspend" || cmd == "resume" ||
                    cmd == "watch"   || cmd == "log"     || cmd == "inject") {
                    return match(loops.list_ids());
                }
                if (cmd == "mem") return match({"write","read","show","clear","shared",
                                                "search","entries","entry","add"});
                if (cmd == "todo") return match({"list","add","start","done","cancel","reorder"});
                if (cmd == "schedule") return match({"list","cancel","pause","resume"});
                if (cmd == "chat") return match({"list", "new", "switch", "search", "title", "delete", "purge"});
                if (cmd == "mcp") return match({"tools","call"});
                if (cmd == "a2a") return match({"list","call"});
                if (cmd == "theme") return match(arbiter::tui_list_available_themes(dir));
                return {};
            });

        p->editor.set_scroll_handler([this, raw](int direction, int step) {
            // Must serialize against the output pump's drain/draw under
            // layout_mu — replay_load_previous_chunk mutates segments_.
            // The editor calls this without its own mutex: the pump takes
            // layout_mu and then that mutex, so holding both deadlocks.
            std::lock_guard<std::recursive_mutex> lk(layout_mu);
            scroll_pane(*raw, direction, step);
        });
        p->editor.set_code_expand_handler([this, raw]() {
            std::lock_guard<std::recursive_mutex> lk(layout_mu);
            if (pane_history_toggle_code_block(*raw, raw->scroll_offset) && pump_notify) {
                pump_notify();
            }
        });
        p->editor.set_cancel_handler(
            [this, raw]() {
            // Esc clears an active scrollback selection first; a second Esc
            // (or Esc with no selection) cancels the in-flight turn.
            if (pane_history_has_selection(*raw)) {
                pane_history_clear_selection(*raw);
                if (pump_notify) pump_notify();
                return;
            }
            // Esc during a deferred switch/delete wait abandons the pending
            // op without a second global cancel (token cancel already fired).
            if (pending_after_cancel.kind != PendingAfterCancel::Kind::None) {
                const char* status = pending_after_cancel.abandon_status
                    ? pending_after_cancel.abandon_status
                    : "Cancelled";
                pending_after_cancel = {};
                pending_cancel_wait.store(false);
                raw->thinking.stop();
                raw->tui.set_status(status);
                if (pump_notify) pump_notify();
                return;
            }
            // Unblock any in-flight confirm / diff-review waiter before
            // cancelling the turn — otherwise fut.get() hangs and pane
            // close blocks forever in join.
            fail_pending_prompts();
            // Scoped cancel: stop this pane's turn only so sibling panes
            // keep streaming (#46 / #48).  Prefer the pane token; fall back
            // to process-wide cancel only for Esc on the focused pane when
            // no token is installed (legacy / race), never from idle-pane
            // close/delete helpers.
            auto token = std::atomic_load(&raw->turn_cancel);
            if (is_remote() || token) {
                cancel_pane_turn(*raw);
            } else {
                orch.cancel();
                // Idle Esc (no turn token): cancel() still arms hard_cancel
                // for kill-switch semantics, but nothing is in flight — clear
                // so the next intentional user turn is not rejected as
                // cancelled.  If the queue is busy we may be in the race
                // before the token is installed; leave hard_cancel armed.
                if (!raw->cmd_queue.is_busy()) {
                    orch.clear_sticky_cancel();
                }
            }
            raw->multiline_accum.clear();
            raw->output_queue.push_prose(
                {arbiter::styled_activity_line("[interrupted]", StyleId::Error)});
            raw->output_queue.end_message();
        });
        // Chord prefix: Ctrl-w.  Recognized follow-ups: w (next pane),
        // h (horizontal split), v (vertical split), s (sidebar toggle),
        // c (close pane), z (zoom), t/b (history sidebar), f (fleet);
        // Ctrl-w itself is a synonym for 'w'.
        p->editor.set_chord_handler([](char cmd) -> bool {
            return cmd == 'w' || cmd == 'h' || cmd == 's' || cmd == 'v' || cmd == 'c'
                || cmd == 'z' || cmd == 't' || cmd == 'b' || cmd == 'f'
                || cmd == 0x17;
        });
        p->editor.set_mouse_handler([this](const opentui::MouseEvent& ev) {
            return route_mouse(ev);
        });
        // Drag-drop / path paste → pending image attachments on this pane.
        p->editor.set_paste_transform([this, raw](std::string paste) {
            auto result = extract_images_from_paste(paste);
            if (result.attachments.empty() && result.errors.empty()) {
                return paste;  // ordinary text paste
            }
            {
                std::lock_guard<std::mutex> lk(raw->pending_attachments_mu);
                for (auto& a : result.attachments) {
                    raw->pending_attachments.push_back(std::move(a));
                }
                if (!result.errors.empty()) {
                    std::string msg = "attach: " + result.errors.front();
                    if (result.errors.size() > 1) {
                        msg += " (+" + std::to_string(result.errors.size() - 1)
                            + " more)";
                    }
                    raw->tui.set_status(msg);
                } else if (!raw->pending_attachments.empty()) {
                    raw->tui.set_status(
                        "attached "
                        + attachment_status_label(raw->pending_attachments));
                }
            }
            if (pump_notify) pump_notify();
            return result.remaining_text;
        });
        return p;
}

void ReplSession::install_orch_callbacks() {
    // v2 CoreRuntime delivers all turn events through per-turn EventCallback
    // wired by build_pane_turn_options(). Nothing process-global to register.
}

core::SessionTurnOptions ReplSession::build_pane_turn_options(
    Pane& pane,
    StreamRenderer* renderer,
    std::vector<ContentPart> user_parts) {
    core::SessionTurnOptions topts;
    topts.workspace_root = conversation_store.resolved_workspace_root(pane.conversation_id);
    if (topts.workspace_root.empty()) {
        std::error_code ec;
        topts.workspace_root = fs::current_path(ec).string();
    }
    topts.user_parts = std::move(user_parts);
    topts.stream = (renderer != nullptr);
    topts.enable_intent_routing = true;
    topts.cancel = std::atomic_load(&pane.turn_cancel);
    topts.confirm = [this](const ConfirmRequest& req) -> bool {
        return interactive_prompts.request_confirm(req);
    };

    auto& bcfg = topts.tools_cfg;
    bcfg.confirm = topts.confirm;
    bcfg.allow_fs_read = true;
    bcfg.allow_fetch = true;
    if (api_opts.sandbox) {
        SandboxManager* sb = api_opts.sandbox;
        const int64_t tid = conversation_store.tenant_id();
        bcfg.exec_invoker = [sb, tid](const std::string& command) -> std::string {
            auto r = sb->exec(tid, command);
            if (!r.ok && !r.error.empty()) return "ERR: " + r.error;
            std::string out = r.output;
            if (r.exit_status != 0) {
                if (!out.empty() && out.back() != '\n') out += "\n";
                out += "[exit " + std::to_string(r.exit_status) + "]";
            }
            return out;
        };
        bcfg.allow_host_exec = false;
    } else {
        bcfg.allow_host_exec = cfg.exec_allowed && !api_opts.sandbox_enabled;
    }
    bcfg.search_invoker = make_search_invoker(api_opts);
    bcfg.mcp_invoker = make_mcp_invoker(api_opts, [](const std::string& m) {
        std::fprintf(stderr, "[tui-mcp] %s\n", m.c_str());
    });

    int64_t conv_db_id = 0;
    if (!pane.conversation_id.empty()) {
        try { conv_db_id = std::stoll(pane.conversation_id); } catch (...) { conv_db_id = 0; }
    }
    const int64_t tid = conversation_store.tenant_id();
    const std::string a2a_path = api_opts.a2a_agents_path;
    topts.register_extra_tools = [this, tid, conv_db_id, a2a_path](core::ToolRegistry& reg) {
        core::DomainToolsConfig dcfg;
        dcfg.tenants = &conversation_store.tenant_store();
        dcfg.tenant_id = tid;
        dcfg.conversation_id = conv_db_id;
        dcfg.a2a_manager = core::load_a2a_manager(a2a_path, [](const std::string& m) {
            std::fprintf(stderr, "[tui-a2a] %s\n", m.c_str());
        });
        dcfg.on_todos_changed = [this, tid, conv_db_id]() {
            if (tid <= 0) return;
            TenantStore::TodoFilter f;
            f.conversation_id = conv_db_id;
            f.limit = 32;
            std::vector<SidebarTodoEntry> items;
            for (const auto& t : conversation_store.tenant_store().list_todos(tid, f)) {
                if (t.status == "canceled") continue;
                items.push_back(SidebarTodoEntry{
                    static_cast<int>(t.id), t.subject, t.status});
            }
            sidebar.set_todos(std::move(items));
            if (pump_notify) pump_notify();
        };
        dcfg.on_schedules_changed = [this, tid]() {
            if (tid <= 0) return;
            std::vector<SidebarScheduleEntry> items;
            for (const auto& s : conversation_store.tenant_store().list_scheduled_tasks(tid, "", 16)) {
                if (s.status != "active" && s.status != "paused" && s.status != "running") {
                    continue;
                }
                items.push_back(SidebarScheduleEntry{
                    s.id, s.schedule_phrase, s.status});
            }
            sidebar.set_schedules(std::move(items));
            if (pump_notify) pump_notify();
        };
        core::register_domain_tools(reg, dcfg);
    };

    if (renderer) {
        topts.on_text_delta = [renderer](const std::string& delta) {
            renderer->feed(delta);
        };
    }

    Pane* p = &pane;
    const std::string conv_id = pane.conversation_id;
    const std::string pane_agent = pane.current_agent;
    topts.on_checkpoint = [this, conv_id]() {
        if (!conv_id.empty()) {
            conversation_store.mark_dirty(conv_id, orch);
        }
    };
    topts.on_event = [this, p, conv_id, pane_agent](const core::RuntimeEvent& ev) {
        using K = core::RuntimeEvent::Kind;
        switch (ev.kind) {
        case K::TurnStart:
            if (ev.depth == 0) fleet.clear();
            p->thinking.start();
            fleet.on_stream_start(ev.agent_id, ev.stream_id, ev.depth, {},
                                  conv_id, pane_agent);
            fleet.on_agent_start(ev.agent_id, ev.stream_id, ev.depth);
            if (pump_notify) pump_notify();
            break;
        case K::ThinkingDelta:
            if (!ev.text.empty()) {
                p->output_queue.push_thinking(ev.text, ev.agent_id);
                if (pump_notify) pump_notify();
            }
            break;
        case K::ToolStart: {
            ToolActivityEvent view;
            view.phase = ToolActivityEvent::Phase::Started;
            view.id = ev.tool_call_id;
            view.agent_id = ev.agent_id;
            view.label = ev.tool_name;
            view.kind = ev.tool_name;
            view.detail = ev.tool_args;
            p->output_queue.push_tool(view);
            p->tool_indicator.on_started();
            fleet.on_tool_call(ev.stream_id, ev.tool_name, true);
            if (pump_notify) pump_notify();
            break;
        }
        case K::ToolEnd: {
            ToolActivityEvent view;
            view.phase = ToolActivityEvent::Phase::Finished;
            view.id = ev.tool_call_id;
            view.agent_id = ev.agent_id;
            view.label = ev.tool_name;
            view.kind = ev.tool_name;
            view.detail = ev.tool_args;
            view.ok = ev.ok;
            view.result_preview = ev.text.size() > 200
                ? ev.text.substr(0, 197) + "..."
                : ev.text;
            sidebar.record_tool(view.label, view.ok, view.result_preview);
            p->output_queue.push_tool(view);
            p->tool_indicator.bump(view.label, view.ok);
            fleet.on_tool_call(ev.stream_id, ev.tool_name, false);
            if (pump_notify) pump_notify();
            break;
        }
        case K::IntentRouted: {
            auto line = styled_intent_event_line(
                ev.intent.kind, ev.intent.source, ev.intent.target_agent,
                /*applied=*/!ev.intent.target_agent.empty());
            if (line) {
                p->output_queue.push_prose({std::move(*line)});
                p->output_queue.end_message();
            }
            if (pump_notify) pump_notify();
            break;
        }
        case K::TurnEnd: {
            ApiResponse synth;
            synth.ok = ev.ok;
            synth.input_tokens = ev.input_tokens;
            synth.output_tokens = ev.output_tokens;
            synth.has_cost = ev.has_cost;
            synth.cost_usd = ev.cost_usd;
            if (ev.input_tokens + ev.output_tokens > 0) {
                sidebar.record_turn(ev.agent_id, ev.model, synth);
                fleet.on_token_usage(ev.stream_id, ev.input_tokens, ev.output_tokens);
                if (!conv_id.empty()) {
                    conversation_store.add_tokens(
                        conv_id, ev.input_tokens + ev.output_tokens);
                }
            }
            fleet.on_stream_end(
                ev.stream_id,
                ev.ok ? FleetTree::Terminal::Ok : FleetTree::Terminal::Failed);
            if (pump_notify) pump_notify();
            break;
        }
        case K::TextDelta:
        case K::AgentSpawned:
        case K::AgentTeardown:
            break;
        }
    };

    return topts;
}

std::string ReplSession::spawn_pane(const std::string& req_agent,
                                   const std::string& message) {

        if (req_agent != "index" && !orch.has_agent(req_agent))
            return "ERR: no agent '" + req_agent + "'";

        std::lock_guard<std::recursive_mutex> lk(layout_mu);
        clear_mouse_drag();

        if (layout_ptr->pane_count() >= kMaxLayoutSnapshotLeaves) {
            return "ERR: pane cap reached (" +
                   std::to_string(kMaxLayoutSnapshotLeaves) +
                   " open); close one before spawning more";
        }

        Pane* spawner_pane = g_active_pane;
        // Mid-close: main has moved this pane's exec_thread out for join, so
        // the Pane is still in the tree but must not become a parent — that
        // would leave children with a dangling parent_pane after destroy.
        if (spawner_pane && !spawner_pane->exec_thread.joinable()) {
            spawner_pane = nullptr;
        } else if (spawner_pane) {
            bool spawner_alive = false;
            layout_ptr->for_each_pane([&](Pane& p) {
                if (&p == spawner_pane) spawner_alive = true;
            });
            if (!spawner_alive) spawner_pane = nullptr;
        }
        std::string captured_agent = req_agent;
        Pane* new_pane_ptr = layout_ptr->split_focused(
            LayoutTree::Orient::Vertical,
            [this, captured_agent]() -> std::unique_ptr<Pane> {
                auto p = make_pane();
                if (!p) return p;
                p->current_agent = captured_agent;
                p->current_model = orch.get_agent_model(captured_agent);
                pane_history_clear(*p);
                return p;
            },
            /*focus_new=*/false);

        if (!new_pane_ptr) {
            return "ERR: focused pane too small to split";
        }

        Pane& new_pane = *new_pane_ptr;
        new_pane.parent_pane   = spawner_pane;
        new_pane.spawn_message = message;
        new_pane.spawn_flowed.store(false);
        start_pane_thread(new_pane);
        new_pane.cmd_queue.push(message);

        sync_layout_to_terminal();
        layout_ptr->for_each_pane([&](Pane& p) {
            pane_history_set_cols(p, p.tui.cols());
        });
        persist_layout();
        present_holding_lock();

        refresh_focused_input.store(true);
        layout_ptr->focused().editor.interrupt();

        return "OK: spawned pane on agent '" + captured_agent +
               "'; output streams in its own view";
}

}  // namespace arbiter
