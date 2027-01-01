#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "api_client.h"
#include "core/domain_tools.h"
#include "core/runtime.h"
#include "core/tool_registry.h"
#include "json.h"
#include "tenant_store.h"

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

using namespace arbiter;
using namespace arbiter::core;

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("arbiter_domain_tools_" + tag + "_" +
                std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

ToolResult call_tool(const ToolRegistry& reg,
                     const std::string& name,
                     const std::string& args_json,
                     const std::string& agent_id = "tester") {
    ToolCall tc;
    tc.id = "c1";
    tc.name = name;
    tc.arguments = args_json;
    ToolContext ctx;
    ctx.agent_id = agent_id;
    return reg.invoke(tc, {"*"}, ctx);
}

} // namespace

TEST_CASE("memory tool covers entries, supersession, relations, scratchpad, and tenant isolation") {
    TempDir tmp("mem");
    TenantStore store;
    store.open((tmp.path / "tenants.db").string());
    auto t1 = store.create_tenant("alpha");
    auto t2 = store.create_tenant("beta");
    auto c1 = store.create_conversation(t1.tenant.id, "chat1", "index");

    ToolRegistry reg1;
    DomainToolsConfig cfg1;
    cfg1.tenants = &store;
    cfg1.tenant_id = t1.tenant.id;
    cfg1.conversation_id = c1.id;
    register_domain_tools(reg1, cfg1);

    ToolRegistry reg2;
    DomainToolsConfig cfg2;
    cfg2.tenants = &store;
    cfg2.tenant_id = t2.tenant.id;
    register_domain_tools(reg2, cfg2);

    // Create entry #1
    auto r1 = call_tool(reg1, "memory", R"({
        "action": "create",
        "type": "user",
        "title": "Preferred editor",
        "content": "User prefers Neovim with LSP.",
        "tags": ["editor", "setup"]
    })");
    REQUIRE(r1.ok);
    auto j1 = json_parse(r1.output);
    REQUIRE(j1 != nullptr);
    const int id1 = j1->get_int("id", 0);
    CHECK(id1 > 0);
    CHECK(j1->get_string("source") == "agent:tester");

    // Tenant 2 cannot read tenant 1's entry
    auto cross = call_tool(reg2, "memory",
        R"({"action":"get","id":)" + std::to_string(id1) + "}");
    CHECK(!cross.ok);

    // Supersede entry #1 with entry #2
    auto r2 = call_tool(reg1, "memory", R"({
        "action": "create",
        "type": "user",
        "title": "Preferred editor updated",
        "content": "User switched to Helix editor.",
        "supersedes_ids": [)" + std::to_string(id1) + R"(]
    })");
    REQUIRE(r2.ok);
    auto j2 = json_parse(r2.output);
    const int id2 = j2->get_int("id", 0);
    CHECK(id2 > id1);

    // Graduated search finds #2 (active) and hides invalidated #1
    auto s = call_tool(reg1, "memory", R"({"action":"search","query":"editor"})");
    REQUIRE(s.ok);
    auto sj = json_parse(s.output);
    CHECK(sj->get_int("count", 0) == 1);
    CHECK(sj->get("entries")->as_array()[0]->get_int("id", 0) == id2);

    // Create entry #3 and link -> relations -> unlink
    auto r3 = call_tool(reg1, "memory", R"({
        "action": "create",
        "type": "project",
        "title": "Terminal stack",
        "content": "Runs inside Ghostty + tmux."
    })");
    REQUIRE(r3.ok);
    const int id3 = json_parse(r3.output)->get_int("id", 0);

    auto linked = call_tool(reg1, "memory",
        R"({"action":"link","source_id":)" + std::to_string(id2) +
        R"(,"target_id":)" + std::to_string(id3) + R"(,"relation":"relates_to"})");
    REQUIRE(linked.ok);
    const int rel_id = json_parse(linked.output)->get_int("id", 0);
    CHECK(rel_id > 0);

    auto got = call_tool(reg1, "memory",
        R"({"action":"get","id":)" + std::to_string(id2) + "}");
    REQUIRE(got.ok);
    CHECK(json_parse(got.output)->get("relations")->as_array().size() == 2);

    auto unlinked = call_tool(reg1, "memory",
        R"({"action":"unlink","relation_id":)" + std::to_string(rel_id) + "}");
    CHECK(unlinked.ok);

    // Update & delete
    auto upd = call_tool(reg1, "memory",
        R"({"action":"update","id":)" + std::to_string(id3) +
        R"(,"title":"Terminal stack v2"})");
    REQUIRE(upd.ok);
    CHECK(json_parse(upd.output)->get_string("title") == "Terminal stack v2");

    auto del = call_tool(reg1, "memory",
        R"({"action":"delete","id":)" + std::to_string(id3) + "}");
    CHECK(del.ok);

    // Scratchpad agent vs shared
    auto sp1 = call_tool(reg1, "memory",
        R"({"action":"scratchpad_append","content":"note alpha"})", "scout");
    CHECK(sp1.ok);
    auto sp_read = call_tool(reg1, "memory",
        R"({"action":"scratchpad_read"})", "scout");
    REQUIRE(sp_read.ok);
    CHECK(json_parse(sp_read.output)->get_string("content").find("note alpha") != std::string::npos);

    auto sp_shared = call_tool(reg1, "memory",
        R"({"action":"scratchpad_append","scope":"shared","content":"shared note"})", "scout");
    CHECK(sp_shared.ok);
    auto sp_shared_read = call_tool(reg1, "memory",
        R"({"action":"scratchpad_read","scope":"shared"})", "nexus");
    REQUIRE(sp_shared_read.ok);
    CHECK(json_parse(sp_shared_read.output)->get_string("content").find("shared note") != std::string::npos);

    auto sp_clr = call_tool(reg1, "memory",
        R"({"action":"scratchpad_clear","scope":"shared"})", "nexus");
    CHECK(sp_clr.ok);

    // Invalid type rejected
    auto bad = call_tool(reg1, "memory",
        R"({"action":"create","type":"bogus","title":"x","content":"y"})");
    CHECK(!bad.ok);
}

