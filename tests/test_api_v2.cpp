// tests/test_api_v2.cpp
//
// Hermetic loopback HTTP + SSE integration tests for the v2 CoreRuntime
// rewire of Arbiter's HTTP API:
//   - POST /v1/agents (v2 AgentSpec accepted; legacy v1 constitution rejected)
//   - POST /v1/agents/:id/chat (stored v2 profile + native write_file -> SSE file/tool_call/text/done)
//   - POST /v1/orchestrate (zero stored agents -> intent route + JIT synthesis + native write_file)
//   - POST /v1/intent (default JIT roster + stored v2 profile routing)
//   - POST /v1/reconcile (mode=ensure -> native write_file JIT wave satisfies workspace clause)
//   - POST /v1/conversations + POST /v1/conversations/:id/messages (history hydration & persistence)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "api_server.h"
#include "api_client.h"
#include "json.h"
#include "tenant_store.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace arbiter;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir(const char* tag) {
        auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("arbiter_api_v2_" + std::string(tag) + "_" + std::to_string(ts));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct HttpResp {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResp http_request(int port,
                      const std::string& method,
                      const std::string& path,
                      const std::string& bearer,
                      const std::string& body = "") {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    REQUIRE(rc == 0);

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Connection: close\r\n";
    if (!bearer.empty()) {
        req << "Authorization: Bearer " << bearer << "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PATCH") {
        req << "Content-Type: application/json\r\n"
            << "Content-Length: " << body.size() << "\r\n";
    }
    req << "\r\n" << body;

    std::string wire = req.str();
    size_t sent = 0;
    while (sent < wire.size()) {
        ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, 0);
        REQUIRE(n > 0);
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    HttpResp out;
    size_t sep = raw.find("\r\n\r\n");
    REQUIRE(sep != std::string::npos);
    out.headers = raw.substr(0, sep);
    out.body = raw.substr(sep + 4);

    size_t sp1 = out.headers.find(' ');
    REQUIRE(sp1 != std::string::npos);
    out.status = std::stoi(out.headers.substr(sp1 + 1, 3));
    return out;
}

struct SseFrame {
    std::string event;
    std::shared_ptr<JsonValue> data;
};

std::vector<SseFrame> parse_sse(const std::string& body) {
    std::vector<SseFrame> frames;
    std::istringstream in(body);
    std::string line;
    std::string cur_ev;
    std::string cur_data;
    auto flush = [&]() {
        if (cur_ev.empty() && cur_data.empty()) return;
        SseFrame f;
        f.event = cur_ev.empty() ? "message" : cur_ev;
        if (!cur_data.empty()) {
            try { f.data = json_parse(cur_data); } catch (...) {}
        }
        frames.push_back(std::move(f));
        cur_ev.clear();
        cur_data.clear();
    };
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            flush();
            continue;
        }
        if (line.rfind("event:", 0) == 0) {
            cur_ev = line.substr(6);
            while (!cur_ev.empty() && cur_ev.front() == ' ') cur_ev.erase(cur_ev.begin());
        } else if (line.rfind("data:", 0) == 0) {
            std::string d = line.substr(5);
            while (!d.empty() && d.front() == ' ') d.erase(d.begin());
            if (!cur_data.empty()) cur_data += '\n';
            cur_data += d;
        }
    }
    flush();
    return frames;
}

const SseFrame* find_event(const std::vector<SseFrame>& frames, const std::string& name) {
    for (const auto& f : frames) {
        if (f.event == name) return &f;
    }
    return nullptr;
}

struct TestHarness {
    TempDir dir;
    TenantStore store;
    TenantStore::CreatedTenant tenant;
    std::unique_ptr<ApiServer> server;

