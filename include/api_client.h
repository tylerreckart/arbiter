#pragma once
// arbiter/include/api_client.h — Multi-provider LLM API client over raw TLS / TCP.
// Routes requests by model-string prefix: "ollama/<model>" → local Ollama
// (OpenAI-compatible /v1/chat/completions).  All hosted model ids route through
// OpenRouter's OpenAI-compatible chat endpoint, including canonical slugs like
// "openai/...", "anthropic/...", "google/...", and the explicit
// "openrouter/<slug>" prefix.

#include "json.h"
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <functional>
#include <atomic>

#include <openssl/ssl.h>
#include <openssl/err.h>

namespace arbiter {

class ApiClient;

// Per-request cancellation.  Esc / conversation-switch can cancel one pane's
// in-flight LLM call without shutting down sibling panes' sockets (#46 / #48).
// Bind via RequestCancelScope around complete()/stream() (or the higher-level
// Orchestrator turn that calls them).
class CancelToken {
public:
    void request_cancel();
    [[nodiscard]] bool is_cancelled() const noexcept {
        return cancelled_.load(std::memory_order_acquire);
    }

    // Poll target for sandbox exec and other subprocess drivers that need
    // a raw atomic<bool>* (same cadence as reconcile host verify).
    [[nodiscard]] std::atomic<bool>* cancel_flag() noexcept {
        return &cancelled_;
    }

private:
    friend class ApiClient;
    friend class RequestCancelScope;

    std::atomic<bool> cancelled_{false};
    std::mutex        mu_;
    ApiClient*        owner_ = nullptr;
    void*             conn_  = nullptr;  // ApiClient::Conn* while leased
};

// Installs `token` as the current thread's request-cancel target for the
// lifetime of the scope (nesting restores the previous token).
class RequestCancelScope {
public:
    RequestCancelScope(ApiClient& client, std::shared_ptr<CancelToken> token);
    ~RequestCancelScope();
    RequestCancelScope(const RequestCancelScope&) = delete;
    RequestCancelScope& operator=(const RequestCancelScope&) = delete;

private:
    ApiClient&                    client_;
    std::shared_ptr<CancelToken>  token_;
    std::shared_ptr<CancelToken>  prev_;
};

// Token installed by the current thread's RequestCancelScope, if any.
std::shared_ptr<CancelToken> current_request_cancel_token();

// Multipart content block.  Vision input requires interleaved text and
// image parts; this carries either, with image data either inlined as base64
// or referenced by URL.  The runtime never holds image bytes raw — they are
// always base64 by the time they reach this struct, both because the wire
// formats are base64 anyway and because keeping a single representation
// simplifies the body builders.
struct ContentPart {
    enum Kind { TEXT, IMAGE };
    Kind kind = TEXT;

    // TEXT
    std::string text;

    // IMAGE — exactly one of {image_data, image_url} is populated.
    // image_data is the raw base64 (no `data:` prefix); media_type is the
    // MIME type ("image/png", "image/jpeg", "image/webp", "image/gif").
    // image_url is a hosted URL the provider will fetch — passed through
    // unchanged on the OpenAI and Anthropic paths, expressed as fileData
    // on Gemini.
    std::string image_data;
    std::string media_type;
    std::string image_url;
};

// Compact finished-tool chrome for TUI transcript replay.  Not sent to
// model providers — UI/session persistence only.
struct ToolTraceEntry {
    std::string id;
    std::string label;
    std::string kind;
    std::string detail;
    bool        ok = true;
    std::string result_preview;
};

// Native provider JSON tool schema definition sent on ApiRequest::tools.
struct ToolDefinition {
    std::string name;             // tool identifier, e.g. "read_file"
    std::string description;      // concise description for the model
    std::string parameters_json;  // JSON Schema object string; empty -> {}
};

// Native provider JSON tool call emitted by an assistant turn and echoed back
// on assistant Message::tool_calls when returning tool results.
struct ToolCall {
    std::string id;         // provider call id (e.g. "call_...", "toolu_...")
    std::string name;       // tool name
    std::string arguments;  // raw JSON arguments string
};

struct Message {
    std::string role;                // "user" | "assistant" | "tool"

