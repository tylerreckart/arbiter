#pragma once
// arbiter/include/core/domain_tools.h — Native v2 JSON tools for Arbiter's
// persistent domain services: structured memory (+ scratchpads), todos,
// scheduled tasks, lessons, artifacts, and remote A2A agent calls.
//
// Kept separate from core/builtin_tools.h so minimal arbiter_core consumers
// have no compile-time dependency on SQLite (TenantStore) or libcurl A2A.

#include "core/tool_registry.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace arbiter {

class TenantStore;

namespace a2a {
class Manager;
} // namespace a2a

namespace core {

struct DomainToolsConfig {
    // Non-owning handle to the active tenant store.  When non-null and
    // `tenant_id > 0`, registers: memory, todo, schedule, lesson, artifact.
    TenantStore* tenants         = nullptr;
    int64_t      tenant_id       = 0;
    int64_t      conversation_id = 0;  // 0 = unscoped / tenant-wide default

    // Optional remote A2A manager.  When non-null and at least one remote
    // agent is configured, registers: a2a_call.
    std::shared_ptr<a2a::Manager> a2a_manager;

    // Optional callbacks invoked after mutations (e.g. live TUI sidebar sync).
    std::function<void()>                   on_todos_changed;
    std::function<void()>                   on_schedules_changed;
    std::function<void(const std::string&)> log_error;

    // Maximum bytes returned inline by artifact(action="get").
    std::size_t max_artifact_read_bytes = 64 * 1024;
};

// Register native JSON domain tools onto `registry`:
//   - memory, todo, schedule, lesson, artifact (when tenants && tenant_id > 0)
//   - a2a_call (when a2a_manager && !a2a_manager->agent_names().empty())
void register_domain_tools(ToolRegistry& registry,
                           const DomainToolsConfig& cfg);

// Load an a2a::Manager from a registry JSON path.  Returns nullptr when the
// path is empty, the file does not exist, or no remote agents are configured.
// Parse errors are reported via `log_error` (if set) and yield nullptr.
std::shared_ptr<a2a::Manager> load_a2a_manager(
    const std::string& registry_path,
    const std::function<void(const std::string&)>& log_error = {});

} // namespace core
} // namespace arbiter