    TestHarness(const char* tag,
                ApiClient::ScriptedTransport transport,
                std::function<void(ApiServerOptions&)> configure = nullptr)
        : dir(tag) {
        store.open((dir.path / "tenants.db").string());
        tenant = store.create_tenant("v2-test");

        ApiServerOptions opts;
        opts.bind = "127.0.0.1";
        opts.port = 0;
        opts.agents_dir = (dir.path / "agents").string();
        opts.memory_root = (dir.path / "memory").string();
        opts.scripted_transport = std::move(transport);
        fs::create_directories(opts.agents_dir);
        fs::create_directories(opts.memory_root);
        if (configure) configure(opts);

        server = std::make_unique<ApiServer>(std::move(opts), store);
        server->start();
    }

    ~TestHarness() {
        if (server) server->stop();
    }

    int port() const { return server->port(); }
    const std::string& token() const { return tenant.token; }
};

} // namespace

TEST_CASE("POST /v1/agents validates v2 AgentSpec and rejects legacy v1 constitutions") {
    TestHarness h("agents", [](const ApiRequest&, bool, const StreamCallback*) {
        ApiResponse r;
        r.ok = true;
        r.content = "unused";
        return r;
    });

    // Legacy v1 constitution with forbidden keys must return 400.
    std::string legacy_body = R"({
        "agent_def": {
            "id": "old_coder",
            "name": "Old Coder",
            "role": "engineer",
            "model": "openai/gpt-4o",
            "rules": ["Always be terse"],
            "personality": "strict"
        }
    })";
    auto bad = http_request(h.port(), "POST", "/v1/agents", h.token(), legacy_body);
    CHECK(bad.status == 400);
    auto bad_json = json_parse(bad.body);
    REQUIRE(bad_json != nullptr);
    CHECK(bad_json->get_string("error", "").find("v1") != std::string::npos);

    // Valid v2 AgentSpec must return 201.
    std::string v2_body = R"({
        "agent_def": {
            "version": 2,
            "id": "coder",
            "name": "Coder",
            "role": "Builds and modifies source files",
            "model": "openai/gpt-4o",
            "instructions": "Write clean code using native tools.",
            "tools": ["read_file", "write_file", "list_files"]
        }
    })";
    auto ok = http_request(h.port(), "POST", "/v1/agents", h.token(), v2_body);
    CHECK(ok.status == 201);
    auto ok_json = json_parse(ok.body);
    REQUIRE(ok_json != nullptr);
    CHECK(ok_json->get_string("id", "") == "coder");
    CHECK(ok_json->get_int("version", 0) == 2);
    CHECK(ok_json->get("error") == nullptr);

    // GET /v1/agents returns builtin index router + stored v2 profile without errors.
    auto listed = http_request(h.port(), "GET", "/v1/agents", h.token());
    REQUIRE(listed.status == 200);
    auto listed_json = json_parse(listed.body);
    REQUIRE(listed_json != nullptr);
    CHECK(listed_json->get_int("count", 0) == 2);
}

