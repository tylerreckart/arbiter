// tests/test_remote_connect.cpp — URL/token resolution + SSE turn consumer.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "remote/sse_reader.h"
#include "remote/connect_config.h"
#include "remote/sse_turn.h"
#include "render_policy.h"
#include "repl/queues.h"
#include "repl/repl_argv.h"
#include "stream_renderer.h"

#include <atomic>
#include <cstdlib>
#include <string>
#include <vector>

using namespace arbiter;

namespace {
struct GlyphModeGuard {
    std::string prev;
    bool had = false;
    explicit GlyphModeGuard(const char* mode) {
        if (const char* p = std::getenv("ARBITER_GLYPHS")) {
            had = true;
            prev = p;
        }
        setenv("ARBITER_GLYPHS", mode, 1);
    }
    ~GlyphModeGuard() {
        if (had) setenv("ARBITER_GLYPHS", prev.c_str(), 1);
        else unsetenv("ARBITER_GLYPHS");
    }
};
}  // namespace

TEST_CASE("normalize_api_base_url rejects missing scheme and empty host") {
    CHECK(normalize_api_base_url("").empty());
    CHECK(normalize_api_base_url("  ").empty());
    CHECK(normalize_api_base_url("arbiter.example.com").empty());
    CHECK(normalize_api_base_url("ftp://x").empty());
    CHECK(normalize_api_base_url("http://").empty());
    CHECK(normalize_api_base_url("https://").empty());
}

TEST_CASE("normalize_api_base_url strips trailing slashes") {
    CHECK(normalize_api_base_url("https://arbiter.example.com/") ==
          "https://arbiter.example.com");
    CHECK(normalize_api_base_url("http://127.0.0.1:8080///") ==
          "http://127.0.0.1:8080");
}

TEST_CASE("normalize_api_base_url keeps a path prefix") {
    CHECK(normalize_api_base_url("https://arbiter.example.com/v1/") ==
          "https://arbiter.example.com/v1");
}

TEST_CASE("normalize_api_base_url rejects query, fragment, userinfo, and controls") {
    // Query on the *base* concatenates into every request as
    // `https://host?x/v1/foo` — the path never reaches the server.
    CHECK(normalize_api_base_url("https://arbiter.example.com?x=1").empty());
    CHECK(normalize_api_base_url("https://arbiter.example.com/v1?x=1").empty());
    CHECK(normalize_api_base_url("https://arbiter.example.com#frag").empty());
    // --connect authenticates with --token, not URL userinfo.  Leaving
    // user:pass@ in would send HTTP basic auth and print the password.
    CHECK(normalize_api_base_url("https://user:pass@arbiter.example.com").empty());
    CHECK(normalize_api_base_url("https://atr_leaked@host.example").empty());
    CHECK(normalize_api_base_url("https://host.example\r\nX: y").empty());
    CHECK(normalize_api_base_url(std::string("https://host.example") + '\0' + "x").empty());
}

TEST_CASE("api_display_host extracts host:port") {
    CHECK(api_display_host("https://arbiter.example.com") == "arbiter.example.com");
    CHECK(api_display_host("http://127.0.0.1:8080") == "127.0.0.1:8080");
}

TEST_CASE("api_display_host strips userinfo and path leftovers") {
    CHECK(api_display_host("https://user:secret@arbiter.example.com:8443/v1") ==
          "arbiter.example.com:8443");
    CHECK(api_display_host("http://127.0.0.1:8080?x=1") == "127.0.0.1:8080");
    CHECK(api_display_host("https://arbiter.example.com#frag") == "arbiter.example.com");
}

TEST_CASE("resolve_remote_connect requires URL") {
    RemoteConnectConfig cfg;
    const std::string err = resolve_remote_connect(cfg);
    CHECK_FALSE(err.empty());
}

TEST_CASE("resolve_remote_connect requires token") {
    RemoteConnectConfig cfg;
    cfg.base_url = "https://arbiter.example.com/";
    const std::string err = resolve_remote_connect(cfg);
    CHECK_FALSE(err.empty());
    CHECK(err.find("token") != std::string::npos);
}

