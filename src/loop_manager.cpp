// arbiter/src/loop_manager.cpp — see loop_manager.h

#include "loop_manager.h"
#include "loop_wait.h"
#include "markdown.h"
#include "styled_text.h"
#include "theme.h"

#include <algorithm>
#include <sstream>
#include <vector>

namespace arbiter {

namespace {

void push_loop_banner(OutputQueue* oq,
                      StyleId style,
                      const std::string& tag,
                      const std::string& detail,
                      const std::string& hint) {
    if (!oq) return;
    StyledLine line;
    styled_append(line, style, tag);
    if (!detail.empty()) styled_append(line, StyleId::System, " " + detail);
    std::vector<StyledLine> lines;
    lines.push_back(std::move(line));
    if (!hint.empty()) {
        StyledLine h;
        styled_append(h, StyleId::System, "  " + hint);
        lines.push_back(std::move(h));
    }
    oq->push_prose(lines);
    oq->end_message();
}

} // namespace

static constexpr size_t kMaxLogEntryBytes = 32 * 1024;
static constexpr size_t kMaxLogTotalBytes = 2 * 1024 * 1024;

static const char kLoopContinuation[] =
    "[loop continuation — synthetic user turn]\n"
    "Continue working on the original task. Prior turns are in your "
    "conversation history — do not repeat completed work unless needed "
    "for context.\n"
    "[end loop continuation]";

static std::string truncate_entry(const std::string& s) {
    if (s.size() <= kMaxLogEntryBytes) return s;
    std::string out = s.substr(0, kMaxLogEntryBytes);
    out += "\n... [loop-log entry truncated at 32 KB]\n";
    return out;
}

static void trim_log_bytes(std::vector<std::string>& log) {
    size_t total = 0;
    for (const auto& s : log) total += s.size();
    while (total > kMaxLogTotalBytes && !log.empty()) {
        total -= log.front().size();
        log.erase(log.begin());
    }
}

const char* loop_state_str(LoopState s) {
    switch (s) {
        case LoopState::Running:   return "running";
        case LoopState::Suspended: return "suspended";
        case LoopState::Stopped:   return "stopped";
    }
    return "?";
}

LoopManager::~LoopManager() {
    std::map<std::string, std::unique_ptr<LoopEntry>> loops;
    {
        std::lock_guard<std::mutex> lk(mu_);
        loops.swap(loops_);
    }
    for (auto& [id, e] : loops) {
        { std::lock_guard<std::mutex> ek(e->mu); e->stop_req = true; }
        if (e->cancel_token) {
            e->cancel_token->request_cancel();
            if (e->runtime) e->runtime->cancel_token(e->cancel_token);
        }
        e->cv.notify_all();
    }
    for (auto& [id, e] : loops) {
        if (e->thread.joinable()) e->thread.join();
    }
}

std::string LoopManager::start(core::SessionRuntime& runtime,
                               const std::string& conversation_id,
                               const std::string& agent_id,
                               const std::string& initial_prompt,
                               core::SessionTurnOptions base_opts,
                               OutputQueue* oq) {
    std::lock_guard<std::mutex> lk(mu_);
    std::string lid = "loop-" + std::to_string(next_id_++);
    auto e = std::make_unique<LoopEntry>();
    e->loop_id         = lid;
    e->agent_id        = agent_id;
    e->conversation_id = conversation_id;
    e->started         = std::chrono::steady_clock::now();
    e->state           = LoopState::Running;
    e->oq              = oq;
    e->runtime         = &runtime;
    e->cancel_token    = std::make_shared<CancelToken>();
    e->thread          = std::thread(run_loop, e.get(), std::ref(runtime),
                                     initial_prompt, std::move(base_opts));
    loops_[lid]        = std::move(e);
    return lid;
}

bool LoopManager::kill(const std::string& lid) {
    std::unique_ptr<LoopEntry> e;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = loops_.find(lid);
        if (it == loops_.end()) return false;
        e = std::move(it->second);
        loops_.erase(it);
    }
    { std::lock_guard<std::mutex> ek(e->mu); e->stop_req = true; }
    if (e->cancel_token) {
        e->cancel_token->request_cancel();
        if (e->runtime) e->runtime->cancel_token(e->cancel_token);
    }
    e->cv.notify_all();
    if (e->thread.joinable()) e->thread.join();
    return true;
}

void LoopManager::kill_for_output_queue(const OutputQueue* oq) {
    if (!oq) return;
    std::vector<std::unique_ptr<LoopEntry>> victims;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = loops_.begin(); it != loops_.end(); ) {
            if (it->second && it->second->oq == oq) {
                victims.push_back(std::move(it->second));
                it = loops_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& e : victims) {
        { std::lock_guard<std::mutex> ek(e->mu); e->stop_req = true; }
        if (e->cancel_token) {
            e->cancel_token->request_cancel();
            if (e->runtime) e->runtime->cancel_token(e->cancel_token);
        }
        e->cv.notify_all();
        if (e->thread.joinable()) e->thread.join();
    }
}