TEST_CASE("todo, schedule, lesson, and artifact tools round-trip cleanly") {
    TempDir tmp("domain");
    TenantStore store;
    store.open((tmp.path / "tenants.db").string());
    auto t = store.create_tenant("acme");
    auto c = store.create_conversation(t.tenant.id, "work", "index");

    int todo_hooks = 0;
    int sched_hooks = 0;

    ToolRegistry reg;
    DomainToolsConfig cfg;
    cfg.tenants = &store;
    cfg.tenant_id = t.tenant.id;
    cfg.conversation_id = c.id;
    cfg.max_artifact_read_bytes = 32;
    cfg.on_todos_changed = [&]() { ++todo_hooks; };
    cfg.on_schedules_changed = [&]() { ++sched_hooks; };
    register_domain_tools(reg, cfg);

    // ── Todo lifecycle ──
    auto ta = call_tool(reg, "todo",
        R"({"action":"add","subject":"Ship domain tools","description":"Wire all 5 tools"})");
    REQUIRE(ta.ok);
    const int todo_id = json_parse(ta.output)->get_int("id", 0);
    CHECK(todo_id > 0);
    CHECK(todo_hooks == 1);

    auto ts = call_tool(reg, "todo",
        R"({"action":"start","id":)" + std::to_string(todo_id) + "}");
    REQUIRE(ts.ok);
    CHECK(json_parse(ts.output)->get_string("status") == "in_progress");

    auto td = call_tool(reg, "todo",
        R"({"action":"done","id":)" + std::to_string(todo_id) + "}");
    REQUIRE(td.ok);
    CHECK(json_parse(td.output)->get_string("status") == "completed");
    CHECK(todo_hooks == 3);

    auto tl = call_tool(reg, "todo", R"({"action":"list"})");
    REQUIRE(tl.ok);
    CHECK(json_parse(tl.output)->get_int("count", 0) == 1);

    // ── Schedule lifecycle ──
    auto sb = call_tool(reg, "schedule",
        R"({"action":"create","when":"not a real time","message":"hello"})");
    CHECK(!sb.ok);
    CHECK(sb.output.find("every") != std::string::npos);

    auto sc = call_tool(reg, "schedule",
        R"({"action":"create","when":"every day at 09:00","message":"Daily standup summary"})",
        "jit-ops");
    REQUIRE(sc.ok);
    auto scj = json_parse(sc.output);
    const int sched_id = scj->get_int("id", 0);
    CHECK(sched_id > 0);
    CHECK(scj->get_string("schedule_kind") == "recurring");
    CHECK(scj->get_string("agent_id") == "index");
    CHECK(sched_hooks == 1);

    auto sp = call_tool(reg, "schedule",
        R"({"action":"pause","id":)" + std::to_string(sched_id) + "}");
    REQUIRE(sp.ok);
    CHECK(json_parse(sp.output)->get_string("status") == "paused");

    auto sr = call_tool(reg, "schedule",
        R"({"action":"resume","id":)" + std::to_string(sched_id) + "}");
    REQUIRE(sr.ok);
    CHECK(json_parse(sr.output)->get_string("status") == "active");

    auto sg = call_tool(reg, "schedule",
        R"({"action":"get","id":)" + std::to_string(sched_id) + "}");
    REQUIRE(sg.ok);
    CHECK(json_parse(sg.output)->get("recent_runs") != nullptr);

    auto scan = call_tool(reg, "schedule",
        R"({"action":"cancel","id":)" + std::to_string(sched_id) + "}");
    REQUIRE(scan.ok);
    CHECK(json_parse(scan.output)->get_string("status") == "canceled");

    // ── Lesson lifecycle ──
    auto lr = call_tool(reg, "lesson",
        R"({"action":"record","signature":"cmake:gcc11","lesson":"Explicitly pass map type for brace-init overloads"})",
        "nexus");
    REQUIRE(lr.ok);
    const int lesson_id = json_parse(lr.output)->get_int("id", 0);
    CHECK(lesson_id > 0);

    auto ls = call_tool(reg, "lesson",
        R"({"action":"search","query":"gcc11"})", "nexus");
    REQUIRE(ls.ok);
    CHECK(json_parse(ls.output)->get_int("count", 0) == 1);

    auto lh = call_tool(reg, "lesson",
        R"({"action":"hit","id":)" + std::to_string(lesson_id) + "}", "nexus");
    REQUIRE(lh.ok);
    CHECK(json_parse(lh.output)->get_int("hit_count", 0) == 1);

    // ── Artifact lifecycle ──
    auto abad = call_tool(reg, "artifact",
        R"({"action":"put","path":"../escape.txt","content":"nope"})");
    CHECK(!abad.ok);

    auto ap = call_tool(reg, "artifact",
        R"({"action":"put","path":"reports/summary.md","content":"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"})");
    REQUIRE(ap.ok);
    auto apj = json_parse(ap.output);
    const int art_id = apj->get_int("id", 0);
    CHECK(art_id > 0);
    CHECK(apj->get_string("mime_type") == "text/markdown");
    CHECK(apj->get_string("status") == "created");

    auto ag = call_tool(reg, "artifact",
        R"({"action":"get","path":"reports/summary.md"})");
    REQUIRE(ag.ok);
    auto agj = json_parse(ag.output);
    CHECK(agj->get_bool("truncated", false) == true);
    CHECK(agj->get_string("content").find("[truncated]") != std::string::npos);

    auto al = call_tool(reg, "artifact", R"({"action":"list"})");
    REQUIRE(al.ok);
    CHECK(json_parse(al.output)->get_int("count", 0) == 1);

    auto ad = call_tool(reg, "artifact",
        R"({"action":"delete","id":)" + std::to_string(art_id) + "}");
    CHECK(ad.ok);
}

