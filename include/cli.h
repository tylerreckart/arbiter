#pragma once
// arbiter/include/cli.h
//
// Non-REPL entry points.  Each function corresponds to one command-line mode:
//
//   arbiter --init [--force]          → cmd_init       (create example agents + config dir)
//   arbiter --setup-tools             → cmd_setup_tools (MCP / search / browse wizard)
//   arbiter --api  [--port N]         → cmd_api        (HTTP+SSE orchestration API)
//   arbiter --send <a> <msg>          → cmd_oneshot    (one-turn request, no TUI)
//
//   Tenant management (for `--api` mode).  Manages local tenant identity
//   (name, token, disabled flag).
//     arbiter --add-tenant <name>                → cmd_add_tenant
//     arbiter --list-tenants                     → cmd_list_tenants
//     arbiter --rotate-tenant-token <id|name>    → cmd_rotate_tenant_token
//     arbiter --disable-tenant <id|name>         → cmd_disable_tenant
//     arbiter --enable-tenant <id|name>          → cmd_enable_tenant
//
// Interactive REPL lives under src/repl/ (cmd_interactive).

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace arbiter {

struct ApiServerOptions;
class TenantStore;
struct Tenant;
struct RemoteConnectConfig;

// `force` overwrites existing agent JSON files in ~/.arbiter/agents/.  By
// default cmd_init preserves files the user may have edited and only
// writes ones that don't exist yet — re-run with force=true (CLI: --force)
// to reset every starter back to the embedded definition.
void cmd_init(bool force = false);
void cmd_api(int port, const std::string& bind, bool verbose,
             bool allow_host_exec = false);
void cmd_oneshot(const std::string& agent_id, const std::string& msg,
                 const std::string& model_override = {},
                 std::optional<bool> allow_host_exec = std::nullopt,
                 const std::string& workspace_root = {});

// Interactive TUI/REPL.  `exec_allowed` gates /exec; `theme_override` selects
// a preset or custom theme name (empty ⇒ design-file / default).
void cmd_interactive(bool exec_allowed, std::string_view theme_override = {});

// Thin-client TUI bound to a remote `arbiter --api` (issue #83).
// Does not require local provider API keys.
void cmd_interactive_remote(RemoteConnectConfig cfg, bool exec_allowed,
                            std::string_view theme_override = {});

// Tenant admin.  Each opens ~/.arbiter/tenants.db, runs one operation, and
// prints a human-readable report.
void cmd_add_tenant(const std::string& name);
void cmd_list_tenants();
void cmd_rotate_tenant_token(const std::string& key);
void cmd_disable_tenant(const std::string& key);
void cmd_enable_tenant(const std::string& key);

// Apply ARBITER_SANDBOX_* env vars onto opts.  When ARBITER_SANDBOX_IMAGE
// is set, enables the sandbox and fills runtime/network/caps.  Workspaces
// root defaults to `default_workspaces_root` unless
// ARBITER_SANDBOX_WORKSPACES_ROOT is set.  Shared by `--api` and the TUI.
void apply_sandbox_env_to_options(ApiServerOptions& opts,
                                  const std::string& default_workspaces_root);

// Build ApiServerOptions for local (non-HTTP) orchestrator wiring — TUI,
// one-shot, scheduler ticks.  Mirrors cmd_api's env-var resolution for
// search keys, MCP/A2A registry paths, sandbox opt-in, and host exec.
ApiServerOptions make_cli_api_options(const std::string& config_dir,
                                      const std::map<std::string, std::string>& api_keys,
                                      bool exec_allowed);

// Ensure tenants.db has a primary tenant row (lowest id).  Creates
// "default" when empty; re-enables a disabled primary.
Tenant ensure_primary_tenant(TenantStore& store);

} // namespace arbiter
