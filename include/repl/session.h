#pragma once
// ReplSession — shared state + method surface for the interactive TUI/REPL.
//
// cmd_interactive() constructs one session and drives boot → input loop →
// shutdown. Method bodies live in the peeled src/repl/*.cpp translation units.

#include "api_server.h"
#include "config.h"
#include "core/session_runtime.h"
#include "loop_manager.h"
#include "notification_bus.h"
#include "remote/api_client.h"
#include "remote/connect_config.h"
#include "repl/conversation_store.h"
#include "repl/layout.h"
#include "repl/pane.h"
#include "repl/pane_history.h"
#include "sandbox.h"
#include "scheduler.h"
#include "tui/fleet.h"
#include "tui/history_sidebar.h"
#include "tui/interactive_prompt.h"
#include "tui/opentui/mouse_decode.h"
#include "tui/opentui/pane_input_editor.h"
#include "tui/opentui/pane_scroll_view.h"
#include "tui/opentui/session.h"
#include "tui/opentui/shared_input_history.h"
#include "tui/palette.h"
#include "tui/sidebar.h"
#include "tui/menu.h"
#include "tui/tty_guard.h"
#include "tui/tui.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace arbiter {

struct ReplSession {
    // ── Nested request / gesture types ─────────────────────────────────────
    struct PendingClose {
        Pane*       pane = nullptr;
        std::string agent_id;
    };

    struct PendingConversationOp {
        bool switch_op = false;
        bool create_new = false;
        std::string target_id;
        bool delete_op = false;
        bool hard_delete = false;
        std::string folder_id;
    };

    struct MouseDragState {
        bool active = false;
        LayoutTree::SeparatorRef sep{};
    };

    struct MouseSelectState {
        bool active = false;
        bool dragged = false;
        Pane* pane = nullptr;
        opentui::ScrollCellPos anchor{};
    };

    struct PendingMouseSwitch {
        bool pending = false;
        bool create_new = false;
        bool toggle_folder = false;
        std::string folder_id;
    };

    struct PendingFleetSteer {
        bool pending = false;
        bool cancel = false;
    };

    struct PendingAfterCancel {
        enum class Kind { None, Switch, Delete } kind = Kind::None;
        bool create_new = false;
        std::string target_id;
        bool hard_delete = false;
        std::string folder_id;
        Pane* pane = nullptr;
        std::string wait_conversation_id;
        const char* abandon_status = "Switch cancelled";
    };

    // ── Lifetime (destruction order matters — reverse of declaration) ──────
    // StdinRawModeGuard must outlive OpenTUI Session so termios restore runs
    // after OpenTUI teardown on exception unwind.
    StdinRawModeGuard stdin_guard;
    opentui::Session  ot_session;
    UiContext         ui_ctx;

    std::string dir;
    core::SessionRuntime orch;
    Config cfg;
    LoopManager loops;

    // Serializes layout tree mutations against the pump thread's iteration.
    // Recursive because dispatch_chord can call back into the tree.
    std::recursive_mutex layout_mu;
    // Owned after boot; methods use layout_ptr (null before construct / after
    // teardown). Lifetime managed in run() via layout_holder.
    std::unique_ptr<LayoutTree> layout_holder;
    LayoutTree* layout_ptr = nullptr;

    InteractivePromptQueue interactive_prompts;
    std::atomic<opentui::PaneInputEditor*> active_readline{nullptr};
    std::atomic<bool> deferred_main_interrupt{false};
    std::atomic<bool> quit_requested{false};
    std::atomic<bool> refresh_focused_input{false};

    ConversationStore conversation_store;
    HistorySidebarState history_sidebar;
    MenuState overlay_menu;
    SidebarState sidebar;
    FleetTree         fleet;
    FleetSidebarState fleet_sidebar;

    std::mutex                pending_closes_mu;
    std::vector<PendingClose> pending_closes;
    std::mutex                          pending_conv_mu;
    std::vector<PendingConversationOp>  pending_conv_ops;

    MouseDragState mouse_drag;
    MouseSelectState mouse_select;
    PendingMouseSwitch mouse_switch;
    PendingFleetSteer mouse_fleet;
    PendingAfterCancel pending_after_cancel;
    std::atomic<bool> pending_cancel_wait{false};

    std::shared_ptr<std::atomic<int64_t>> tool_conversation_id;
    ApiServerOptions api_opts{};
    // Owns the optional TUI Docker sandbox (ARBITER_SANDBOX_IMAGE).  Must
    // outlive api_opts.sandbox / wire_orchestrator_tools callbacks.
    std::unique_ptr<SandboxManager> sandbox_manager;
    NotificationBus notifications;
    std::unique_ptr<Scheduler> scheduler;  // constructed during boot

    std::shared_ptr<opentui::SharedInputHistory> shared_history;
    std::function<void()> pump_notify;
    std::vector<PaletteItem> palette_items;
    PaneFrameHooks pane_hooks;

    std::mutex              pump_cv_mu;
    std::condition_variable pump_cv;
    bool                    pump_notified = false;
    std::atomic<bool>       pump_stop{false};
    std::thread             output_pump;

    // Remote TUI (--connect): null when local in-process mode.
    std::unique_ptr<RemoteApiClient> remote;
    std::string remote_tenant_name;
    // In-memory conversation list mirrored from the remote API (not local
    // ~/.arbiter / tenants.db TUI rows).
    mutable std::mutex remote_conv_mu;
    std::vector<ConversationEntry> remote_conversations;
    std::string remote_active_id;