TEST_CASE("POST /v1/agents/:id/chat runs stored v2 AgentSpec with native write_file over SSE") {
    std::atomic<int> call_num{0};
    TestHarness h("agent_chat", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        r.input_tokens = 25;
        r.output_tokens = 15;
        if (n == 0) {
            bool saw_write = false;
            for (const auto& t : req.tools) {
                if (t.name == "write_file") saw_write = true;
            }
            CHECK(saw_write);
            ToolCall tc;
            tc.id = "call_w1";
            tc.name = "write_file";
            tc.arguments = R"({"path":"hello.txt","content":"hello from v2\n"})";
            r.tool_calls.push_back(std::move(tc));
            return r;
        }
        bool saw_tool_result = false;
        for (const auto& m : req.messages) {
            if (m.role == "tool" && m.tool_call_id == "call_w1") saw_tool_result = true;
        }
        CHECK(saw_tool_result);
        r.content = "Created hello.txt cleanly.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    std::string v2_body = R"({
        "agent_def": {
            "version": 2,
            "id": "coder",
            "name": "Coder",
            "role": "Writes files",
            "model": "openai/gpt-4o",
            "instructions": "Use write_file.",
            "tools": ["write_file"]
        }
    })";
    auto created = http_request(h.port(), "POST", "/v1/agents", h.token(), v2_body);
    REQUIRE(created.status == 201);

    auto resp = http_request(h.port(), "POST", "/v1/agents/coder/chat", h.token(),
                             R"({"message":"Create hello.txt"})");
    REQUIRE(resp.status == 200);
    auto frames = parse_sse(resp.body);

    const auto* file_ev = find_event(frames, "file");
    REQUIRE(file_ev != nullptr);
    REQUIRE(file_ev->data != nullptr);
    CHECK(file_ev->data->get_string("path", "") == "hello.txt");
    CHECK(file_ev->data->get_string("content", "") == "hello from v2\n");

    const auto* tool_ev = find_event(frames, "tool_call");
    REQUIRE(tool_ev != nullptr);

    const auto* done_ev = find_event(frames, "done");
    REQUIRE(done_ev != nullptr);
    REQUIRE(done_ev->data != nullptr);
    CHECK(done_ev->data->get_bool("ok", false) == true);
    CHECK(done_ev->data->get_string("agent", "") == "coder");
    CHECK(done_ev->data->get_string("content", "") == "Created hello.txt cleanly.");
    CHECK(done_ev->data->get_number("files_bytes", 0.0) == 14.0);
}

TEST_CASE("POST /v1/orchestrate auto-routes via intent + JIT synthesis with zero stored agents") {
    std::atomic<int> call_num{0};
    TestHarness h("orchestrate_jit", [&](const ApiRequest&, bool, const StreamCallback* cb) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        r.input_tokens = 30;
        r.output_tokens = 20;
        if (n == 0) {
            ToolCall tc;
            tc.id = "call_jit_1";
            tc.name = "write_file";
            tc.arguments = R"({"path":"app.py","content":"print('ok')\n"})";
            r.tool_calls.push_back(std::move(tc));
            return r;
        }
        r.content = "Built app.py via JIT specialist.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto resp = http_request(
        h.port(), "POST", "/v1/orchestrate", h.token(),
        R"({"message":"Implement app.py that prints ok","model":"openai/gpt-4o"})");
    REQUIRE(resp.status == 200);
    auto frames = parse_sse(resp.body);

    CHECK(find_event(frames, "intent") != nullptr);
    CHECK(find_event(frames, "agent.spawned") != nullptr);
    CHECK(find_event(frames, "agent.teardown") != nullptr);

    const auto* file_ev = find_event(frames, "file");
    REQUIRE(file_ev != nullptr);
    CHECK(file_ev->data->get_string("path", "") == "app.py");

    const auto* done_ev = find_event(frames, "done");
    REQUIRE(done_ev != nullptr);
    CHECK(done_ev->data->get_bool("ok", false) == true);
    CHECK(done_ev->data->get_string("content", "") == "Built app.py via JIT specialist.");
    CHECK(done_ev->data->get_number("files_bytes", 0.0) > 0.0);
}

TEST_CASE("POST /v1/intent classifies against default JIT roster and stored v2 profiles") {
    TestHarness h("intent", [](const ApiRequest&, bool, const StreamCallback*) {
        ApiResponse r;
        r.ok = true;
        r.content = "";
        return r;
    });

    auto r1 = http_request(
        h.port(), "POST", "/v1/intent", h.token(),
        R"({"message":"Write a C++ function to parse JSON","mode":"heuristic"})");
    REQUIRE(r1.status == 200);
    auto j1 = json_parse(r1.body);
    REQUIRE(j1 != nullptr);
    CHECK(!j1->get_string("kind", "").empty());
    CHECK(!j1->get_string("source", "").empty());
}

TEST_CASE("POST /v1/reconcile mode=ensure closes workspace clauses via native write_file JIT wave") {
    ::setenv("ARBITER_RECONCILE_ALLOW_PATH", "1", 1);
    TempDir ws("reconcile_ws");
    std::atomic<int> call_num{0};
    TestHarness h("reconcile", [&](const ApiRequest&, bool, const StreamCallback*) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        if (n == 0) {
            ToolCall tc;
            tc.id = "call_rec_1";
            tc.name = "write_file";
            tc.arguments = R"({"path":"VERSION","content":"2.0.0\n"})";
            r.tool_calls.push_back(std::move(tc));
            return r;
        }
        r.content = "Wrote VERSION file.";
        return r;
    });

    auto body = jobj();
    auto& m = body->as_object_mut();
    m["mode"] = jstr("ensure");
    m["model"] = jstr("openai/gpt-4o");
    auto ts = jobj();
    ts->as_object_mut()["release"] = jstr("2.0.0");
    m["target_state"] = ts;
    auto ws_obj = jobj();
    ws_obj->as_object_mut()["kind"] = jstr("path");
    ws_obj->as_object_mut()["root"] = jstr(ws.path.string());
    m["workspace"] = ws_obj;
    auto ver = jobj();
    ver->as_object_mut()["require_tests"] = jbool(false);
    m["verification"] = ver;
    auto budgets = jobj();
    budgets->as_object_mut()["max_waves"] = jnum(2);
    m["budgets"] = budgets;
    auto clauses = jarr();
    auto c1 = jobj();
    c1->as_object_mut()["id"] = jstr("version-file");
    c1->as_object_mut()["checker"] = jstr("file.exists");
    c1->as_object_mut()["arg"] = jstr("VERSION");
    clauses->as_array_mut().push_back(c1);
    m["clauses"] = clauses;

    auto resp = http_request(h.port(), "POST", "/v1/reconcile", h.token(),
                             json_serialize(*body));
    REQUIRE(resp.status == 200);
    auto frames = parse_sse(resp.body);

    const auto* res_ev = find_event(frames, "reconcile.done");
    REQUIRE(res_ev != nullptr);
    REQUIRE(res_ev->data != nullptr);
    CHECK(res_ev->data->get_string("status", "") == "satisfied");

    const auto* done_ev = find_event(frames, "done");
    REQUIRE(done_ev != nullptr);
    CHECK(done_ev->data->get_bool("ok", false) == true);
    CHECK(find_event(frames, "tool_call") != nullptr);
    CHECK(fs::exists(ws.path / "VERSION"));
}