    // Two representations.  When `parts` is non-empty, it is authoritative
    // and `content` is ignored — body builders walk parts to emit each
    // provider's multipart content shape.  When `parts` is empty, `content`
    // is treated as a single text part (the legacy text-only path).  This
    // keeps every existing call site (which only writes `content`) working
    // unchanged while allowing new code to attach images.
    std::string content;
    std::vector<ContentPart> parts;

    // Native tool calling:
    // - On role == "assistant": tool calls requested by the model.
    // - On role == "tool": tool_call_id links back to the assistant ToolCall,
    //   tool_name names the tool (required by Gemini functionResponse), and
    //   tool_is_error marks failed invocations (Anthropic tool_result).
    std::vector<ToolCall> tool_calls;
    std::string tool_call_id;
    std::string tool_name;
    bool        tool_is_error = false;

    // Finished tool rows that followed this assistant turn in the TUI.
    // Populated by the REPL after /cmd dispatch; ignored by API body builders.
    std::vector<ToolTraceEntry> tool_trace;

    // Provider reasoning/thinking accumulated for this assistant turn
    // (Anthropic thinking_delta, OpenAI reasoning_content, Gemini thought
    // parts).  Persisted for conversation-switch replay; never sent upstream.
    std::string thinking;
};

// One alternative from choices[0].logprobs.content[].top_logprobs.
struct TopLogprob {
    std::string token;
    double logprob = 0;
};

// One generated token and the alternatives the provider returned for it.
// has_logprob is false when the body omitted the sampled token's logprob
// (a zero logprob would otherwise look like probability 1).
struct TokenLogprobs {
    std::string token;
    double logprob = 0;
    bool has_logprob = false;
    std::vector<TopLogprob> top_logprobs;
};

struct ApiRequest {
    std::string model;
    std::string system_prompt;
    std::vector<Message> messages;
    int max_tokens = 1024;
    double temperature = 0.3;
    bool include_temperature = true;
    // Opt-in. Left false on generative calls so OpenAI-compatible servers
    // that reject unknown fields (older Ollama) never see them. top_logprobs
    // is clamped to 1..20 on the wire; 0 omits the field.
    bool logprobs = false;
    int top_logprobs = 0;
    // OpenRouter only. Empty leaves the provider default. "none" turns
    // reasoning off (GPT-6 Luna rejects logprobs while reasoning is on).
    // reasoning_exclude asks OpenRouter to drop reasoning text from the
    // response. Neither field is sent to Ollama.
    std::string reasoning_effort;
    bool reasoning_exclude = false;
    // Native provider JSON tool definitions. Omitted from wire JSON when empty.
    std::vector<ToolDefinition> tools;
    // Optional tool selection policy: "" (omit), "auto", "none", or "required".
    std::string tool_choice;
};

struct ApiResponse {
    bool ok = false;
    std::string content;             // extracted text
    std::vector<ToolCall> tool_calls; // native provider tool calls
    [[nodiscard]] bool has_tool_calls() const { return !tool_calls.empty(); }
    int input_tokens = 0;
    int output_tokens = 0;
    int cache_read_tokens = 0;       // prompt cache hits (Anthropic only)
    int cache_creation_tokens = 0;   // tokens written into cache (Anthropic only)
    std::string error;
    std::string error_type;          // "advisor_halt" when gate halted
    std::string halt_reason;         // populated only when error_type=="advisor_halt"
    std::string raw_body;            // full response for debug
    std::string stop_reason;
    bool had_tool_calls = false;
    // Accumulated provider reasoning/thinking text (when emitted).  Empty
    // for models that don't stream a separate reasoning channel.
    std::string reasoning;
    // Set when gate-mode advisor returned CONTINUE on the terminating turn.
    // Outer loops (LoopManager) use this to distinguish "task done" from
    // "send() returned ok but hit the tool budget before the gate could fire".
    bool gate_approved = false;
    // Set when the tool budget was exhausted with tool calls still pending
    // and the runtime took one more model call with tool execution disabled.
    // A successful final answer stays ok=true so callers keep the work;
    // plans also continue when this flag is set on a non-cancel failure.
    bool budget_exhausted = false;
    // choices[0].logprobs.content, in order. Empty when the provider did
    // not return logprobs (or returned null).
    std::vector<TokenLogprobs> logprobs;
    // Top-level "model" from the response: the model that actually answered,
    // which can differ from ApiRequest::model when OpenRouter reroutes.
    std::string served_model;
    // usage.cost (or usage.total_cost) in USD, when OpenRouter returns it.
    bool has_cost = false;
    double cost_usd = 0;
};

using StreamCallback = std::function<void(const std::string& chunk)>;
// Optional side-channel for provider reasoning/thinking deltas (Anthropic
// thinking_delta, OpenAI reasoning_content, Gemini thought parts).  Not mixed
// into StreamCallback text so the TUI can render a collapsible ThinkingSegment
// separately.
using ReasoningCallback = std::function<void(const std::string& delta)>;

// Provider descriptor.  Selected per-request by model-string prefix; each
// provider owns its host/port/path, whether TLS is required, which request
// and response formats to use, and whether an API key is needed.
struct Provider {
    enum Format { FORMAT_ANTHROPIC, FORMAT_OPENAI_CHAT, FORMAT_GEMINI };