TEST_CASE("resolve_remote_connect accepts URL with token") {
    RemoteConnectConfig cfg;
    cfg.base_url = "https://arbiter.example.com/";
    cfg.token = "atr_test";
    CHECK(resolve_remote_connect(cfg).empty());
    CHECK(cfg.base_url == "https://arbiter.example.com");
    CHECK(cfg.display_host == "arbiter.example.com");
    CHECK(cfg.token == "atr_test");
}

TEST_CASE("resolve_remote_connect reads env fallbacks") {
    RemoteConnectConfig cfg;
    ::setenv("ARBITER_API_URL", "http://localhost:9090", 1);
    ::setenv("ARBITER_API_TOKEN", "atr_test_token", 1);
    CHECK(resolve_remote_connect(cfg).empty());
    CHECK(cfg.base_url == "http://localhost:9090");
    CHECK(cfg.token == "atr_test_token");
    ::unsetenv("ARBITER_API_URL");
    ::unsetenv("ARBITER_API_TOKEN");
}

TEST_CASE("parse_connect_argv picks --connect and --token") {
    const char* argv[] = {
        "arbiter", "--connect", "https://h.example", "--token", "atr_x", nullptr
    };
    auto cfg = parse_connect_argv(5, const_cast<char**>(argv));
    CHECK(cfg.base_url == "https://h.example");
    CHECK(cfg.token == "atr_x");
    CHECK(argv_has_connect(5, const_cast<char**>(argv)));
}

TEST_CASE("parse_connect_argv allows --connect without URL") {
    const char* argv[] = {"arbiter", "--connect", "--theme", "nord", nullptr};
    auto cfg = parse_connect_argv(4, const_cast<char**>(argv));
    CHECK(cfg.base_url.empty());
    CHECK(argv_has_connect(4, const_cast<char**>(argv)));
    CHECK(argv_launches_interactive(4, const_cast<char**>(argv)));
}

TEST_CASE("RemoteSseTurnConsumer feeds text deltas and done") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);

    consumer.on_event("request_received",
        R"({"request_id":"abc123","tenant":"default","tenant_id":1,"message":"hi"})");
    consumer.on_event("text", R"({"agent":"index","stream_id":1,"depth":0,"delta":"Hello"})");
    consumer.on_event("text", R"({"agent":"index","stream_id":1,"depth":0,"delta":" world"})");
    consumer.on_event("done",
        R"({"ok":true,"content":"Hello world","input_tokens":10,"output_tokens":2,"request_id":"abc123"})");

    auto result = consumer.finish(false);
    CHECK(result.ok);
    CHECK(result.request_id == "abc123");
    CHECK(result.content == "Hello world");
    CHECK(result.input_tokens == 10);
    CHECK(result.output_tokens == 2);
    CHECK(result.error.empty());
}

TEST_CASE("RemoteSseTurnConsumer surfaces done.ok=false") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    consumer.on_event("done", R"({"ok":false,"error":"upstream failed","content":""})");
    auto result = consumer.finish(false);
    CHECK_FALSE(result.ok);
    CHECK(result.error == "upstream failed");
}

TEST_CASE("RemoteSseTurnConsumer drops recoverable error on done.ok=true") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    consumer.on_event("error",
        R"({"message":"skipping stored agent 'broken' for tenant 1: invalid json"})");
    consumer.on_event("text", R"({"delta":"ok"})");
    consumer.on_event("done",
        R"({"ok":true,"content":"ok","input_tokens":3,"output_tokens":1})");
    auto result = consumer.finish(false);
    CHECK(result.ok);
    CHECK(result.content == "ok");
    CHECK(result.error.empty());
    CHECK(result.input_tokens == 3);
    CHECK(result.output_tokens == 1);
}

TEST_CASE("RemoteSseTurnConsumer keeps SSE error when done.ok=false has no error") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    consumer.on_event("error", R"({"message":"history load failed"})");
    consumer.on_event("done", R"({"ok":false,"content":""})");
    auto result = consumer.finish(false);
    CHECK_FALSE(result.ok);
    CHECK(result.error == "history load failed");
}

