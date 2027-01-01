#pragma once
// arbiter/include/core/session_runtime.h — Stateful v2 interactive session runtime.
//
// Replaces legacy Orchestrator for the TUI/REPL, ConversationStore, and
// LoopManager. Owns an ApiClient, a catalog of v2 AgentSpec profiles, and
// per-(conversation_id, agent_id) Message histories + CompactionState, executing
// every turn through CoreRuntime (native JSON tools, intent routing, and JIT
// synthesis).

#include "api_client.h"
#include "context_compaction.h"
#include "core/agent_spec.h"
#include "core/builtin_tools.h"
#include "core/runtime.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace arbiter::core {

struct SessionTurnOptions {
    BuiltinToolsConfig           tools_cfg;
    std::string                  workspace_root;
    std::vector<ContentPart>     user_parts;
    bool                         stream = true;
    bool                         enable_intent_routing = true;
    std::shared_ptr<CancelToken> cancel;
    ConfirmFn                    confirm;
    StreamCallback               on_text_delta;
    EventCallback                on_event;
    std::function<void()>        on_checkpoint; // invoked after mid-turn tool steps are committed
    std::function<void(ToolRegistry&)> register_extra_tools; // optional domain tools hook
};

class SessionRuntime {
public:
    explicit SessionRuntime(std::map<std::string, std::string> api_keys = {});

    ApiClient& client() { return client_; }
    const ApiClient& client() const { return client_; }
    std::shared_ptr<ApiClient> make_side_client() const;

    void cancel();
    void cancel_token(const std::shared_ptr<CancelToken>& token);
    void clear_sticky_cancel();

    void set_exec_disabled(bool disabled);
    [[nodiscard]] bool exec_disabled() const;

    void set_pane_spawner(
        std::function<std::string(const std::string&, const std::string&)> fn);

    // ── Agent catalog ──────────────────────────────────────────────────────
    void load_agents(const std::string& agents_dir);
    [[nodiscard]] std::vector<std::string> list_agents() const;      // non-index
    [[nodiscard]] std::vector<std::string> list_agents_all() const;  // index + non-index
    [[nodiscard]] bool has_agent(const std::string& id) const;
    [[nodiscard]] AgentSpec get_agent_spec(const std::string& id) const;
    [[nodiscard]] std::string get_agent_model(const std::string& id) const;
    void set_agent_model(const std::string& id, const std::string& model);
    void create_agent(const std::string& id, AgentSpec spec,
                      const std::string& agents_dir = {});
    void remove_agent(const std::string& id,
                      const std::string& agents_dir = {});
    [[nodiscard]] std::string global_status() const;

    // ── Per-conversation history & persistence ─────────────────────────────
    [[nodiscard]] bool has_conversation_loaded(const std::string& conv_id) const;
    [[nodiscard]] std::vector<Message> get_agent_history(
        const std::string& conv_id, const std::string& agent_id) const;
    void reset_history(const std::string& conv_id, const std::string& agent_id);
    void reset_all_histories(const std::string& conv_id);
    void erase_conversation_histories(const std::string& conv_id);
    bool compact_history(const std::string& conv_id,
                         const std::string& agent_id,
                         std::string* notice_out = nullptr);

    [[nodiscard]] std::string session_to_json(const std::string& conv_id) const;
    bool load_session_json(const std::string& conv_id, const std::string& raw);

    // ── Turn execution via CoreRuntime ─────────────────────────────────────
    TurnResult run_turn(const std::string& conv_id,
                        const std::string& agent_id,
                        const std::string& prompt,
                        const SessionTurnOptions& opts = {});

    // Reference text for `/help <topic>` in the interactive TUI.
    static std::string help_topic(const std::string& topic);

private:
    struct AgentHistory {
        std::vector<Message> messages;
        CompactionState      compaction;
        int                  last_input_tokens = 0;
    };

    static AgentSpec make_default_index_spec();
    AgentSpec resolve_spec_locked(const std::string& id) const;

    std::map<std::string, std::string> api_keys_;
    ApiClient                          client_;

    mutable std::mutex mu_;
    std::map<std::string, AgentSpec> agents_;
    std::map<std::string, std::map<std::string, AgentHistory>> conversations_;
    std::unordered_set<std::string> loaded_conversations_;
    std::atomic<bool> exec_disabled_{true};
    std::function<std::string(const std::string&, const std::string&)> pane_spawner_;
};

} // namespace arbiter::core
