#pragma once
// arbiter/include/loop_manager.h
//
// LoopManager owns autonomous agent "loops": an agent is invoked repeatedly in
// a dedicated thread via v2 core::SessionRuntime. Stop conditions:
//   • consecutive idle turns (no tool calls), max iterations, error, or
//     user kill/inject.

#include "core/session_runtime.h"
#include "repl/queues.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace arbiter {

enum class LoopState { Running, Suspended, Stopped };
const char* loop_state_str(LoopState s);

struct LoopEntry {
    std::string loop_id;
    std::string agent_id;
    std::string conversation_id;
    std::chrono::steady_clock::time_point started;

    std::mutex              mu;
    std::condition_variable cv;
    LoopState   state   = LoopState::Running;
    int         iter    = 0;
    std::string last_output;
    std::queue<std::string> injected;
    std::atomic<bool> stop_req{false};
    std::atomic<bool> suspend_req{false};

    std::shared_ptr<CancelToken> cancel_token;
    core::SessionRuntime* runtime = nullptr;

    std::vector<std::string> output_log;
    std::string stop_reason;
    OutputQueue* oq = nullptr;

    std::thread thread;

    LoopEntry() = default;
    LoopEntry(const LoopEntry&) = delete;
    LoopEntry& operator=(const LoopEntry&) = delete;
    LoopEntry(LoopEntry&&) = delete;
    LoopEntry& operator=(LoopEntry&&) = delete;
};

class LoopManager {
public:
    ~LoopManager();

    std::string start(core::SessionRuntime& runtime,
                      const std::string& conversation_id,
                      const std::string& agent_id,
                      const std::string& initial_prompt,
                      core::SessionTurnOptions base_opts = {},
                      OutputQueue* oq = nullptr);

    bool kill   (const std::string& lid);
    void kill_for_output_queue(const OutputQueue* oq);
    bool suspend(const std::string& lid);
    bool resume (const std::string& lid);
    bool inject (const std::string& lid, const std::string& msg);

    std::string list() const;
    std::string log(const std::string& lid, int last_n = 0) const;
    size_t      log_count(const std::string& lid) const;
    std::string log_since(const std::string& lid, size_t offset) const;
    bool        is_stopped(const std::string& lid) const;

    void reap_stopped();
    std::vector<std::string> list_ids() const;
    bool has_active()  const;
    int  active_count() const;

    struct LoopBrief {
        std::string id;
        std::string agent_id;
        std::string state;
        int         iter = 0;
    };
    std::vector<LoopBrief> briefs() const;

private:
    static void run_loop(LoopEntry* e,
                         core::SessionRuntime& runtime,
                         std::string initial_prompt,
                         core::SessionTurnOptions base_opts);

    mutable std::mutex mu_;
    std::map<std::string, std::unique_ptr<LoopEntry>> loops_;
    int next_id_ = 0;
};

} // namespace arbiter