TEST_CASE("RemoteSseTurnConsumer prefers done.error over earlier SSE error") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    consumer.on_event("error", R"({"message":"skipping stored agent 'x'"})");
    consumer.on_event("done", R"({"ok":false,"error":"agent not found","content":""})");
    auto result = consumer.finish(false);
    CHECK_FALSE(result.ok);
    CHECK(result.error == "agent not found");
}

TEST_CASE("RemoteSseTurnConsumer cancel without done") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    consumer.on_event("request_received", R"({"request_id":"r1"})");
    consumer.on_event("text", R"({"delta":"partial"})");
    auto result = consumer.finish(true);
    CHECK_FALSE(result.ok);
    CHECK(result.cancelled);
    CHECK(result.error == "interrupted");
    CHECK(result.request_id == "r1");
}

TEST_CASE("RemoteSseTurnConsumer captures request_id via hook") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    std::string seen;
    RemoteTurnHooks hooks;
    hooks.on_request_id = [&](const std::string& id) { seen = id; };
    RemoteSseTurnConsumer consumer(renderer, queue, hooks);
    consumer.on_event("request_received", R"({"request_id":"hooked"})");
    CHECK(seen == "hooked");
}

TEST_CASE("RemoteSseTurnConsumer paints intent and advisor chrome") {
    GlyphModeGuard mode("unicode");
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);

    consumer.on_event("intent",
        R"({"kind":"research","source":"heuristic","target_agent":"research","applied":true})");
    consumer.on_event("advisor",
        R"({"agent":"index","kind":"consult","detail":"pin the API?"})");
    consumer.on_event("advisor",
        R"({"agent":"research","kind":"gate_redirect","detail":"add a test"})");
    consumer.on_event("advisor",
        R"({"agent":"research","kind":"gate_halt","detail":"nope"})");
    consumer.on_event("escalation",
        R"({"agent":"research","reason":"incomplete"})");

    auto items = queue.drain_items();
    std::vector<std::string> prose;
    for (const auto& item : items) {
        if (item.kind != OutputItem::Kind::Prose) continue;
        for (const auto& line : item.styled_lines) prose.push_back(line.text);
    }
    REQUIRE(prose.size() == 4);  // intent, consult, redirect, halt (gate_halt skipped)
    CHECK(prose[0].find("\u2192 ") == 0);
    CHECK(prose[0].find("research") != std::string::npos);
    CHECK(prose[1].find("\u25C6 ") == 0);
    CHECK(prose[1].find("advise") != std::string::npos);
    CHECK(prose[2].find("\u21BA ") == 0);
    CHECK(prose[2].find("redirect") != std::string::npos);
    CHECK(prose[3].find("\u25A0 ") == 0);
    CHECK(prose[3].find("halt") != std::string::npos);
    CHECK(prose[3].find("incomplete") != std::string::npos);
}

TEST_CASE("SseReader pipes into RemoteSseTurnConsumer") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);
    RemoteSseTurnConsumer consumer(renderer, queue);
    remote::SseReader reader([&](const std::string& name, const std::string& data) {
        consumer.on_event(name, data);
    });

    const std::string chunk =
        "event: request_received\n"
        "data: {\"request_id\":\"sse1\"}\n"
        "\n"
        "event: text\n"
        "data: {\"delta\":\"ok\"}\n"
        "\n"
        "event: done\n"
        "data: {\"ok\":true,\"content\":\"ok\",\"input_tokens\":1,\"output_tokens\":1}\n"
        "\n";
    reader.feed(chunk.data(), chunk.size());
    reader.flush(true);

    auto result = consumer.finish(false);
    CHECK(result.ok);
    CHECK(result.request_id == "sse1");
    CHECK(result.content == "ok");
}

TEST_CASE("CommandQueue caps pending depth") {
    CommandQueue q;
    for (int i = 0; i < CommandQueue::kMaxDepth; ++i) {
        CHECK(q.push("item " + std::to_string(i)));
    }
    CHECK_FALSE(q.push("overflow"));
    CHECK(q.pending() == CommandQueue::kMaxDepth);
}