    // Constructed after load_tui_design / get_api_keys in cmd_interactive so
    // StdinRawModeGuard arms only once the theme path has run.
    ReplSession(std::string config_dir,
                std::map<std::string, std::string> api_keys,
                bool exec_allowed_flag);
    // Remote connect mode — no local provider keys required.
    ReplSession(std::string config_dir,
                RemoteConnectConfig remote_cfg,
                bool exec_allowed_flag);
    ~ReplSession();

    ReplSession(const ReplSession&) = delete;
    ReplSession& operator=(const ReplSession&) = delete;

    [[nodiscard]] bool is_remote() const { return remote != nullptr; }
    void run();

    // Remote conversation helpers (no-ops / local store when !is_remote()).
    void remote_refresh_conversations();
    std::vector<ConversationEntry> conversation_list() const;
    std::string conversation_active_id() const;
    void conversation_set_active(const std::string& id);
    std::string conversation_create(const std::string& folder_id = {});
    bool conversation_delete_remote(const std::string& id, std::string* err);
    void refresh_history_sidebar_entries();
    void enter_history_sidebar_focus();
    ApiResponse run_remote_turn(Pane& pane, const std::string& line,
                                std::vector<PromptAttachment> attachments = {});

    // Cancel in-flight turn on a pane (local CancelToken or remote SSE gate).
    void cancel_pane_turn(Pane& pane);

    // ── Shared helpers (interactive.cpp) ───────────────────────────────────
    void wake_main_input();
    void fail_pending_prompts();
    Rect layout_bounds();
    static int64_t parse_conversation_db_id(const std::string& id);
    void bind_tools_conversation(const std::string& conv_id);
    void persist_layout();
    bool sync_layout_to_terminal();
    void reveal_sidebar();
    void refresh_chrome();
    int  outer_bottom_input_rows();
    void present_unlocked();
    void present_holding_lock();
    void setup_pane_hooks();
    void boot_layout_and_transcripts(bool restored);
    void start_output_pump();
    void shutdown();

    // ── session_callbacks.cpp ──────────────────────────────────────────────
    std::unique_ptr<Pane> make_pane();
    void install_orch_callbacks();
    core::SessionTurnOptions build_pane_turn_options(
        Pane& pane,
        class StreamRenderer* renderer = nullptr,
        std::vector<ContentPart> user_parts = {});
    std::string spawn_pane(const std::string& req_agent, const std::string& message);

    // ── slash_commands.cpp ─────────────────────────────────────────────────
    void handle_line(Pane& pane, const std::string& line,
                     std::vector<PromptAttachment> attachments = {});


    // ── pane_runtime.cpp ───────────────────────────────────────────────────
    void start_pane_thread(Pane& p_ref);

    // ── interactive_prompts.cpp ────────────────────────────────────────────
    // Applies under the pane conversation's bound workspace root (not process cwd).
    // Remote (--connect) uses process cwd — never the local ConversationStore.
    std::string apply_diff_proposal(Pane& pane, int id);
    std::string diff_apply_summary_for(const Pane& pane) const;
    static std::vector<std::string> patch_preview_lines(const std::string& patch);
    void handle_diff_decision(Pane& pane, int patch_id, InteractiveDecision d);
    bool service_interactive();
    // Shared ↑↓/Enter option picker (agent permission / diff / yes-no).
    // Safe to call on the main thread (does not re-enter the FIFO queue).
    InteractiveDecision run_prompt_picker(
        Pane& pane,
        const InteractivePromptOption* opts,
        int opt_count,
        int initial_selected,
        bool permission_chrome,
        const std::function<std::vector<StyledLine>(int selected)>& build_card,
        const std::string& status_label = {},
        int pending_after = 0);

    // ── chords.cpp ─────────────────────────────────────────────────────────
    void clear_spawn_parent_refs(Pane* parent);
    bool service_pending_closes();
    void dispatch_chord(char cmd);

    // ── conversations_ui.cpp ───────────────────────────────────────────────
    bool focused_turn_in_flight();
    bool conversation_turn_in_flight(const std::string& id);
    void apply_conversation_to_pane(Pane& pane, const std::string& id, bool replay);
    void finish_switch_conversation(bool create_new, std::string explicit_id,
                                    std::string folder_id = {});
    void finish_delete_conversation(const std::string& id, bool hard, bool any_showing);
    void begin_pending_after_cancel(PendingAfterCancel pending);
    bool service_pending_after_cancel();
    void switch_conversation(bool create_new, std::string explicit_id = {},
                             std::string folder_id = {});
    void delete_conversation(const std::string& id, bool hard);
    bool service_pending_conv_ops();

    // ── mouse_input.cpp ────────────────────────────────────────────────────
    void clear_mouse_select();
    void clear_mouse_select_and_highlight();
    void clear_mouse_drag();
    void clear_all_selections();
    void scroll_pane(Pane& pane, int direction, int step);
    Rect right_sidebar_rect();
    Rect fleet_sidebar_rect();
    int  history_visible_rows(const Rect& hb);
    int  fleet_visible_rows(const Rect& fb, const FleetSnapshot& snap);
    bool fleet_has_content() const;
    void enter_fleet_focus();
    Pane* pane_for_fleet_row(const FleetPaintRow& row);
    bool steer_fleet_selection();
    bool cancel_fleet_selection();
    bool route_mouse(const opentui::MouseEvent& ev);
    bool service_mouse_switch();
    bool service_fleet_steer();

    // ── input_loop.cpp ─────────────────────────────────────────────────────
    void run_input_loop();
};

}  // namespace arbiter