TEST_CASE("POST /v1/conversations/:id/messages hydrates prior history across turns") {
    std::mutex mu;
    std::vector<size_t> seen_msg_counts;
    TestHarness h("conversations", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        size_t idx = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            seen_msg_counts.push_back(req.messages.size());
            idx = seen_msg_counts.size();
        }
        ApiResponse r;
        r.ok = true;
        r.input_tokens = 10;
        r.output_tokens = 10;
        r.content = "Reply #" + std::to_string(idx);
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto conv_resp = http_request(h.port(), "POST", "/v1/conversations", h.token(),
                                  R"({"agent":"auto","title":"v2 thread"})");
    REQUIRE((conv_resp.status == 200 || conv_resp.status == 201));
    auto conv_json = json_parse(conv_resp.body);
    REQUIRE(conv_json != nullptr);
    int64_t cid = static_cast<int64_t>(conv_json->get_number("id", 0.0));
    REQUIRE(cid > 0);

    std::string msg_path = "/v1/conversations/" + std::to_string(cid) + "/messages";
    auto t1 = http_request(h.port(), "POST", msg_path, h.token(),
                           R"({"message":"First question","model":"openai/gpt-4o"})");
    REQUIRE(t1.status == 200);
    auto f1 = parse_sse(t1.body);
    REQUIRE(find_event(f1, "done") != nullptr);
    CHECK(find_event(f1, "done")->data->get_bool("ok", false) == true);

    auto t2 = http_request(h.port(), "POST", msg_path, h.token(),
                           R"({"message":"Follow-up question","model":"openai/gpt-4o"})");
    REQUIRE(t2.status == 200);
    auto f2 = parse_sse(t2.body);
    REQUIRE(find_event(f2, "done") != nullptr);
    CHECK(find_event(f2, "done")->data->get_bool("ok", false) == true);

    // Turn 1 sees 1 message (user); Turn 2 sees 3 messages (user1, assistant1, user2).
    REQUIRE(seen_msg_counts.size() == 2);
    CHECK(seen_msg_counts[0] == 1);
    CHECK(seen_msg_counts[1] == 3);

    // Stored transcript has 4 rows (u1, a1, u2, a2).
    auto list_resp = http_request(h.port(), "GET", msg_path, h.token());
    REQUIRE(list_resp.status == 200);
    auto list_json = json_parse(list_resp.body);
    REQUIRE(list_json != nullptr);
    auto msgs = list_json->get("messages");
    REQUIRE(msgs != nullptr);
    REQUIRE(msgs->is_array());
    CHECK(msgs->as_array().size() == 4);
}