TEST_CASE("CoreRuntime executes native memory and todo tool calls in one turn") {
    TempDir tmp("rt");
    TenantStore store;
    store.open((tmp.path / "tenants.db").string());
    auto t = store.create_tenant("rt_tenant");
    auto c = store.create_conversation(t.tenant.id, "rt_conv", "index");

    std::atomic<int> step{0};
    ApiClient client({});
    client.set_scripted_transport([&](const ApiRequest& req, bool, const StreamCallback*) {
        const int n = step.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        if (n == 0) {
            ToolCall tc1;
            tc1.id = "m1";
            tc1.name = "memory";
            tc1.arguments = R"({"action":"create","type":"project","title":"Release v2","content":"Clean-break v2 runtime shipped."})";
            ToolCall tc2;
            tc2.id = "t1";
            tc2.name = "todo";
            tc2.arguments = R"({"action":"add","subject":"Cut v2.0.0 tag"})";
            r.tool_calls = {tc1, tc2};
            return r;
        }
        bool saw_m1 = false, saw_t1 = false;
        for (const auto& m : req.messages) {
            if (m.role == "tool" && m.tool_call_id == "m1") saw_m1 = true;
            if (m.role == "tool" && m.tool_call_id == "t1") saw_t1 = true;
        }
        CHECK(saw_m1);
        CHECK(saw_t1);
        r.content = "Recorded memory and todo.";
        return r;
    });

    ToolRegistry reg;
    DomainToolsConfig cfg;
    cfg.tenants = &store;
    cfg.tenant_id = t.tenant.id;
    cfg.conversation_id = c.id;
    register_domain_tools(reg, cfg);

    JitConfig jcfg;
    jcfg.default_model = "openai/gpt-4o";
    CoreRuntime rt(client, std::move(reg), jcfg);

    AgentSpec spec;
    spec.id = "planner";
    spec.model = "openai/gpt-4o";
    spec.tools = {"memory", "todo"};

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "Remember v2 release and add a todo.");
    REQUIRE(res.ok);
    CHECK(res.content == "Recorded memory and todo.");

    TenantStore::EntryFilter mf;
    mf.conversation_id = c.id;
    CHECK(store.list_entries(t.tenant.id, mf).size() == 1);
    TenantStore::TodoFilter tf;
    tf.conversation_id = c.id;
    CHECK(store.list_todos(t.tenant.id, tf).size() == 1);
}

