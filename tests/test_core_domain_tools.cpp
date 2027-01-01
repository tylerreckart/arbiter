#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "a2a/manager.h"
#include "api_client.h"
#include "core/domain_tools.h"
#include "core/runtime.h"
#include "core/tool_registry.h"
#include "json.h"
#include "tenant_store.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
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

// Tiny single-threaded loopback HTTP server for testing a2a_call end-to-end.
class MockA2aServer {
public:
    MockA2aServer() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        ::listen(listen_fd_, 8);

        thread_ = std::thread([this]() { serve(); });
    }

    ~MockA2aServer() {
        stop_.store(true);
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (thread_.joinable()) thread_.join();
    }

    std::string endpoint_url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v1/a2a/agents/weather";
    }

private:
    void serve() {
        while (!stop_.load()) {
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) break;
            handle(cfd);
            ::close(cfd);
        }
    }

    void handle(int cfd) {
        std::string req;
        char buf[4096];
        size_t header_end = std::string::npos;
        size_t content_len = 0;
        while (true) {
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    const std::string hdrs = req.substr(0, header_end);
                    auto pos = hdrs.find("Content-Length:");
                    if (pos == std::string::npos) pos = hdrs.find("content-length:");
                    if (pos != std::string::npos) {
                        content_len = static_cast<size_t>(std::stoul(hdrs.substr(pos + 15)));
                    }
                }
            }
            if (header_end != std::string::npos &&
                req.size() >= header_end + 4 + content_len) {
                break;
            }
        }

        const std::string body =
            (header_end != std::string::npos) ? req.substr(header_end + 4) : "";
        std::string resp_body;

        if (req.rfind("GET ", 0) == 0 && req.find("agent-card.json") != std::string::npos) {
            resp_body = R"({
                "protocolVersion": "1.0",
                "name": "WeatherBot",
                "description": "Reports weather forecasts",
                "url": ")" + endpoint_url() + R"(",
                "version": "1.0.0",
                "defaultInputModes": ["text"],
                "defaultOutputModes": ["text"],
                "capabilities": {"streaming": false},
                "skills": [{"id": "forecast", "name": "Forecast", "description": "Get forecast"}]
            })";
        } else {
            auto j = json_parse(body);
            const std::string method = j ? j->get_string("method") : "";
            auto id_val = j ? j->get("id") : jnum(1);
            const std::string id_str = id_val ? json_serialize(*id_val) : "1";

            if (method == "message/send") {
                resp_body = R"({
                    "jsonrpc": "2.0",
                    "id": )" + id_str + R"(,
                    "result": {
                        "id": "task-42",
                        "contextId": "ctx-99",
                        "status": {
                            "state": "completed",
                            "message": {
                                "kind": "message",
                                "role": "agent",
                                "messageId": "a-1",
                                "parts": [{"kind": "text", "text": "Sunny 72F"}]
                            }
                        }
                    }
                })";
            } else if (method == "tasks/get") {
                resp_body = R"({
                    "jsonrpc": "2.0",
                    "id": )" + id_str + R"(,
                    "result": {
                        "id": "task-42",
                        "contextId": "ctx-99",
                        "status": {"state": "completed"},
                        "artifacts": [{
                            "artifactId": "art-1",
                            "parts": [{"kind": "text", "text": "Cached Sunny 72F"}]
                        }]
                    }
                })";
            } else if (method == "tasks/cancel") {
                resp_body = R"({
                    "jsonrpc": "2.0",
                    "id": )" + id_str + R"(,
                    "result": {
                        "id": "task-42",
                        "contextId": "ctx-99",
                        "status": {"state": "canceled"}
                    }
                })";
            } else {
                resp_body = R"({"jsonrpc":"2.0","id":)" + id_str +
                            R"(,"error":{"code":-32601,"message":"unknown method"}})";
            }
        }

        std::string http =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: " + std::to_string(resp_body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + resp_body;
        ssize_t total = 0;
        while (total < static_cast<ssize_t>(http.size())) {
            ssize_t w = ::send(cfd, http.data() + total,
                               http.size() - static_cast<size_t>(total), 0);
            if (w <= 0) break;
            total += w;
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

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
        R"({"action":"add","subject":"Ship domain tools","description":"Wire all 6 tools"})");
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
    CHECK(sb.output.find("every") != std::string::npos); // help text returned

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

TEST_CASE("a2a_call tool discovers cards and invokes remote JSON-RPC peers") {
    MockA2aServer srv;
    TempDir tmp("a2a");
    const std::string reg_path = (tmp.path / "a2a_agents.json").string();
    {
        std::ofstream f(reg_path);
        f << R"({"agents":{"weather":{"url":")" << srv.endpoint_url() << R"("}}})";
    }

    // 1. JSON registry loader loads entries and keeps SSRF protection enabled.
    auto file_mgr = load_a2a_manager(reg_path);
    REQUIRE(file_mgr != nullptr);
    CHECK(file_mgr->has("weather"));
    {
        ToolRegistry guarded_reg;
        DomainToolsConfig gcfg;
        gcfg.a2a_manager = file_mgr;
        register_domain_tools(guarded_reg, gcfg);
        auto blocked = call_tool(guarded_reg, "a2a_call",
            R"({"action":"send","agent":"weather","message":"hi"})");
        CHECK(!blocked.ok);
    }

    // 2. Programmatic manager with ssrf_guard=false exercises full loopback RPC round-trip.
    auto mgr = std::make_shared<a2a::Manager>(std::vector<a2a::RemoteAgentConfig>{
        a2a::RemoteAgentConfig{"weather", srv.endpoint_url(), "", /*ssrf_guard=*/false}
    });

    ToolRegistry reg;
    DomainToolsConfig cfg;
    cfg.a2a_manager = mgr;
    register_domain_tools(reg, cfg);

    CHECK(reg.has("a2a_call"));
    CHECK(!reg.has("memory")); // tenants was null

    auto listed = call_tool(reg, "a2a_call", R"({"action":"list","include_cards":true})");
    REQUIRE(listed.ok);
    auto lj = json_parse(listed.output);
    REQUIRE(lj != nullptr);
    CHECK(lj->get_int("count", 0) == 1);
    auto card = lj->get("agents")->as_array()[0]->get("card");
    REQUIRE(card != nullptr);
    CHECK(card->get_string("name") == "WeatherBot");

    auto sent = call_tool(reg, "a2a_call",
        R"({"action":"send","agent":"weather","message":"Forecast for NYC?"})");
    REQUIRE(sent.ok);
    auto sj = json_parse(sent.output);
    CHECK(sj->get_string("task_id") == "task-42");
    CHECK(sj->get_string("state") == "completed");
    CHECK(sj->get_string("text") == "Sunny 72F");

    auto got = call_tool(reg, "a2a_call",
        R"({"action":"get_task","agent":"weather","task_id":"task-42"})");
    REQUIRE(got.ok);
    CHECK(json_parse(got.output)->get_string("text") == "Cached Sunny 72F");

    auto canceled = call_tool(reg, "a2a_call",
        R"({"action":"cancel_task","agent":"weather","task_id":"task-42"})");
    REQUIRE(canceled.ok);
    CHECK(json_parse(canceled.output)->get_string("state") == "canceled");

    auto missing = call_tool(reg, "a2a_call",
        R"({"action":"send","agent":"ghost","message":"hi"})");
    CHECK(!missing.ok);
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