    std::string name;            // "openrouter", "ollama", …
    std::string prefix;          // match against req.model ("" = fallback)
    std::string host;
    int         port = 443;
    std::string path;
    bool        tls = true;
    bool        uses_api_key = true;
    Format      format = FORMAT_ANTHROPIC;
};

// Resolve a provider from a model string.  Matches the longest prefix first
// so more-specific entries (e.g. "claude-opus") can override a catch-all.
// Returns a reference into the static registry — never null.
const Provider& provider_for(const std::string& model);

// True when the model likely needs the "weak-executor" prompt profile — a
// leaner, tool-vocabulary-first system prompt with few-shot examples of
// tool emission.  Today that's local Ollama models; small local models
// (qwen-7b, llama3-8b, etc.) don't reliably invoke tools from abstract
// instructions the way frontier cloud models do.  Cloud providers
// (OpenRouter-hosted models) are treated as tool-fluent.
bool is_weak_executor(const std::string& model);

// Strip any provider prefix from a model string (e.g. "ollama/llama3:8b"
// → "llama3:8b").  What the actual API expects as the model name.
std::string strip_model_prefix(const std::string& model);

class Metrics;
class ProviderCircuitBreaker;

class ApiClient {
public:
    // Keys keyed by provider name ("openrouter").  Missing
    // entries are fine — a request routed to a provider without a key
    // fails with a clear per-request error rather than refusing to
    // construct.  Values are zeroed on destruction.
    explicit ApiClient(std::map<std::string, std::string> api_keys);
    ~ApiClient();

    ApiClient(const ApiClient&) = delete;
    ApiClient& operator=(const ApiClient&) = delete;

    ApiResponse complete(const ApiRequest& req);
    ApiResponse stream(const ApiRequest& req, StreamCallback cb);

    // True when complete()/stream() will refuse the wire path: either
    // ARBITER_OFFLINE is set, or this client's key for `prov` is the PTY
    // harness sentinel (`dummy-key-no-network`).  Public for unit tests.
    bool should_skip_network(const Provider& prov) const;

    // Optional reasoning/thinking stream sink.  Fired from the same thread
    // as StreamCallback when a provider emits a separate reasoning channel.
    void set_reasoning_callback(ReasoningCallback cb) { reasoning_cb_ = std::move(cb); }
    // Non-owning view of the current sink — used to copy the callback onto
    // /parallel child ApiClients so they share the parent's reasoning path.
    const ReasoningCallback& reasoning_callback() const { return reasoning_cb_; }