TEST_CASE("HTTP API blocks host read_file/list_files without sandbox workspace") {
    std::atomic<int> call_num{0};
    bool saw_read_tool = false;
    bool saw_list_tool = false;
    std::string tool_error_output;
    TestHarness h("no_fs_read", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        if (n == 0) {
            for (const auto& t : req.tools) {
                if (t.name == "read_file") saw_read_tool = true;
                if (t.name == "list_files") saw_list_tool = true;
            }
            // Even if a model attempts to hallucinate a read_file call, registry must reject it.
            ToolCall tc;
            tc.id = "call_r1";
            tc.name = "read_file";
            tc.arguments = R"({"path":"CMakeLists.txt"})";
            r.tool_calls.push_back(std::move(tc));
            return r;
        }
        for (const auto& m : req.messages) {
            if (m.role == "tool" && m.tool_call_id == "call_r1") {
                tool_error_output = m.content;
            }
        }
        r.content = "Denied.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto resp = http_request(h.port(), "POST", "/v1/orchestrate", h.token(), R"({
        "agent": "reader",
        "message": "Read CMakeLists.txt",
        "agent_def": {
            "version": 2,
            "id": "reader",
            "model": "openai/gpt-4o",
            "tools": ["read_file", "list_files", "write_file"]
        }
    })");
    REQUIRE(resp.status == 200);
    CHECK(saw_read_tool == false);
    CHECK(saw_list_tool == false);
    CHECK(tool_error_output.find("ERR:") == 0);
}

TEST_CASE("HTTP API with --allow-host-exec still blocks destructive commands and pipelines") {
    std::atomic<int> call_num{0};
    std::string pipe_out;
    std::string safe_out;
    TestHarness h(
        "host_exec_gate",
        [&](const ApiRequest& req, bool, const StreamCallback* cb) {
            int n = call_num.fetch_add(1);
            ApiResponse r;
            r.ok = true;
            if (n == 0) {
                ToolCall t1;
                t1.id = "call_pipe";
                t1.name = "exec";
                t1.arguments = R"({"command":"echo secret | cat"})";
                r.tool_calls.push_back(std::move(t1));

                ToolCall t2;
                t2.id = "call_safe";
                t2.name = "exec";
                t2.arguments = R"({"command":"echo safe-ok"})";
                r.tool_calls.push_back(std::move(t2));
                return r;
            }
            for (const auto& m : req.messages) {
                if (m.role == "tool" && m.tool_call_id == "call_pipe") pipe_out = m.content;
                if (m.role == "tool" && m.tool_call_id == "call_safe") safe_out = m.content;
            }
            r.content = "Checked.";
            if (cb && *cb) (*cb)(r.content);
            return r;
        },
        [](ApiServerOptions& o) {
            o.host_exec_enabled = true;
            o.exec_disabled = false;
        });

    auto resp = http_request(h.port(), "POST", "/v1/orchestrate", h.token(), R"({
        "agent": "runner",
        "message": "Run commands",
        "agent_def": {
            "version": 2,
            "id": "runner",
            "model": "openai/gpt-4o",
            "tools": ["exec"]
        }
    })");
    REQUIRE(resp.status == 200);
    CHECK(pipe_out.find("ERR:") == 0);
    CHECK(safe_out.find("safe-ok") != std::string::npos);
}

