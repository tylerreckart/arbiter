#pragma once
// arbiter/include/commands.h — Host command primitives and shared tool types.

#include "workspace_map.h"
#include "workspace_root.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace arbiter {

// Fetch a URL via curl. Returns extracted text or "ERR: ..." on failure.
std::string cmd_fetch(const std::string& url);

// Raw bytes variant of cmd_fetch. No HTML->text transform; same SSRF guards.
struct FetchedResource {
    bool        ok = false;
    std::string error;          // populated when ok=false
    std::string body;           // raw bytes (not necessarily UTF-8)
    std::string content_type;   // verbatim Content-Type header (lowercased up to ';')
    int64_t     byte_count = 0; // body.size() at completion
};
FetchedResource cmd_fetch_bytes(const std::string& url, int64_t max_bytes);

// Base64-encode raw bytes (no line breaks, no padding stripped).
std::string base64_encode(const std::string& bytes);

// Run a host command. Plain argv (no shell syntax) is posix_spawnp'd.
// Pipes, redirects, substitution, globs, and other shell syntax run via
// /bin/sh only when confirmed=true. Destructive argv (rm, sudo, an
// interpreter running a file or program, ...) is refused unless confirmed.
// Output is stdout+stderr, capped at 32 KB. A non-zero exit is appended
// as "[exit N]".
std::string cmd_exec(const std::string& command, bool confirmed = false);

// True when `cmd` must be confirmed before it runs: shell syntax (pipes,
// redirects, `$()`, globs, ...), destructive argv (rm, sudo, mkfs, git
// force-push, find -delete, tee, ...), or an interpreter invoked on a file
// or program. Quote-aware.
bool is_destructive_exec(const std::string& cmd);

// Optional per-thread cancel poll observed by cmd_exec so Esc / HTTP cancel
// terminates the spawned process group promptly. Nested scopes restore the
// previous poll.
using CancelPollFn = std::function<bool()>;
class CommandCancelScope {
public:
    explicit CommandCancelScope(CancelPollFn fn);
    ~CommandCancelScope();
    CommandCancelScope(const CommandCancelScope&) = delete;
    CommandCancelScope& operator=(const CommandCancelScope&) = delete;
private:
    CancelPollFn prev_;
};
bool command_dispatch_cancelled();

// Sandbox-backed exec invoker. When null, exec falls back to cmd_exec.
using ExecInvoker = std::function<std::string(const std::string& command)>;

// Host write size cap (CLI / TUI disk path). API interceptors enforce
// file_max_bytes separately; this bounds the non-intercepted path.
inline constexpr std::size_t kMaxWriteBytes = 10 * 1024 * 1024;

// Write content to a file at path (creates parent directories).
// Returns "OK: wrote N bytes to <path>" or "ERR: ...".
//
// When `workspace_root` is non-empty it must name an existing directory;
// the write is resolved under that root (never silently falling back to
// process cwd). Empty `workspace_root` keeps the process-cwd bind used by
// CLI / `--send`.
std::string cmd_write(const std::string& path, const std::string& content,
                      std::string_view workspace_root = {});

// Intercept file writes — when set, write_file routes content through this
// callback instead of touching the server filesystem.
using WriteInterceptor = std::function<std::string(const std::string& path,
                                                    const std::string& content)>;

// Read/write/clear an agent's local markdown scratchpad file.
std::string cmd_mem_read(const std::string& agent_id, const std::string& memory_dir);
std::string cmd_mem_write(const std::string& agent_id, const std::string& text,
                          const std::string& memory_dir);
void cmd_mem_clear(const std::string& agent_id, const std::string& memory_dir);

// Shared scratchpad — pipeline-scoped memory visible to all agents.
std::string cmd_mem_shared_read(const std::string& memory_dir);
std::string cmd_mem_shared_write(const std::string& text, const std::string& memory_dir);
std::string cmd_mem_shared_clear(const std::string& memory_dir);

// Gatekeeper for potentially-destructive operations. Carries enough context
// for the TUI to render a permission card (action, target, content preview).
// Returns true to proceed, false to abort. If unset, guarded tools run
// without prompting.
struct ConfirmRequest {
    std::string action;                       // "write" | "exec" | ...
    std::string target;                       // path or command
    std::string summary;                      // e.g. "12 lines, 340 bytes"
    std::vector<std::string> preview_lines;   // truncated content / cmd preview
};
using ConfirmFn = std::function<bool(const ConfirmRequest& request)>;

// Per-tool lifecycle event for TUI / API observers.
struct ToolActivityEvent {
    enum class Phase { Started, Finished };
    Phase       phase = Phase::Started;
    std::string id;              // stable within a turn (e.g. "t1", "t2")
    std::string agent_id;        // agent that dispatched the tool
    std::string label;           // sidebar / row text
    std::string kind;            // fetch|exec|write|mcp|...
    std::string detail;          // truncated args / path
    bool        ok = true;       // meaningful on Finished
    std::string result_preview;  // truncated body preview; Finished only
};
using ToolStatusFn = std::function<void(const ToolActivityEvent& event)>;

// Web-search bridge used by the native `web_search` tool and REPL `/search`.
using SearchInvoker = std::function<std::string(const std::string& query,
                                                  int top_n)>;

// MCP session bridge used by the native `mcp_call` tool and REPL `/mcp`.
using MCPInvoker = std::function<std::string(const std::string& kind,
                                              const std::string& args)>;

} // namespace arbiter