bool LoopManager::suspend(const std::string& lid) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return false;
    std::lock_guard<std::mutex> ek(it->second->mu);
    if (it->second->state != LoopState::Running) return false;
    it->second->suspend_req = true;
    it->second->state = LoopState::Suspended;
    it->second->cv.notify_all();
    return true;
}

bool LoopManager::resume(const std::string& lid) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return false;
    {
        std::lock_guard<std::mutex> ek(it->second->mu);
        if (it->second->state != LoopState::Suspended) return false;
        it->second->suspend_req = false;
        it->second->state = LoopState::Running;
    }
    it->second->cv.notify_all();
    return true;
}

bool LoopManager::inject(const std::string& lid, const std::string& msg) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return false;
    {
        std::lock_guard<std::mutex> ek(it->second->mu);
        if (it->second->injected.size() >= 16) return false;
        it->second->injected.push(msg);
    }
    it->second->cv.notify_all();
    return true;
}

std::string LoopManager::list() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (loops_.empty()) return "  (no active loops)\n";
    std::ostringstream ss;
    auto now = std::chrono::steady_clock::now();
    for (auto& [lid, e] : loops_) {
        long secs = std::chrono::duration_cast<std::chrono::seconds>(
            now - e->started).count();
        std::lock_guard<std::mutex> ek(e->mu);
        ss << "  " << lid
           << "  agent:" << e->agent_id
           << "  state:" << loop_state_str(e->state)
           << "  iter:" << e->iter
           << "  elapsed:" << secs << "s\n";
        if (e->state == LoopState::Stopped && !e->stop_reason.empty()) {
            ss << "    stop: " << e->stop_reason << "\n";
        } else if (!e->last_output.empty()) {
            std::string preview = e->last_output.substr(
                0, std::min<size_t>(120, e->last_output.size()));
            for (char& c : preview) if (c == '\n') c = ' ';
            ss << "    last: " << preview;
            if (e->last_output.size() > 120) ss << "...";
            ss << "\n";
        }
    }
    return ss.str();
}

std::string LoopManager::log(const std::string& lid, int last_n) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return "ERR: no loop '" + lid + "'\n";
    std::lock_guard<std::mutex> ek(it->second->mu);
    const auto& entries = it->second->output_log;
    if (entries.empty()) return "  (no output yet)\n";

    std::ostringstream ss;
    int start = 0;
    if (last_n > 0 && static_cast<int>(entries.size()) > last_n)
        start = static_cast<int>(entries.size()) - last_n;
    for (int i = start; i < static_cast<int>(entries.size()); ++i)
        ss << entries[i];
    return ss.str();
}

size_t LoopManager::log_count(const std::string& lid) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return 0;
    std::lock_guard<std::mutex> ek(it->second->mu);
    return it->second->output_log.size();
}

std::string LoopManager::log_since(const std::string& lid, size_t offset) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return "";
    std::lock_guard<std::mutex> ek(it->second->mu);
    const auto& entries = it->second->output_log;
    std::ostringstream ss;
    for (size_t i = offset; i < entries.size(); ++i)
        ss << entries[i];
    return ss.str();
}

bool LoopManager::is_stopped(const std::string& lid) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = loops_.find(lid);
    if (it == loops_.end()) return true;
    std::lock_guard<std::mutex> ek(it->second->mu);
    return it->second->state == LoopState::Stopped;
}

void LoopManager::reap_stopped() {
    std::vector<std::unique_ptr<LoopEntry>> stopped;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = loops_.begin(); it != loops_.end(); ) {
            bool is_stopped;
            {
                std::lock_guard<std::mutex> ek(it->second->mu);
                is_stopped = it->second->state == LoopState::Stopped;
            }
            if (is_stopped) {
                stopped.push_back(std::move(it->second));
                it = loops_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& e : stopped) {
        if (e->thread.joinable()) e->thread.join();
    }
}

std::vector<std::string> LoopManager::list_ids() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> ids;
    for (auto& [lid, _] : loops_) ids.push_back(lid);
    return ids;
}

bool LoopManager::has_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& [_, e] : loops_) {
        std::lock_guard<std::mutex> ek(e->mu);
        if (e->state != LoopState::Stopped) return true;
    }
    return false;
}

int LoopManager::active_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    int n = 0;
    for (auto& [_, e] : loops_) {
        std::lock_guard<std::mutex> ek(e->mu);
        if (e->state != LoopState::Stopped) ++n;
    }
    return n;
}