TEST_CASE("CommandQueue pop drains capped queue") {
    CommandQueue q;
    for (int i = 0; i < CommandQueue::kMaxDepth; ++i) {
        CHECK(q.push("x"));
    }
    std::string out;
    CHECK(q.try_pop(out));
    CHECK(q.push("replacement"));
    CHECK(q.pending() == CommandQueue::kMaxDepth);
}

TEST_CASE("CommandQueue push_unbounded bypasses the user-submit cap") {
    CommandQueue q;
    for (int i = 0; i < CommandQueue::kMaxDepth; ++i) {
        CHECK(q.push("item " + std::to_string(i)));
    }
    CHECK_FALSE(q.push("overflow"));
    q.push_unbounded("[PANE RESULT]");
    CHECK(q.pending() == CommandQueue::kMaxDepth + 1);
    std::string out;
    for (int i = 0; i < CommandQueue::kMaxDepth; ++i) {
        CHECK(q.try_pop(out));
    }
    CHECK(q.try_pop(out));
    CHECK(out == "[PANE RESULT]");
}

TEST_CASE("OutputQueue try_drop_last_user_echo removes an undrained echo") {
    OutputQueue q;
    q.push_user_echo("hello", /*notify=*/false);
    CHECK(q.try_drop_last_user_echo());
    CHECK(q.drain_items().empty());
    q.push_user_echo("kept", /*notify=*/false);
    q.push("response");
    CHECK_FALSE(q.try_drop_last_user_echo());
    auto items = q.drain_items();
    REQUIRE(items.size() == 2);
    CHECK(items[0].kind == OutputItem::Kind::UserEcho);
    CHECK(items[0].data == "kept");
}

TEST_CASE("OutputQueue clear_live_prose does not push placeholder items") {
    OutputQueue q;
    q.push("done");
    q.clear_live_prose();
    auto items = q.drain_items();
    REQUIRE(items.size() == 1);
    CHECK(items[0].kind == OutputItem::Kind::Text);
}

TEST_CASE("OutputQueue clear_live_prose is a no-op without a live tail") {
    OutputQueue queue;
    queue.push_prose({styled_plain_line("committed", StyleId::Default)});
    queue.clear_live_prose();
    auto items = queue.drain_items();
    REQUIRE(items.size() == 1);
    CHECK(items[0].kind == OutputItem::Kind::Prose);

    queue.set_live_prose(styled_plain_line("live", StyleId::Default));
    queue.clear_live_prose();
    items = queue.drain_items();
    REQUIRE(items.size() == 1);
    CHECK(items[0].kind == OutputItem::Kind::LiveProse);
    CHECK(items[0].styled_lines.empty());
}

TEST_CASE("StreamRenderer paints live tail before newline") {
    OutputQueue queue;
    StreamRenderer renderer(kMasterStream, queue);

    renderer.feed("The quick");
    auto items = queue.drain_items();
    REQUIRE_FALSE(items.empty());
    bool saw_live = false;
    for (const auto& item : items) {
        if (item.kind != OutputItem::Kind::LiveProse) continue;
        REQUIRE_FALSE(item.styled_lines.empty());
        CHECK(item.styled_lines.front().text == "The quick");
        saw_live = true;
    }
    CHECK(saw_live);

    renderer.feed(" brown fox");
    items = queue.drain_items();
    saw_live = false;
    for (const auto& item : items) {
        if (item.kind != OutputItem::Kind::LiveProse) continue;
        REQUIRE_FALSE(item.styled_lines.empty());
        CHECK(item.styled_lines.front().text == "The quick brown fox");
        saw_live = true;
    }
    CHECK(saw_live);

    renderer.feed(".\n");
    items = queue.drain_items();
    bool saw_prose = false;
    saw_live = false;
    for (const auto& item : items) {
        if (item.kind == OutputItem::Kind::Prose) {
            REQUIRE_FALSE(item.styled_lines.empty());
            CHECK(item.styled_lines.front().text.find("The quick brown fox") !=
                  std::string::npos);
            saw_prose = true;
        }
        if (item.kind == OutputItem::Kind::LiveProse && !item.styled_lines.empty()) {
            saw_live = true;
        }
    }
    CHECK(saw_prose);
    CHECK_FALSE(saw_live);
}
