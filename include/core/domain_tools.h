#pragma once
// arbiter/include/core/domain_tools.h — Native v2 JSON tools for Arbiter's
// persistent domain services: structured memory (+ scratchpads), todos,
// scheduled tasks, lessons, and artifacts.
//
// Kept separate from core/builtin_tools.h so minimal arbiter_core consumers
// have no compile-time dependency on SQLite (TenantStore).

#include "core/tool_registry.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace arbiter {

class TenantStore;

namespace core {

struct DomainToolsConfig {
    // Non-owning handle to the active tenant store.  When non-null and
    // `tenant_id > 0`, registers: memory, todo, schedule, lesson, artifact.
    TenantStore* tenants         = nullptr;
    int64_t      tenant_id       = 0;
    int64_t      conversation_id = 0;  // 0 = unscoped / tenant-wide default

    // Optional callbacks invoked after mutations (e.g. live TUI sidebar sync).
    std::function<void()>                   on_todos_changed;
    std::function<void()>                   on_schedules_changed;
    std::function<void(const std::string&)> log_error;

    // Maximum bytes returned inline by artifact(action="get").
    std::size_t max_artifact_read_bytes = 64 * 1024;
};

// Register native JSON domain tools onto `registry`:
//   memory, todo, schedule, lesson, artifact (when tenants && tenant_id > 0).
void register_domain_tools(ToolRegistry& registry,
                           const DomainToolsConfig& cfg);

} // namespace core
} // namespace arbiter