std::vector<LoopManager::LoopBrief> LoopManager::briefs() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<LoopBrief> out;
    out.reserve(loops_.size());
    for (auto& [lid, e] : loops_) {
        std::lock_guard<std::mutex> ek(e->mu);
        if (e->state == LoopState::Stopped) continue;
        LoopBrief b;
        b.id       = lid;
        b.agent_id = e->agent_id;
        b.state    = loop_state_str(e->state);
        b.iter     = e->iter;
        out.push_back(std::move(b));
    }
    return out;
}

void LoopManager::run_loop(LoopEntry* e,
                           core::SessionRuntime& runtime,
                           std::string initial_prompt,
                           core::SessionTurnOptions base_opts) {
    std::string prompt = std::move(initial_prompt);
    bool first = true;
    int  consecutive_idle = 0;
    int  total_iters      = 0;
    static constexpr int kMaxIdle  = 2;
    static constexpr int kMaxIters = 20;

    while (true) {
        if (total_iters >= kMaxIters) {
            std::string reason =
                "max iterations reached (" + std::to_string(kMaxIters) + ")";
            { std::lock_guard<std::mutex> ek(e->mu); e->stop_reason = reason; }
            push_loop_banner(e->oq,
                             StyleId::Warning,
                             "[" + e->loop_id + "/" + e->agent_id + " MAX ITERS]",
                             reason,
                             "Use /log " + e->loop_id + " to review.");
            break;
        }

        {
            std::unique_lock<std::mutex> lk(e->mu);
            e->cv.wait(lk, [e]{ return !e->suspend_req || e->stop_req; });
            if (e->stop_req) break;
            if (!e->injected.empty()) {
                prompt = e->injected.front();
                e->injected.pop();
                first = true;
                consecutive_idle = 0;
            }
        }

        {
            std::ostringstream pre;
            pre << "[" << e->loop_id << "/" << e->agent_id
                << " thinking...]\n";
            std::lock_guard<std::mutex> ek(e->mu);
            e->output_log.push_back(truncate_entry(pre.str()));
            trim_log_bytes(e->output_log);
        }

        core::SessionTurnOptions topts = base_opts;
        topts.stream = false;
        topts.cancel = e->cancel_token;
        RequestCancelScope cancel_scope(runtime.client(), e->cancel_token);
        auto res = runtime.run_turn(e->conversation_id, e->agent_id, prompt, topts);

        int iter_now;
        { std::lock_guard<std::mutex> ek(e->mu); iter_now = ++e->iter; }
        total_iters++;

        if (res.ok) {
            if (res.tool_calls_executed > 0) consecutive_idle = 0;
            else                             consecutive_idle++;
        }

        {
            std::ostringstream entry;
            entry << "[" << e->loop_id << "/" << e->agent_id
                  << " #" << iter_now << "]\n";
            if (res.ok) {
                entry << render_markdown(res.content) << "\n";
                entry << "  [in:" << res.input_tokens
                      << " out:" << res.output_tokens << "]\n";
            } else {
                entry << "ERR: " << res.error << "\n";
            }
            std::lock_guard<std::mutex> ek(e->mu);
            if (res.ok) e->last_output = res.content;
            std::string e_str = truncate_entry(entry.str());
            if (!e->output_log.empty()) {
                e->output_log.back() = std::move(e_str);
            } else {
                e->output_log.push_back(std::move(e_str));
            }
            trim_log_bytes(e->output_log);
        }

        if (!res.ok) {
            { std::lock_guard<std::mutex> ek(e->mu); e->stop_reason = res.error; }
            push_loop_banner(e->oq,
                             StyleId::Error,
                             "[" + e->loop_id + "/" + e->agent_id + " FAILED]",
                             res.error,
                             "Use /log " + e->loop_id +
                                 " to see output, /kill " + e->loop_id +
                                 " to dismiss.");
            break;
        }

        if (consecutive_idle >= kMaxIdle) {
            {
                std::lock_guard<std::mutex> ek(e->mu);
                e->stop_reason = "task complete (idle after " +
                                 std::to_string(consecutive_idle) + " turns)";
            }
            push_loop_banner(e->oq,
                             StyleId::Success,
                             "[" + e->loop_id + "/" + e->agent_id + " DONE]",
                             e->stop_reason,
                             "Use /log " + e->loop_id +
                                 " to review, /kill " + e->loop_id + " to dismiss.");
            break;
        }

        if (first) first = false;
        prompt = kLoopContinuation;

        if (loop_wait_interruptible(e->mu, e->cv, e->stop_req, e->suspend_req,
                                    e->injected, std::chrono::seconds(2))) {
            break;
        }
    }

    std::lock_guard<std::mutex> ek(e->mu);
    e->state = LoopState::Stopped;
}

} // namespace arbiter
