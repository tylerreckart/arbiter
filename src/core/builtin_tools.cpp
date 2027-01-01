#include "core/builtin_tools.h"

#include "workspace_map.h"
#include "workspace_root.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace arbiter::core {

namespace {

namespace fs = std::filesystem;

bool result_is_error(const std::string& out) {
    return out.rfind("ERR:", 0) == 0;
}

std::vector<std::string> preview_lines_of(const std::string& text, size_t max_lines = 8) {
    std::vector<std::string> out;
    std::istringstream ss(text);
    std::string line;
    while (out.size() < max_lines && std::getline(ss, line)) {
        if (line.size() > 160) line = line.substr(0, 157) + "...";
        out.push_back(std::move(line));
    }
    return out;
}

const ConfirmFn& pick_confirm(const ToolContext& ctx, const BuiltinToolsConfig& cfg) {
    return ctx.confirm ? ctx.confirm : cfg.confirm;
}

ToolResult handle_read_file(const JsonValue& args,
                            const ToolContext& ctx,
                            std::size_t max_read_bytes) {
    const std::string rel = args.get_string("path");
    if (rel.empty()) return {false, "ERR: read_file requires 'path'", {}};

    std::string err;
    const std::string root = canonical_workspace_root(ctx.workspace_root, &err);
    if (root.empty()) {
        return {false, "ERR: " + (err.empty() ? "invalid workspace root" : err), {}};
    }

    fs::path p(rel);
    if (p.is_absolute()) {
        return {false, "ERR: read_file path must be relative to workspace", {}};
    }

    std::error_code ec;
    fs::path candidate = fs::weakly_canonical(fs::path(root) / p, ec);
    if (ec) {
        return {false, "ERR: cannot resolve path '" + rel + "': " + ec.message(), {}};
    }
    const std::string resolved = candidate.string();
    if (!path_within_canonical_root(root, resolved)) {
        return {false, "ERR: path escapes workspace root: " + rel, {}};
    }
    if (!fs::exists(candidate, ec) || fs::is_directory(candidate, ec)) {
        return {false, "ERR: file not found: " + rel, {}};
    }

    std::ifstream in(candidate, std::ios::binary);
    if (!in) {
        return {false, "ERR: cannot open file: " + rel, {}};
    }

    const int offset = std::max(1, args.get_int("offset", 1));
    const int limit  = args.get_int("limit", 0);  // 0 = no line limit

    std::ostringstream out;
    std::string line;
    int line_no = 0;
    int emitted = 0;
    std::size_t bytes = 0;
    bool truncated = false;

    while (std::getline(in, line)) {
        ++line_no;
        if (line_no < offset) continue;
        if (limit > 0 && emitted >= limit) {
            truncated = true;
            break;
        }
        std::string chunk = line + "\n";
        if (max_read_bytes > 0 && bytes + chunk.size() > max_read_bytes) {
            const std::size_t remain = max_read_bytes > bytes ? (max_read_bytes - bytes) : 0;
            if (remain > 0) out.write(chunk.data(), static_cast<std::streamsize>(remain));
            truncated = true;
            break;
        }
        out << chunk;
        bytes += chunk.size();
        ++emitted;
    }

    std::string text = out.str();
    if (truncated) {
        text += "\n[truncated]";
    }
    return {true, std::move(text), {}};
}

} // namespace