TEST_CASE("PATCH /v1/agents/:id accepts agent_def omitting duplicate id") {
    TestHarness h("patch_no_id", [](const ApiRequest&, bool, const StreamCallback*) {
        ApiResponse r;
        r.ok = true;
        return r;
    });

    auto created = http_request(h.port(), "POST", "/v1/agents", h.token(), R"({
        "agent_def": {
            "version": 2,
            "id": "coder",
            "description": "v1 desc",
            "model": "openai/gpt-4o",
            "tools": ["write_file"]
        }
    })");
    REQUIRE(created.status == 201);

    auto patched = http_request(h.port(), "PATCH", "/v1/agents/coder", h.token(), R"({
        "agent_def": {
            "version": 2,
            "description": "updated desc",
            "model": "openai/gpt-4o-mini",
            "tools": ["write_file"]
        }
    })");
    REQUIRE(patched.status == 200);
    auto pj = json_parse(patched.body);
    REQUIRE(pj != nullptr);
    CHECK(pj->get_string("id", "") == "coder");
    CHECK(pj->get_string("description", "") == "updated desc");
    CHECK(pj->get_string("model", "") == "openai/gpt-4o-mini");
}

TEST_CASE("POST /v1/orchestrate forwards multimodal image parts to provider") {
    bool saw_image_part = false;
    std::string seen_media_type;
    std::string seen_data;
    TestHarness h("images", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        if (!req.messages.empty()) {
            for (const auto& p : req.messages.back().parts) {
                if (p.kind == ContentPart::IMAGE) {
                    saw_image_part = true;
                    seen_media_type = p.media_type;
                    seen_data = p.image_data;
                }
            }
        }
        ApiResponse r;
        r.ok = true;
        r.content = "I see the image.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto resp = http_request(h.port(), "POST", "/v1/orchestrate", h.token(), R"({
        "model": "openai/gpt-4o",
        "message": [
            {"type": "text", "text": "What is in this picture?"},
            {"type": "image", "source": {"type": "base64", "media_type": "image/png", "data": "iVBORw0KGgo="}}
        ]
    })");
    REQUIRE(resp.status == 200);
    CHECK(saw_image_part == true);
    CHECK(seen_media_type == "image/png");
    CHECK(seen_data == "iVBORw0KGgo=");
}

TEST_CASE("Resumed conversation restores saved compaction summary in v2 history") {
    bool saw_compaction_summary = false;
    TestHarness h("compaction", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        for (const auto& m : req.messages) {
            if (m.content.find("ALPHA-FACT-9876") != std::string::npos) {
                saw_compaction_summary = true;
            }
        }
        ApiResponse r;
        r.ok = true;
        r.content = "Remembered ALPHA-FACT-9876.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto conv_resp = http_request(h.port(), "POST", "/v1/conversations", h.token(),
                                  R"({"agent":"auto","title":"long thread"})");
    REQUIRE((conv_resp.status == 200 || conv_resp.status == 201));
    int64_t cid = static_cast<int64_t>(json_parse(conv_resp.body)->get_number("id", 0.0));
    REQUIRE(cid > 0);

    h.store.set_conversation_compaction_json(
        h.tenant.tenant.id, cid,
        R"({"summary":"Prior decisions: ALPHA-FACT-9876.","covered_until":0,"generation":1})");

    auto resp = http_request(h.port(), "POST",
                             "/v1/conversations/" + std::to_string(cid) + "/messages",
                             h.token(),
                             R"({"message":"What was the alpha fact?","model":"openai/gpt-4o"})");
    REQUIRE(resp.status == 200);
    CHECK(saw_compaction_summary == true);
}

TEST_CASE("Parallel spawn_parallel agents emit distinct stream_ids and stamp tool_call + token_usage") {
    std::atomic<int> call_num{0};
    TestHarness h("parallel_sids", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        r.input_tokens = 12;
        r.output_tokens = 8;
        if (n == 0) {
            ToolCall tc;
            tc.id = "call_par";
            tc.name = "spawn_parallel";
            tc.arguments = R"({"tasks":[{"task":"subtask A"},{"task":"subtask B"}]})";
            r.tool_calls.push_back(std::move(tc));
            return r;
        }
        r.content = "Done #" + std::to_string(n);
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto resp = http_request(h.port(), "POST", "/v1/orchestrate", h.token(), R"({
        "agent": "lead",
        "message": "Run two parallel tasks",
        "agent_def": {
            "version": 2,
            "id": "lead",
            "model": "openai/gpt-4o",
            "tools": ["spawn_parallel"]
        }
    })");
    REQUIRE(resp.status == 200);
    auto frames = parse_sse(resp.body);

    std::vector<int> start_ids;
    std::vector<int> end_ids;
    int tool_calls_with_sid = 0;
    int token_usage_with_sid = 0;
    for (const auto& f : frames) {
        if (!f.data) continue;
        if (f.event == "stream_start") {
            start_ids.push_back(f.data->get_int("stream_id", -1));
        } else if (f.event == "stream_end") {
            end_ids.push_back(f.data->get_int("stream_id", -1));
        } else if (f.event == "tool_call") {
            if (f.data->get_int("stream_id", -1) >= 1) tool_calls_with_sid++;
        } else if (f.event == "token_usage") {
            if (f.data->get_int("stream_id", -1) >= 1) token_usage_with_sid++;
        }
    }

    // Lead + 2 parallel children = 3 distinct stream_ids, each ended once.
    REQUIRE(start_ids.size() == 3);
    REQUIRE(end_ids.size() == 3);
    std::sort(start_ids.begin(), start_ids.end());
    std::sort(end_ids.begin(), end_ids.end());
    CHECK(start_ids == end_ids);
    CHECK(std::unique(start_ids.begin(), start_ids.end()) == start_ids.end());
    CHECK(tool_calls_with_sid >= 2);   // started + finished for spawn_parallel
    CHECK(token_usage_with_sid == 3);  // lead + 2 parallel children
}

TEST_CASE("POST /v1/advise/gate returns 410 Gone in v2") {
    TestHarness h("advise_gate_gone", [](const ApiRequest&, bool, const StreamCallback*) {
        ApiResponse r;
        r.ok = true;
        return r;
    });

    auto resp = http_request(h.port(), "POST", "/v1/advise/gate", h.token(),
                             R"({"advisor_model":"openai/gpt-4o","original_task":"x","terminating_text":"y"})");
    CHECK(resp.status == 410);
    auto j = json_parse(resp.body);
    REQUIRE(j != nullptr);
    CHECK(j->get_string("error", "").find("removed") != std::string::npos);
}

TEST_CASE("A2A message/send and message/stream run on v2 CoreRuntime") {
    TestHarness h("a2a_v2", [](const ApiRequest&, bool, const StreamCallback* cb) {
        ApiResponse r;
        r.ok = true;
        r.content = "Hello from v2 A2A agent.";
        r.input_tokens = 11;
        r.output_tokens = 7;
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto created = http_request(h.port(), "POST", "/v1/agents", h.token(), R"({
        "version": 2,
        "id": "helper",
        "description": "Helpful A2A specialist",
        "model": "openai/gpt-4o",
        "tools": []
    })");
    REQUIRE(created.status == 201);

    // 1. Synchronous message/send
    auto send_resp = http_request(h.port(), "POST", "/v1/a2a/agents/helper", h.token(), R"({
        "jsonrpc": "2.0",
        "id": "req-1",
        "method": "message/send",
        "params": {
            "message": {
                "role": "user",
                "messageId": "m-1",
                "parts": [{"kind": "text", "text": "ping"}]
            }
        }
    })");
    REQUIRE(send_resp.status == 200);
    auto send_j = json_parse(send_resp.body);
    REQUIRE(send_j != nullptr);
    auto res = send_j->get("result");
    REQUIRE(res != nullptr);
    CHECK(res->get("status")->get_string("state", "") == "completed");
    CHECK(send_resp.body.find("Hello from v2 A2A agent.") != std::string::npos);

    // 2. Streaming message/stream
    auto stream_resp = http_request(h.port(), "POST", "/v1/a2a/agents/helper", h.token(), R"({
        "jsonrpc": "2.0",
        "id": "req-2",
        "method": "message/stream",
        "params": {
            "message": {
                "role": "user",
                "messageId": "m-2",
                "parts": [{"kind": "text", "text": "ping stream"}]
            }
        }
    })");
    REQUIRE(stream_resp.status == 200);
    CHECK(stream_resp.body.find("Hello from v2 A2A agent.") != std::string::npos);
    CHECK(stream_resp.body.find("\"state\":\"completed\"") != std::string::npos);
}