    int total_input_tokens()  const { return total_in_.load(); }
    int total_output_tokens() const { return total_out_.load(); }
    void reset_stats() { total_in_ = 0; total_out_ = 0; }

    // Attach the process-wide circuit breaker.  When set, complete()
    // and stream() check `allow(provider)` before each upstream call
    // and record success/failure on the result.  Non-owning pointer;
    // null is fine and disables the breaker layer (legacy behaviour).
    void set_circuit_breaker(ProviderCircuitBreaker* cb) { breaker_ = cb; }
    ProviderCircuitBreaker* circuit_breaker() const { return breaker_; }

    // Attach the process-wide metrics registry.  When set, every
    // upstream call increments arbiter_provider_calls_total and the
    // appropriate retry / 5xx / 429 counters.  Non-owning; null is
    // fine.
    void set_metrics(Metrics* m) { metrics_ = m; }
    Metrics* metrics() const { return metrics_; }

    // Interrupt any in-progress streaming call.  Shuts down every open socket
    // so an in-flight SSL_read / read returns immediately.  Thread-safe.
    // Prefer cancel(CancelToken&) when only one pane's turn should stop.
    // Also sets a sticky hard-cancel bit that survives stream()/complete()
    // clearing the ephemeral cancelled_ flag at call entry — clear it with
    // clear_hard_cancel() when starting the next intentional turn.
    void cancel();

    // Cancel a single in-flight request identified by token.  Sibling panes
    // streaming on other leases keep their sockets.  Thread-safe.
    void cancel(CancelToken& token);

    // Drop the sticky bit set by cancel() so the next stream()/complete()
    // may proceed.  Does not touch per-token CancelToken state.
    void clear_hard_cancel() {
        hard_cancelled_.store(false, std::memory_order_release);
    }
    [[nodiscard]] bool hard_cancelled() const {
        return hard_cancelled_.load(std::memory_order_acquire);
    }

    // Optional preflight checked at every stream()/complete() entry (and
    // retry attempt).  Return false to abort as cancelled — used by the
    // API server to re-read tenant disabled/rotated state mid-turn so a
    // CLI DB-only revoke stops further provider I/O.
    using PreflightFn = std::function<bool()>;
    void set_preflight(PreflightFn fn) {
        std::lock_guard<std::mutex> lk(preflight_mu_);
        preflight_ = std::move(fn);
    }
    void clear_preflight() {
        std::lock_guard<std::mutex> lk(preflight_mu_);
        preflight_ = nullptr;
    }

    // Copy the parent's preflight into a /parallel child client so CLI
    // DB-only revoke stops sub-agent provider calls too.
    void copy_preflight_from(ApiClient& other) {
        PreflightFn fn;
        {
            std::lock_guard<std::mutex> lk(other.preflight_mu_);
            fn = other.preflight_;
        }
        std::lock_guard<std::mutex> lk(preflight_mu_);
        preflight_ = std::move(fn);
    }

    // Test seam. Production leaves this empty: complete()/stream() do one
    // null check and then the existing wire path, so a normal turn pays
    // nothing else. When set, the function replaces the provider call
    // (no socket, no retry). Not safe to swap while a call is in flight.
    using ScriptedTransport = std::function<ApiResponse(
        const ApiRequest& req, bool streaming, const StreamCallback* on_delta)>;
    void set_scripted_transport(ScriptedTransport fn) { scripted_ = std::move(fn); }
    void clear_scripted_transport() { scripted_ = nullptr; }
    [[nodiscard]] bool has_scripted_transport() const {
        return static_cast<bool>(scripted_);
    }
    void copy_scripted_transport_from(const ApiClient& other) {
        scripted_ = other.scripted_;
    }