TEST_CASE("domain tools classify read-only actions as concurrent-safe and mutations as serialized") {
    TempDir tmp("conc");
    TenantStore store;
    store.open((tmp.path / "tenants.db").string());
    auto t = store.create_tenant("conc_tenant");
    auto c = store.create_conversation(t.tenant.id, "conc_conv", "index");

    ToolRegistry reg;
    DomainToolsConfig cfg;
    cfg.tenants = &store;
    cfg.tenant_id = t.tenant.id;
    cfg.conversation_id = c.id;
    register_domain_tools(reg, cfg);

    // Read-only actions -> concurrent-safe
    CHECK(reg.is_concurrent_safe(ToolCall{"1", "memory", R"({"action":"search","query":"foo"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"2", "memory", R"({"action":"list"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"3", "memory", R"({"action":"get","id":1})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"4", "memory", R"({"action":"relations","id":1})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"5", "memory", R"({"action":"scratchpad_read"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"6", "todo", R"({"action":"list"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"7", "schedule", R"({"action":"list"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"8", "schedule", R"({"action":"get","id":1})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"9", "lesson", R"({"action":"list"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"10", "lesson", R"({"action":"search","query":"q"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"11", "artifact", R"({"action":"get","id":1})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"12", "artifact", R"({"action":"list"})"}));

    // Mutating / invalid actions -> serialized (fail closed)
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"13", "memory", R"({"action":"create","type":"note","content":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"14", "memory", R"({"action":"delete","id":1})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"15", "memory", R"({"action":"scratchpad_write","content":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"16", "todo", R"({"action":"add","subject":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"17", "schedule", R"({"action":"create","prompt":"x","schedule":"daily"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"18", "lesson", R"({"action":"create","content":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"19", "artifact", R"({"action":"create","kind":"note","content":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"20", "memory", "{"}));
}