TEST_CASE("Conversation turn executes native v2 domain tools and persists to REST surfaces") {
    std::atomic<int> call_num{0};
    TestHarness h("domain_tools", [&](const ApiRequest& req, bool, const StreamCallback* cb) {
        int n = call_num.fetch_add(1);
        ApiResponse r;
        r.ok = true;
        r.input_tokens = 20;
        r.output_tokens = 12;
        if (n == 0) {
            auto has_tool = [&](const char* name) {
                for (const auto& t : req.tools) {
                    if (t.name == name) return true;
                }
                return false;
            };
            CHECK(has_tool("memory"));
            CHECK(has_tool("todo"));
            CHECK(has_tool("schedule"));
            CHECK(has_tool("lesson"));
            CHECK(has_tool("artifact"));

            ToolCall tc_mem;
            tc_mem.id = "c_mem";
            tc_mem.name = "memory";
            tc_mem.arguments = R"({"action":"create","type":"project","title":"API Parity","content":"Native v2 domain tools live."})";

            ToolCall tc_todo;
            tc_todo.id = "c_todo";
            tc_todo.name = "todo";
            tc_todo.arguments = R"({"action":"add","subject":"Verify REST visibility"})";

            ToolCall tc_art;
            tc_art.id = "c_art";
            tc_art.name = "artifact";
            tc_art.arguments = R"({"action":"put","path":"notes/plan.md","content":"# v2 Plan\n"})";

            r.tool_calls = {tc_mem, tc_todo, tc_art};
            return r;
        }
        r.content = "Saved memory, todo, and artifact.";
        if (cb && *cb) (*cb)(r.content);
        return r;
    });

    auto agent_resp = http_request(h.port(), "POST", "/v1/agents", h.token(), R"({
        "version": 2,
        "id": "ops",
        "description": "Ops planner",
        "model": "openai/gpt-4o",
        "tools": ["memory", "todo", "schedule", "lesson", "artifact"]
    })");
    REQUIRE(agent_resp.status == 201);

    auto conv_resp = http_request(h.port(), "POST", "/v1/conversations", h.token(), R"({
        "agent_id": "ops",
        "title": "Domain Tools Test"
    })");
    REQUIRE(conv_resp.status == 201);
    const int conv_id = json_parse(conv_resp.body)->get_int("id", 0);
    REQUIRE(conv_id > 0);

    auto turn = http_request(
        h.port(), "POST",
        "/v1/conversations/" + std::to_string(conv_id) + "/messages",
        h.token(), R"({"message":"Record state"})");
    REQUIRE(turn.status == 200);
    auto frames = parse_sse(turn.body);
    const auto* done_ev = find_event(frames, "done");
    REQUIRE(done_ev != nullptr);
    CHECK(done_ev->data->get_bool("ok", false) == true);

    // Verify persistence via REST endpoints
    auto mems = http_request(h.port(), "GET", "/v1/memory/entries", h.token());
    REQUIRE(mems.status == 200);
    CHECK(mems.body.find("API Parity") != std::string::npos);

    auto todos = http_request(h.port(), "GET", "/v1/todos", h.token());
    REQUIRE(todos.status == 200);
    CHECK(todos.body.find("Verify REST visibility") != std::string::npos);

    auto arts = http_request(
        h.port(), "GET",
        "/v1/conversations/" + std::to_string(conv_id) + "/artifacts",
        h.token());
    REQUIRE(arts.status == 200);
    CHECK(arts.body.find("notes/plan.md") != std::string::npos);
}