    // Pure helpers — request body builders.  Public so unit tests can verify
    // each provider's wire shape directly without spinning up a mock server.
    // The OpenAI-compatible builder branches on provider name (OpenRouter vs
    // Ollama) because they share a wire format but differ on a few fields.
    static std::string build_body_anthropic(const ApiRequest& req, bool streaming);
    static std::string build_body_openai   (const Provider& prov,
                                            const ApiRequest& req, bool streaming);
    static std::string build_body_gemini   (const ApiRequest& req);

    // Public so tests can lock logprob / served-model / cost / native tool
    // parsing without a socket. The wire path is still the only production caller.
    static ApiResponse parse_body_openai   (const std::string& body);
    static ApiResponse parse_body_anthropic(const std::string& body);
    static ApiResponse parse_body_gemini   (const std::string& body);
    static ApiResponse parse_sse_stream    (Provider::Format fmt,
                                            const std::string& sse_payload,
                                            StreamCallback cb = nullptr,
                                            ReasoningCallback reasoning_cb = nullptr);

    // Connection slot — one per active provider.  Public so free-function
    // wire helpers (conn_send / conn_recv in api_client.cpp) can operate on
    // it without a friend declaration; treat as an implementation detail.
    struct Conn {
        SSL* ssl = nullptr;
        int  sock = -1;
        bool connected = false;
        bool tls = true;
        std::string last_error;
    };

private:
    friend class RequestCancelScope;
    friend class CancelToken;

    void register_token(CancelToken* token);
    void unregister_token(CancelToken* token);
    void bind_token_conn(CancelToken* token, Conn* conn);
    void unbind_token_conn(CancelToken* token, Conn* conn);
    [[nodiscard]] bool is_request_cancelled() const;
    void shutdown_conn(Conn* conn);
    // Each provider's API key is stored XOR-masked at rest so a passive
    // memory scan / core dump / swap read doesn't surface the raw token.
    // The mask is a same-length random buffer generated at construction;
    // callers obtain a short-lived plaintext copy via unmask_api_key(name)
    // and are expected to cleanse that copy as soon as the wire request
    // has been flushed.  A missing provider entry means "no key for that
    // provider" — the wire path rejects requests to it with a clear error
    // rather than failing construction.
    struct MaskedKey {
        std::vector<unsigned char> masked;
        std::vector<unsigned char> mask;
    };
    std::map<std::string, MaskedKey> api_keys_;
    // Returns the unmasked key.  The caller must zero the returned string
    // before it goes out of scope; call sites wrap it in SensitiveString
    // (defined in api_client.cpp) for automatic zeroing on scope exit.
    std::string unmask_api_key(const std::string& provider) const;
    SSL_CTX* ssl_ctx_ = nullptr;

    // Per-provider connection pool.  The original design guarded a single
    // keep-alive Conn per provider with one global mutex (conn_mutex_) held
    // for the *entire* request — including the full streaming read — so only
    // one upstream call could be in flight across the whole process at a
    // time.  Every pane and sub-agent shares one ApiClient (Orchestrator has
    // exactly one), so they all serialized behind that lock even when talking
    // to different providers (issue #48).  Now each provider owns a small
    // pool: concurrent callers lease distinct Conns and do their socket I/O
    // with no shared lock held, so different panes — and different providers
    // — stream in parallel.  pool_mutex_ guards only the provider→pool map
    // lookup; ProviderPool::mu guards that pool's lease bookkeeping.  Neither
    // is ever held during network I/O.
    struct ProviderPool {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<std::unique_ptr<Conn>> conns;  // every Conn (leased or idle)
        std::vector<Conn*> idle;                    // subset available to lease
    };

    // Cap on concurrent connections per provider.  Bounds socket/fd growth
    // under heavy fan-out; callers past the cap briefly wait on the pool's
    // condition variable for a lease to free up rather than opening unbounded
    // sockets.  Comfortably exceeds kMaxPanes (8) plus the advisor / title /
    // a2a side calls that share this client.
    static constexpr int kMaxConnsPerProvider = 16;

    std::mutex pool_mutex_;                                       // guards pools_
    std::map<std::string, std::unique_ptr<ProviderPool>> pools_;