void register_builtin_tools(ToolRegistry& registry,
                            const BuiltinToolsConfig& cfg) {
    if (cfg.allow_fs_read) {
        registry.register_tool(
            ToolDefinition{
                "read_file",
                "Read a UTF-8 file inside the workspace, with optional 1-based line offset and line limit.",
                R"({"type":"object","properties":{"path":{"type":"string","description":"Relative path within the workspace"},"offset":{"type":"integer","description":"1-based starting line number"},"limit":{"type":"integer","description":"Maximum number of lines to return"}},"required":["path"]})",
            },
            [max_bytes = cfg.max_read_bytes](const JsonValue& args, const ToolContext& ctx) {
                return handle_read_file(args, ctx, max_bytes);
            },
            ToolOptions{true, {}});
    }

    if (cfg.allow_fs_read || cfg.write_interceptor) {
        registry.register_tool(
            ToolDefinition{
                "write_file",
                "Write or overwrite a file inside the workspace, creating parent directories as needed.",
                R"({"type":"object","properties":{"path":{"type":"string","description":"Relative path within the workspace"},"content":{"type":"string","description":"Full file contents to write"}},"required":["path","content"]})",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string path = args.get_string("path");
                if (path.empty()) return {false, "ERR: write_file requires 'path'", {}};
                auto content_val = args.get("content");
                if (!content_val || !content_val->is_string()) {
                    return {false, "ERR: write_file requires string 'content'", {}};
                }
                const std::string& content = content_val->as_string();

                if (const auto& confirm = pick_confirm(ctx, cfg)) {
                    ConfirmRequest req;
                    req.action = "write";
                    req.target = path;
                    req.summary = std::to_string(content.size()) + " bytes";
                    req.preview_lines = preview_lines_of(content);
                    if (!confirm(req)) {
                        return {false, "ERR: user declined write to " + path, {}};
                    }
                }

                const std::string res = cfg.write_interceptor
                    ? cfg.write_interceptor(path, content)
                    : cmd_write(path, content, ctx.workspace_root);
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.allow_fs_read) {
        registry.register_tool(
            ToolDefinition{
                "list_files",
                "List the directory tree of the workspace or a relative subdirectory.",
                R"({"type":"object","properties":{"path":{"type":"string","description":"Optional relative subdirectory"},"max_depth":{"type":"integer","description":"Maximum directory nesting depth"}}})",
            },
            [](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string rel = args.get_string("path");
                WorkspaceMapOptions opts;
                int depth = args.get_int("max_depth", opts.max_depth);
                if (depth > 0 && depth <= 16) opts.max_depth = depth;
                const std::string res = cmd_map(ctx.workspace_root, rel, opts);
                return {!result_is_error(res), res, {}};
            },
            ToolOptions{true, {}});
    }

    if (cfg.allow_host_exec || cfg.exec_invoker) {
        registry.register_tool(
            ToolDefinition{
                "exec",
                "Run a shell or workspace command and return stdout/stderr.",
                R"({"type":"object","properties":{"command":{"type":"string","description":"Command to execute"}},"required":["command"]})",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string command = args.get_string("command");
                if (command.empty()) return {false, "ERR: exec requires 'command'", {}};

                bool confirmed = false;
                if (const auto& confirm = pick_confirm(ctx, cfg)) {
                    ConfirmRequest req;
                    req.action = "exec";
                    req.target = command;
                    req.summary = cfg.exec_invoker ? "sandbox exec" : "host exec";
                    req.preview_lines = {command};
                    if (!confirm(req)) {
                        return {false, "ERR: user declined exec", {}};
                    }
                    confirmed = true;
                }

                auto run_host_exec = [&]() {
                    if (ctx.cancel) {
                        CommandCancelScope scope([c = ctx.cancel]() {
                            return c->load(std::memory_order_acquire);
                        });
                        return cmd_exec(command, confirmed);
                    }
                    return cmd_exec(command, confirmed);
                };

                const std::string res = cfg.exec_invoker
                    ? cfg.exec_invoker(command)
                    : run_host_exec();
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.allow_fetch) {
        registry.register_tool(
            ToolDefinition{
                "fetch_url",
                "Fetch the text content of an HTTP(S) URL (SSRF-guarded).",
                R"({"type":"object","properties":{"url":{"type":"string","description":"HTTP or HTTPS URL to fetch"}},"required":["url"]})",
            },
            [](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string url = args.get_string("url");
                if (url.empty()) return {false, "ERR: fetch_url requires 'url'", {}};
                const std::string res = cmd_fetch(url);
                return {!result_is_error(res), res, {}};
            },
            ToolOptions{true, {}});
    }

    if (cfg.search_invoker) {
        registry.register_tool(
            ToolDefinition{
                "web_search",
                "Search the web and return top results with URLs and snippets.",
                R"json({"type":"object","properties":{"query":{"type":"string","description":"Search query"},"top_n":{"type":"integer","description":"Maximum results (1-20)"}},"required":["query"]})json",
            },
            [search = cfg.search_invoker](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string query = args.get_string("query");
                if (query.empty()) return {false, "ERR: web_search requires 'query'", {}};
                const int top_n = std::clamp(args.get_int("top_n", 10), 1, 20);
                const std::string res = search(query, top_n);
                return {!result_is_error(res), res, {}};
            },
            ToolOptions{true, {}});
    }

    if (cfg.mcp_invoker) {
        registry.register_tool(
            ToolDefinition{
                "mcp_call",
                "List or invoke a tool exposed by a configured MCP server.",
                R"json({"type":"object","properties":{"server":{"type":"string","description":"MCP server name (omit to list all servers/tools)"},"tool":{"type":"string","description":"MCP tool name to invoke"},"arguments":{"type":"object","description":"JSON arguments object for the MCP tool"}}})json",
            },
            [mcp = cfg.mcp_invoker](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string server = args.get_string("server");
                const std::string tool   = args.get_string("tool");
                std::string res;
                if (tool.empty()) {
                    res = mcp("tools", server);
                } else {
                    if (server.empty()) {
                        return {false, "ERR: mcp_call requires 'server' when 'tool' is set", {}};
                    }
                    auto tool_args = args.get("arguments");
                    std::string call_str = server + " " + tool;
                    if (tool_args && !tool_args->is_null()) {
                        call_str += " " + json_serialize(*tool_args);
                    }
                    res = mcp("call", call_str);
                }
                return {!result_is_error(res), res, {}};
            });
    }
}

} // namespace arbiter::core
