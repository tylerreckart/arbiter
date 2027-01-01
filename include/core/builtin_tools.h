#pragma once
// arbiter/include/core/builtin_tools.h — Native JSON schemas and handlers for
// Arbiter's core workspace, shell, web, and bridge tools.

#include "commands.h"
#include "core/tool_registry.h"

#include <cstddef>

namespace arbiter::core {

struct BuiltinToolsConfig {
    // Optional overrides; when unset, safe host primitives are used.
    ExecInvoker      exec_invoker;       // sandbox / container exec bridge
    WriteInterceptor write_interceptor;  // virtual / SSE file capture bridge
    SearchInvoker    search_invoker;     // web search bridge (registers "web_search")
    MCPInvoker       mcp_invoker;        // MCP tool bridge (registers "mcp_call")
    ConfirmFn        confirm;            // default approval gate if ToolContext::confirm is null

    bool        allow_fs_read   = true;  // registers "read_file" and "list_files" (disable in multi-tenant API without sandbox workspace)
    bool        allow_host_exec = true;  // registers "exec" when true or exec_invoker is set
    bool        allow_fetch     = true;  // registers "fetch_url" (SSRF-guarded)
    std::size_t max_read_bytes  = 64 * 1024;
};

// Register the standard v2 native JSON tools onto `registry`:
//   read_file, edit_file, list_files, glob, grep (when allow_fs_read),
//   write_file (when allow_fs_read || write_interceptor),
//   exec (when allow_host_exec || exec_invoker),
//   fetch_url (when allow_fetch),
//   web_search (when search_invoker),
//   mcp_call, browse (when mcp_invoker).
void register_builtin_tools(ToolRegistry& registry,
                            const BuiltinToolsConfig& cfg = {});

} // namespace arbiter::core