    // Find-or-create the pool for a provider (brief pool_mutex_ hold).
    ProviderPool& pool_for(const std::string& provider);

    // RAII connection lease.  Checks a Conn out of its provider pool on
    // construction (blocking on the pool CV if every slot is leased and the
    // cap is reached) and returns it to the idle set on destruction.  All
    // socket I/O runs on the leased Conn with no pool lock held, so leases on
    // different Conns proceed fully concurrently.  Nested so it can reach the
    // private Conn / ProviderPool types.
    //
    // Cancel (process-wide or the thread's RequestCancelScope token) aborts
    // the CV wait without taking a slot — valid() is false and conn() must
    // not be called.  Esc on a saturated pool used to hang until another
    // lease returned.  An invalid lease is not itself a hard-cancel:
    // complete()/stream() latch hard_cancelled_ only for cancel() and a
    // failing preflight, so a per-request token does not poison siblings.
    class ConnLease {
    public:
        ConnLease(ApiClient& owner, const std::string& provider);
        ~ConnLease();
        ConnLease(const ConnLease&) = delete;
        ConnLease& operator=(const ConnLease&) = delete;
        [[nodiscard]] bool valid() const { return conn_ != nullptr; }
        Conn& conn() { return *conn_; }
    private:
        ApiClient& owner_;
        ProviderPool& pool_;
        Conn* conn_;
    };

    // Wake every provider-pool waiter.  cancel() and CancelToken::request_cancel
    // call this so a thread blocked in ConnLease at the cap observes the
    // cancel bit instead of waiting for a lease to free.
    void wake_all_pool_waiters();

    std::atomic<int>  total_in_{0};
    std::atomic<int>  total_out_{0};
    std::atomic<bool> cancelled_{false};
    // Sticky kill-switch: set by cancel() and by a failing preflight.
    // Honored by every stream()/complete() attempt.  NOT cleared when those
    // methods reset cancelled_ at entry, and NOT set when only the thread's
    // CancelToken is cancelled — panes and /loop share one ApiClient (#327).
    std::atomic<bool> hard_cancelled_{false};
    std::mutex   preflight_mu_;
    PreflightFn  preflight_;
    [[nodiscard]] bool run_preflight();
    // True when this attempt must stop for a client-wide reason.  Latches
    // hard_cancelled_ if cancel() already set it or preflight fails.  A
    // per-request CancelToken is not client-wide; callers check
    // is_request_cancelled() separately and must not store the bit.
    [[nodiscard]] bool latch_sticky_cancel();

    // Tokens currently installed via RequestCancelScope.  cancel() fans out
    // to every entry so a process-wide Esc still stops all in-flight turns.
    std::mutex              tokens_mu_;
    std::vector<CancelToken*> active_tokens_;

    // Process-wide observability hooks.  Both nullable; CLI / unit-test
    // contexts leave them null and complete() / stream() short-circuit
    // the bookkeeping.  Lifetime is the caller's responsibility (the
    // ApiServer owns these for the running-server case).
    ProviderCircuitBreaker* breaker_ = nullptr;
    Metrics*                metrics_ = nullptr;
    ReasoningCallback       reasoning_cb_;
    ScriptedTransport       scripted_;

    // Connection lifecycle per provider.
    bool ensure_connection(const Provider& p, Conn& c);
    void close_connection(Conn& c);

    // Wire I/O — `c` is assumed connected.  Gemini puts the model id in the
    // URL path (`/v1beta/models/<model>:generateContent`), so the path is
    // computed per-request in complete()/stream() and passed in here rather
    // than read off the static Provider record.
    void send_request(const Provider& p, Conn& c,
                      const std::string& path,
                      const std::string& body, bool streaming);

    // Shared offline failure payload used by complete()/stream().
    static ApiResponse offline_auth_failure();
    std::string read_response(Conn& c);
    ApiResponse read_streaming_response(Conn& c, StreamCallback cb,
                                         Provider::Format fmt);
};

} // namespace arbiter
