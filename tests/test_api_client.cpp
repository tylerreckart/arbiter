// tests/test_api_client.cpp — Unit tests for API client edge cases
//
// parse_host is file-static in api_client.cpp, so we test it indirectly
// by reimplementing the same logic here and testing that. This validates
// the algorithm without breaking encapsulation.
//
// build_body_* are public static methods on ApiClient, so we test them
// directly: assemble an ApiRequest with a multipart Message and verify the
// JSON body each provider emits matches that provider's wire shape.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "api_client.h"

#include <cstdlib>
#include <map>
#include <string>

namespace {

struct ParsedHost {
    std::string scheme;
    std::string host;
    int port;
};

// Mirror of the parse_host logic from api_client.cpp (with the strtol fix applied)
ParsedHost parse_host(const std::string& s,
                      const std::string& default_scheme,
                      int default_port) {
    ParsedHost r{default_scheme, "", default_port};
    std::string rest = s;
    auto scheme_end = rest.find("://");
    if (scheme_end != std::string::npos) {
        r.scheme = rest.substr(0, scheme_end);
        rest = rest.substr(scheme_end + 3);
    }
    auto colon = rest.find(':');
    if (colon != std::string::npos) {
        r.host = rest.substr(0, colon);
        const char* port_start = rest.c_str() + colon + 1;
        char* end = nullptr;
        long parsed = std::strtol(port_start, &end, 10);
        if (end == port_start || parsed < 1 || parsed > 65535)
            r.port = default_port;
        else
            r.port = static_cast<int>(parsed);
    } else {
        r.host = rest;
    }
    if (r.host.empty()) r.host = "localhost";
    return r;
}

} // namespace

// ---------------------------------------------------------------------------
// parse_host edge cases
// ---------------------------------------------------------------------------

TEST_CASE("parse_host basic cases") {
    auto r = parse_host("example.com:8080", "http", 443);
    CHECK(r.scheme == "http");
    CHECK(r.host == "example.com");
    CHECK(r.port == 8080);
}

TEST_CASE("parse_host with scheme") {
    auto r = parse_host("https://api.example.com:443", "http", 80);
    CHECK(r.scheme == "https");
    CHECK(r.host == "api.example.com");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host without port uses default") {
    auto r = parse_host("example.com", "https", 443);
    CHECK(r.host == "example.com");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host empty string returns localhost") {
    auto r = parse_host("", "http", 11434);
    CHECK(r.host == "localhost");
    CHECK(r.port == 11434);
}

TEST_CASE("parse_host invalid port falls back to default") {
    auto r = parse_host("host:abc", "http", 443);
    CHECK(r.host == "host");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host overflow port falls back to default") {
    auto r = parse_host("host:99999", "http", 443);
    CHECK(r.host == "host");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host zero port falls back to default") {
    auto r = parse_host("host:0", "http", 443);
    CHECK(r.host == "host");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host negative port falls back to default") {
    auto r = parse_host("host:-1", "http", 443);
    CHECK(r.host == "host");
    CHECK(r.port == 443);
}

TEST_CASE("parse_host port 65535 is valid") {
    auto r = parse_host("host:65535", "http", 443);
    CHECK(r.port == 65535);
}

TEST_CASE("parse_host port 65536 overflows to default") {
    auto r = parse_host("host:65536", "http", 443);
    CHECK(r.port == 443);
}

TEST_CASE("provider routing sends hosted models through OpenRouter") {
    CHECK(arbiter::provider_for("ollama/llama3.2").name == "ollama");
    CHECK(arbiter::provider_for("openrouter/openai/gpt-5.2").name == "openrouter");
    CHECK(arbiter::provider_for("openai/gpt-5.2").name == "openrouter");
    CHECK(arbiter::provider_for("anthropic/claude-sonnet-4.5").name == "openrouter");
    CHECK(arbiter::provider_for("claude-sonnet-4-6").name == "openrouter");
}

TEST_CASE("strip_model_prefix normalizes OpenRouter and Ollama model ids") {
    CHECK(arbiter::strip_model_prefix("ollama/llama3.2") == "llama3.2");
    CHECK(arbiter::strip_model_prefix("openrouter/openai/gpt-5.2") == "openai/gpt-5.2");
    CHECK(arbiter::strip_model_prefix("openai/gpt-5.2") == "openai/gpt-5.2");
    CHECK(arbiter::strip_model_prefix("gemini/gemini-3.1-flash-lite") ==
          "google/gemini-3.1-flash-lite");
    CHECK(arbiter::strip_model_prefix("claude-sonnet-4-6") ==
          "anthropic/claude-sonnet-4.6");
    CHECK(arbiter::strip_model_prefix("claude-opus-4-7-fast") ==
          "anthropic/claude-opus-4.7-fast");
    CHECK(arbiter::strip_model_prefix("claude-haiku-4-5-20251001") ==
          "anthropic/claude-haiku-4.5-20251001");
    CHECK(arbiter::strip_model_prefix("anthropic/claude-sonnet-5") ==
          "anthropic/claude-sonnet-5");
}

// ---------------------------------------------------------------------------
// Vision input — multipart body builder shapes
// ---------------------------------------------------------------------------
//
// These tests verify each provider's body builder produces the multipart
// content shape the provider's API actually expects.  They don't touch the
// network — just JSON-out.  A failure here means an upstream provider would
// 400 the request before any model saw it.

namespace {

using namespace arbiter;

// Build a user message containing one text part followed by one image part.
// The image is a 1×1 PNG inlined as base64 (the smallest valid PNG that
// round-trips through every provider's image-input gate).
ApiRequest make_request_with_text_and_image() {
    ApiRequest req;
    req.model       = "claude-sonnet-4-6";
    req.max_tokens  = 256;
    req.temperature = 0.2;

    Message m;
    m.role = "user";

    ContentPart text;
    text.kind = ContentPart::TEXT;
    text.text = "What's in this image?";
    m.parts.push_back(text);

    ContentPart img;
    img.kind       = ContentPart::IMAGE;
    img.media_type = "image/png";
    img.image_data =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk"
        "+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
    m.parts.push_back(img);

    req.messages.push_back(m);
    return req;
}

ApiRequest make_request_with_image_url() {
    ApiRequest req;
    req.model       = "claude-sonnet-4-6";
    req.max_tokens  = 256;
    req.temperature = 0.2;

    Message m;
    m.role = "user";

    ContentPart text;
    text.kind = ContentPart::TEXT;
    text.text = "Describe this.";
    m.parts.push_back(text);

    ContentPart img;
    img.kind       = ContentPart::IMAGE;
    img.media_type = "image/jpeg";
    img.image_url  = "https://example.com/cat.jpg";
    m.parts.push_back(img);

    req.messages.push_back(m);
    return req;
}

}  // namespace

TEST_CASE("anthropic body emits inline base64 image as a content block") {
    auto req = make_request_with_text_and_image();
    auto body = ApiClient::build_body_anthropic(req, /*streaming=*/false);

    // Must contain the multipart structure for the message — content array
    // with both a text block and an image block.
    CHECK(body.find("\"content\"") != std::string::npos);
    CHECK(body.find("\"type\":\"text\"") != std::string::npos);
    CHECK(body.find("\"type\":\"image\"") != std::string::npos);
    CHECK(body.find("\"source\"") != std::string::npos);
    CHECK(body.find("\"type\":\"base64\"") != std::string::npos);
    CHECK(body.find("\"media_type\":\"image/png\"") != std::string::npos);
    CHECK(body.find("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQ") != std::string::npos);
}

TEST_CASE("anthropic body emits hosted-URL image as a url source") {
    auto req = make_request_with_image_url();
    auto body = ApiClient::build_body_anthropic(req, /*streaming=*/false);

    CHECK(body.find("\"type\":\"image\"") != std::string::npos);
    CHECK(body.find("\"type\":\"url\"") != std::string::npos);
    CHECK(body.find("\"url\":\"https://example.com/cat.jpg\"") !=
          std::string::npos);
    // No base64 media_type / data fields when the URL form is used.
    CHECK(body.find("\"data\":\"") == std::string::npos);
}

TEST_CASE("anthropic body puts cache_control on the tail message's last block") {
    auto req = make_request_with_text_and_image();
    auto body = ApiClient::build_body_anthropic(req, /*streaming=*/false);

    // The image is the second (and last) part of the tail message; cache_control
    // must land on it and only on it.  No system prompt here, so exactly one
    // marker should appear in the body.  And it must come after the leading
    // text content — proving it's not attached to the first block.
    auto first  = body.find("\"cache_control\"");
    auto second = body.find("\"cache_control\"", first + 1);
    REQUIRE(first  != std::string::npos);
    CHECK  (second == std::string::npos);

    auto leading_text = body.find("What's in this image?");
    REQUIRE(leading_text != std::string::npos);
    CHECK(first > leading_text);
}

TEST_CASE("openai body emits inline base64 as a data: URL") {
    auto req = make_request_with_text_and_image();
    req.model = "openai/gpt-4o";

    Provider prov;
    prov.name   = "openai";
    prov.format = Provider::FORMAT_OPENAI_CHAT;

    auto body = ApiClient::build_body_openai(prov, req, /*streaming=*/false);

    CHECK(body.find("\"type\":\"image_url\"") != std::string::npos);
    CHECK(body.find("\"image_url\"") != std::string::npos);
    // Inline images travel as data: URLs on the OpenAI path.
    CHECK(body.find("\"url\":\"data:image/png;base64,iVBORw0KGgo") !=
          std::string::npos);
    CHECK(body.find("\"type\":\"text\"") != std::string::npos);
}

TEST_CASE("openrouter body keeps canonical hosted model slug") {
    ApiRequest req;
    req.model      = "openrouter/openai/gpt-5.2";
    req.max_tokens = 256;
    Message m;
    m.role = "user";
    m.content = "hello";
    req.messages.push_back(m);

    Provider prov;
    prov.name = "openrouter";
    prov.format = Provider::FORMAT_OPENAI_CHAT;

    auto body = ApiClient::build_body_openai(prov, req, /*streaming=*/true);
    CHECK(body.find("\"model\":\"openai/gpt-5.2\"") != std::string::npos);
    CHECK(body.find("\"stream\":true") != std::string::npos);
    CHECK(body.find("\"stream_options\"") == std::string::npos);
}

TEST_CASE("openai body emits hosted-URL image directly") {
    auto req = make_request_with_image_url();
    req.model = "openai/gpt-4o";

    Provider prov;
    prov.name   = "openai";
    prov.format = Provider::FORMAT_OPENAI_CHAT;

    auto body = ApiClient::build_body_openai(prov, req, /*streaming=*/false);

    CHECK(body.find("\"url\":\"https://example.com/cat.jpg\"") !=
          std::string::npos);
    // No data: URL when the source is a hosted URL.
    CHECK(body.find("data:image/jpeg;base64") == std::string::npos);
}

TEST_CASE("gemini body emits inline base64 under inlineData") {
    auto req = make_request_with_text_and_image();
    req.model = "gemini/gemini-2.5-flash";

    auto body = ApiClient::build_body_gemini(req);

    CHECK(body.find("\"contents\"") != std::string::npos);
    CHECK(body.find("\"parts\"") != std::string::npos);
    CHECK(body.find("\"inlineData\"") != std::string::npos);
    CHECK(body.find("\"mimeType\":\"image/png\"") != std::string::npos);
    CHECK(body.find("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQ") != std::string::npos);
}

TEST_CASE("gemini 2.5 body enables thinkingConfig.includeThoughts") {
    ApiRequest req;
    req.model = "gemini/gemini-2.5-flash";
    req.max_tokens = 256;
    Message m;
    m.role = "user";
    m.content = "hello";
    req.messages.push_back(m);

    auto body = ApiClient::build_body_gemini(req);
    CHECK(body.find("\"thinkingConfig\"") != std::string::npos);
    CHECK(body.find("\"includeThoughts\":true") != std::string::npos);
    // Non-Lite Flash should not force a thinkingBudget.
    CHECK(body.find("\"thinkingBudget\"") == std::string::npos);
}

TEST_CASE("gemini flash-lite body sets thinkingBudget so thoughts enable") {
    ApiRequest req;
    req.model = "gemini/gemini-2.5-flash-lite";
    req.max_tokens = 256;
    Message m;
    m.role = "user";
    m.content = "hello";
    req.messages.push_back(m);

    auto body = ApiClient::build_body_gemini(req);
    CHECK(body.find("\"includeThoughts\":true") != std::string::npos);
    CHECK(body.find("\"thinkingBudget\":1024") != std::string::npos);
}

TEST_CASE("gemini 1.5 body omits thinkingConfig") {
    ApiRequest req;
    req.model = "gemini/gemini-1.5-flash";
    req.max_tokens = 256;
    Message m;
    m.role = "user";
    m.content = "hello";
    req.messages.push_back(m);

    auto body = ApiClient::build_body_gemini(req);
    CHECK(body.find("\"thinkingConfig\"") == std::string::npos);
}

TEST_CASE("gemini body emits hosted-URL image under fileData") {
    auto req = make_request_with_image_url();
    req.model = "gemini/gemini-2.5-flash";

    auto body = ApiClient::build_body_gemini(req);

    CHECK(body.find("\"fileData\"") != std::string::npos);
    CHECK(body.find("\"mimeType\":\"image/jpeg\"") != std::string::npos);
    CHECK(body.find("\"fileUri\":\"https://example.com/cat.jpg\"") !=
          std::string::npos);
    CHECK(body.find("\"inlineData\"") == std::string::npos);
}

TEST_CASE("text-only message still emits string content (legacy path)") {
    ApiRequest req;
    req.model      = "claude-sonnet-4-6";
    req.max_tokens = 256;
    Message m;
    m.role    = "user";
    m.content = "hello there";
    req.messages.push_back(m);

    auto body = ApiClient::build_body_anthropic(req, /*streaming=*/false);
    // Tail message in Anthropic format always becomes a block array because
    // cache_control needs block-form content.  But the block carries the
    // legacy text exactly.
    CHECK(body.find("\"text\":\"hello there\"") != std::string::npos);
    CHECK(body.find("\"type\":\"text\"") != std::string::npos);

    Provider prov;
    prov.name   = "openai";
    prov.format = Provider::FORMAT_OPENAI_CHAT;
    auto obody = ApiClient::build_body_openai(prov, req, false);
    // OpenAI path keeps text-only messages as plain string content.
    CHECK(obody.find("\"content\":\"hello there\"") != std::string::npos);

    auto gbody = ApiClient::build_body_gemini(req);
    // Gemini wraps even text-only into a {text} part — verify the wrap.
    CHECK(gbody.find("\"text\":\"hello there\"") != std::string::npos);
}

TEST_CASE("CancelToken request_cancel is independent of ApiClient::cancel()") {
    using arbiter::ApiClient;
    using arbiter::CancelToken;
    using arbiter::RequestCancelScope;

    ApiClient client({});
    auto token_a = std::make_shared<CancelToken>();
    auto token_b = std::make_shared<CancelToken>();

    {
        RequestCancelScope scope(client, token_a);
        client.cancel(*token_a);
        CHECK(token_a->is_cancelled());
        CHECK_FALSE(token_b->is_cancelled());
    }

    {
        RequestCancelScope scope(client, token_b);
        CHECK_FALSE(token_b->is_cancelled());
        client.cancel(*token_b);
        CHECK(token_b->is_cancelled());
        // Previously-cancelled token stays cancelled; scoped cancel of B
        // must not resurrect or clear A.
        CHECK(token_a->is_cancelled());
    }
}

TEST_CASE("CancelToken::cancel_flag polls same state as is_cancelled") {
    using arbiter::CancelToken;

    auto token = std::make_shared<CancelToken>();
    CHECK_FALSE(token->is_cancelled());
    CHECK_FALSE(token->cancel_flag()->load());

    token->request_cancel();
    CHECK(token->is_cancelled());
    CHECK(token->cancel_flag()->load());
}

TEST_CASE("per-request CancelToken does not promote to hard_cancelled") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::CancelToken;
    using arbiter::RequestCancelScope;

    // Unset so complete()/stream() reach ConnLease.  ARBITER_OFFLINE
    // returns before the lease, which is the path that used to promote
    // a per-request token cancel into hard_cancelled_ (#327 / #323).
    const char* prev = std::getenv("ARBITER_OFFLINE");
    ::unsetenv("ARBITER_OFFLINE");

    ApiClient client({});
    auto token = std::make_shared<CancelToken>();
    token->request_cancel();
    ApiRequest req;
    req.model = "claude-haiku-4-5-20251001";
    req.messages = {{"user", "hi"}};
    {
        RequestCancelScope scope(client, token);
        // Token is already cancelled, so ConnLease aborts before taking
        // a slot.  That abort must not latch the shared client's kill-switch.
        auto resp = client.complete(req);
        CHECK_FALSE(resp.ok);
        CHECK(resp.error_type == "cancelled");
        auto streamed = client.stream(req, [](const std::string&) {});
        CHECK_FALSE(streamed.ok);
        CHECK(streamed.error_type == "cancelled");
    }
    CHECK_FALSE(client.hard_cancelled());

    // A later turn on the same client must still reach the provider
    // short-circuit, not a sticky cancel.
    ::setenv("ARBITER_OFFLINE", "1", 1);
    auto after = client.complete(req);
    CHECK_FALSE(after.ok);
    CHECK(after.error_type == "authentication_error");
    auto after_stream = client.stream(req, [](const std::string&) {});
    CHECK_FALSE(after_stream.ok);
    CHECK(after_stream.error_type == "authentication_error");
    CHECK_FALSE(client.hard_cancelled());

    if (prev) ::setenv("ARBITER_OFFLINE", prev, 1);
    else ::unsetenv("ARBITER_OFFLINE");
}

TEST_CASE("preflight failure on a token-cancelled lease still latches hard_cancelled") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::ApiResponse;
    using arbiter::CancelToken;
    using arbiter::RequestCancelScope;

    const char* prev = std::getenv("ARBITER_OFFLINE");
    ::unsetenv("ARBITER_OFFLINE");

    // Entry checks preflight once before the lease.  The second call is
    // the lease-abort recheck: kill-switch must still stick even though
    // the lease itself failed only because the token was cancelled.
    // Both complete() and stream() have their own lease site.
    auto check_one = [](bool streaming) {
        ApiClient client({});
        int calls = 0;
        client.set_preflight([&] { return calls++ == 0; });

        auto token = std::make_shared<CancelToken>();
        token->request_cancel();
        {
            RequestCancelScope scope(client, token);
            ApiRequest req;
            req.model = "claude-haiku-4-5-20251001";
            req.messages = {{"user", "hi"}};
            ApiResponse resp = streaming
                ? client.stream(req, [](const std::string&) {})
                : client.complete(req);
            CHECK_FALSE(resp.ok);
            CHECK(resp.error_type == "cancelled");
        }
        CHECK(calls >= 2);
        CHECK(client.hard_cancelled());
    };
    check_one(false);
    check_one(true);

    if (prev) ::setenv("ARBITER_OFFLINE", prev, 1);
    else ::unsetenv("ARBITER_OFFLINE");
}

TEST_CASE("ApiClient::cancel hard-cancel survives stream/complete entry clear") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;

    ApiClient client({});
    client.cancel();
    CHECK(client.hard_cancelled());

    ApiRequest req;
    req.model = "claude-haiku-4-5-20251001";
    req.messages = {{"user", "hi"}};

    // stream()/complete() clear the ephemeral cancelled_ bit at entry but
    // must still refuse provider I/O while hard_cancelled_ is set.
    auto streamed = client.stream(req, [](const std::string&) {});
    CHECK_FALSE(streamed.ok);
    CHECK(streamed.error_type == "cancelled");
    CHECK(client.hard_cancelled());

    auto completed = client.complete(req);
    CHECK_FALSE(completed.ok);
    CHECK(completed.error_type == "cancelled");
    CHECK(client.hard_cancelled());

    client.clear_hard_cancel();
    CHECK_FALSE(client.hard_cancelled());
}

TEST_CASE("current_request_cancel_token tracks RequestCancelScope nesting") {
    using arbiter::ApiClient;
    using arbiter::CancelToken;
    using arbiter::RequestCancelScope;
    using arbiter::current_request_cancel_token;

    ApiClient client({});
    CHECK(current_request_cancel_token() == nullptr);

    auto outer = std::make_shared<CancelToken>();
    auto inner = std::make_shared<CancelToken>();
    {
        RequestCancelScope scope_outer(client, outer);
        CHECK(current_request_cancel_token() == outer);
        {
            RequestCancelScope scope_inner(client, inner);
            CHECK(current_request_cancel_token() == inner);
        }
        CHECK(current_request_cancel_token() == outer);
    }
    CHECK(current_request_cancel_token() == nullptr);
}

TEST_CASE("ARBITER_OFFLINE short-circuits complete/stream without touching the wire") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::Message;

    const char* prev = std::getenv("ARBITER_OFFLINE");
    ::setenv("ARBITER_OFFLINE", "1", 1);

    std::map<std::string, std::string> keys{
        {"openrouter", "sk-live-looking-but-offline"},
    };
    ApiClient client(std::move(keys));
    ApiRequest req;
    req.model = "openrouter/openai/gpt-4o-mini";
    req.messages.push_back(Message{"user", "ping"});

    auto completed = client.complete(req);
    CHECK_FALSE(completed.ok);
    CHECK(completed.error_type == "authentication_error");
    CHECK(completed.error.find("Authentication header") != std::string::npos);
    CHECK(completed.error.find("no network") != std::string::npos);

    auto streamed = client.stream(req, [](const std::string&) {});
    CHECK_FALSE(streamed.ok);
    CHECK(streamed.error.find("Authentication header") != std::string::npos);

    if (prev) ::setenv("ARBITER_OFFLINE", prev, 1);
    else ::unsetenv("ARBITER_OFFLINE");
}

TEST_CASE("harness dummy key short-circuits without ARBITER_OFFLINE") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::Message;
    using arbiter::provider_for;

    const char* prev = std::getenv("ARBITER_OFFLINE");
    ::unsetenv("ARBITER_OFFLINE");

    std::map<std::string, std::string> keys{
        {"openrouter", "dummy-key-no-network"},
    };
    ApiClient client(std::move(keys));
    const auto& prov = provider_for("openrouter/openai/gpt-4o-mini");
    CHECK(client.should_skip_network(prov));

    ApiRequest req;
    req.model = "openrouter/openai/gpt-4o-mini";
    req.messages.push_back(Message{"user", "ping"});
    auto resp = client.complete(req);
    CHECK_FALSE(resp.ok);
    CHECK(resp.error.find("Authentication header") != std::string::npos);

    if (prev) ::setenv("ARBITER_OFFLINE", prev, 1);
}

TEST_CASE("build_body_openai serializes native tools, assistant tool_calls, and tool results") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::Message;
    using arbiter::ToolCall;
    using arbiter::ToolDefinition;
    using arbiter::json_parse;
    using arbiter::provider_for;

    ApiRequest req;
    req.model = "openrouter/openai/gpt-4o-mini";
    req.tools = {
        ToolDefinition{
            "read_file",
            "Read a file from the workspace",
            R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})",
        },
    };
    req.tool_choice = "auto";

    Message u;
    u.role = "user";
    u.content = "read README.md";

    Message a;
    a.role = "assistant";
    a.tool_calls = {ToolCall{"call_1", "read_file", R"({"path":"README.md"})"}};

    Message tr;
    tr.role = "tool";
    tr.tool_call_id = "call_1";
    tr.tool_name = "read_file";
    tr.content = "# Arbiter";

    req.messages = {u, a, tr};

    const auto& prov = provider_for(req.model);
    auto root = json_parse(ApiClient::build_body_openai(prov, req, /*streaming=*/false));
    REQUIRE(root);
    CHECK(root->get_string("tool_choice") == "auto");

    auto tools = root->get("tools");
    REQUIRE(tools);
    REQUIRE(tools->is_array());
    REQUIRE(tools->as_array().size() == 1);
    auto t0 = tools->as_array()[0];
    CHECK(t0->get_string("type") == "function");
    auto fn = t0->get("function");
    REQUIRE(fn);
    CHECK(fn->get_string("name") == "read_file");
    CHECK(fn->get_string("description") == "Read a file from the workspace");
    CHECK(fn->get("parameters")->get_string("type") == "object");

    auto msgs = root->get("messages");
    REQUIRE(msgs);
    REQUIRE(msgs->as_array().size() == 3);
    auto asst = msgs->as_array()[1];
    CHECK(asst->get_string("role") == "assistant");
    CHECK(asst->get("content")->is_null());
    auto tcs = asst->get("tool_calls");
    REQUIRE(tcs);
    REQUIRE(tcs->as_array().size() == 1);
    CHECK(tcs->as_array()[0]->get_string("id") == "call_1");
    CHECK(tcs->as_array()[0]->get("function")->get_string("name") == "read_file");
    CHECK(tcs->as_array()[0]->get("function")->get_string("arguments") == R"({"path":"README.md"})");

    auto tmsg = msgs->as_array()[2];
    CHECK(tmsg->get_string("role") == "tool");
    CHECK(tmsg->get_string("tool_call_id") == "call_1");
    CHECK(tmsg->get_string("content") == "# Arbiter");
}

TEST_CASE("parse_body_openai and parse_sse_stream decode native OpenAI tool_calls") {
    using arbiter::ApiClient;
    using arbiter::Provider;

    const std::string body = R"({
        "model": "openai/gpt-4o-mini",
        "choices": [{
            "finish_reason": "tool_calls",
            "message": {
                "role": "assistant",
                "content": null,
                "tool_calls": [{
                    "id": "call_abc",
                    "type": "function",
                    "function": {"name": "exec", "arguments": "{\"command\":\"ls\"}"}
                }]
            }
        }],
        "usage": {"prompt_tokens": 10, "completion_tokens": 7}
    })";
    auto resp = ApiClient::parse_body_openai(body);
    REQUIRE(resp.ok);
    CHECK(resp.had_tool_calls);
    REQUIRE(resp.tool_calls.size() == 1);
    CHECK(resp.tool_calls[0].id == "call_abc");
    CHECK(resp.tool_calls[0].name == "exec");
    CHECK(resp.tool_calls[0].arguments == R"({"command":"ls"})");

    // Streaming fragmented arguments across two concurrent tool_calls slots.
    const std::string sse =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Checking...\"},\"finish_reason\":null}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_0\",\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"list_files\",\"arguments\":\"{}\"}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    std::string streamed;
    auto sresp = ApiClient::parse_sse_stream(
        Provider::FORMAT_OPENAI_CHAT, sse,
        [&](const std::string& d) { streamed += d; });
    REQUIRE(sresp.ok);
    CHECK(streamed == "Checking...");
    CHECK(sresp.content == "Checking...");
    CHECK(sresp.stop_reason == "tool_calls");
    CHECK(sresp.had_tool_calls);
    REQUIRE(sresp.tool_calls.size() == 2);
    CHECK(sresp.tool_calls[0].id == "call_0");
    CHECK(sresp.tool_calls[0].name == "read_file");
    CHECK(sresp.tool_calls[0].arguments == R"({"path":"a.txt"})");
    CHECK(sresp.tool_calls[1].id == "call_1");
    CHECK(sresp.tool_calls[1].name == "list_files");
    CHECK(sresp.tool_calls[1].arguments == "{}");
}

TEST_CASE("Anthropic body, response, and SSE stream support native tool_use and tool_result") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::Message;
    using arbiter::Provider;
    using arbiter::ToolCall;
    using arbiter::ToolDefinition;
    using arbiter::json_parse;

    ApiRequest req;
    req.model = "claude-sonnet-4-6";
    req.tools = {ToolDefinition{"read_file", "Read a file", R"({"type":"object","properties":{"path":{"type":"string"}}})"}};
    req.tool_choice = "required";

    Message u; u.role = "user"; u.content = "inspect";
    Message a; a.role = "assistant";
    a.tool_calls = {
        ToolCall{"toolu_1", "read_file", R"({"path":"a"})"},
        ToolCall{"toolu_2", "read_file", R"({"path":"b"})"},
    };
    Message r1; r1.role = "tool"; r1.tool_call_id = "toolu_1"; r1.content = "alpha";
    Message r2; r2.role = "tool"; r2.tool_call_id = "toolu_2"; r2.content = "ERR: missing"; r2.tool_is_error = true;
    req.messages = {u, a, r1, r2};

    auto root = json_parse(ApiClient::build_body_anthropic(req, /*streaming=*/false));
    REQUIRE(root);
    CHECK(root->get("tool_choice")->get_string("type") == "any");
    CHECK(root->get("tools")->as_array()[0]->get_string("name") == "read_file");

    // Consecutive tool results must merge into a single Anthropic "user" message.
    auto msgs = root->get("messages")->as_array();
    REQUIRE(msgs.size() == 3);
    CHECK(msgs[1]->get_string("role") == "assistant");
    CHECK(msgs[1]->get("content")->as_array().size() == 2);
    CHECK(msgs[1]->get("content")->as_array()[0]->get_string("type") == "tool_use");
    CHECK(msgs[2]->get_string("role") == "user");
    auto res_blocks = msgs[2]->get("content")->as_array();
    REQUIRE(res_blocks.size() == 2);
    CHECK(res_blocks[0]->get_string("type") == "tool_result");
    CHECK(res_blocks[0]->get_string("tool_use_id") == "toolu_1");
    CHECK(res_blocks[1]->get_bool("is_error") == true);

    const std::string body = R"({
        "content": [
            {"type": "text", "text": "Reading now."},
            {"type": "tool_use", "id": "toolu_9", "name": "read_file", "input": {"path": "x.cpp"}}
        ],
        "stop_reason": "tool_use",
        "usage": {"input_tokens": 5, "output_tokens": 4}
    })";
    auto parsed = ApiClient::parse_body_anthropic(body);
    REQUIRE(parsed.ok);
    CHECK(parsed.content == "Reading now.");
    REQUIRE(parsed.tool_calls.size() == 1);
    CHECK(parsed.tool_calls[0].id == "toolu_9");
    CHECK(parsed.tool_calls[0].name == "read_file");
    CHECK(json_parse(parsed.tool_calls[0].arguments)->get_string("path") == "x.cpp");

    const std::string sse =
        "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_s\",\"name\":\"exec\",\"input\":{}}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"command\\\":\"}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"\\\"pwd\\\"}\"}}\n\n"
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":9}}\n\n";
    auto sresp = ApiClient::parse_sse_stream(Provider::FORMAT_ANTHROPIC, sse);
    REQUIRE(sresp.ok);
    REQUIRE(sresp.tool_calls.size() == 1);
    CHECK(sresp.tool_calls[0].id == "toolu_s");
    CHECK(sresp.tool_calls[0].name == "exec");
    CHECK(sresp.tool_calls[0].arguments == R"({"command":"pwd"})");
}

TEST_CASE("Gemini body, response, and SSE stream support native functionCall and functionResponse") {
    using arbiter::ApiClient;
    using arbiter::ApiRequest;
    using arbiter::Message;
    using arbiter::Provider;
    using arbiter::ToolCall;
    using arbiter::ToolDefinition;
    using arbiter::json_parse;

    ApiRequest req;
    req.model = "gemini-2.5-flash";
    req.tools = {ToolDefinition{"read_file", "Read a file", R"({"type":"object","properties":{"path":{"type":"string"}}})"}};
    Message u; u.role = "user"; u.content = "read";
    Message a; a.role = "assistant"; a.tool_calls = {ToolCall{"g0", "read_file", R"({"path":"f.txt"})"}};
    Message r; r.role = "tool"; r.tool_call_id = "g0"; r.tool_name = "read_file"; r.content = "hello";
    req.messages = {u, a, r};

    auto root = json_parse(ApiClient::build_body_gemini(req));
    REQUIRE(root);
    auto decls = root->get("tools")->as_array()[0]->get("functionDeclarations")->as_array();
    REQUIRE(decls.size() == 1);
    CHECK(decls[0]->get_string("name") == "read_file");
    auto contents = root->get("contents")->as_array();
    REQUIRE(contents.size() == 3);
    CHECK(contents[1]->get("parts")->as_array()[0]->get("functionCall")->get_string("name") == "read_file");
    CHECK(contents[2]->get("parts")->as_array()[0]->get("functionResponse")->get_string("name") == "read_file");

    const std::string body = R"({
        "candidates": [{
            "finishReason": "STOP",
            "content": {
                "role": "model",
                "parts": [{"functionCall": {"name": "read_file", "args": {"path": "f.txt"}}}]
            }
        }]
    })";
    auto parsed = ApiClient::parse_body_gemini(body);
    REQUIRE(parsed.ok);
    REQUIRE(parsed.tool_calls.size() == 1);
    CHECK(parsed.tool_calls[0].name == "read_file");
    CHECK(json_parse(parsed.tool_calls[0].arguments)->get_string("path") == "f.txt");

    const std::string sse =
        "data: {\"candidates\":[{\"finishReason\":\"STOP\",\"content\":{\"role\":\"model\","
        "\"parts\":[{\"functionCall\":{\"name\":\"read_file\",\"args\":{\"path\":\"f.txt\"}}}]}}]}\n\n";
    auto sresp = ApiClient::parse_sse_stream(Provider::FORMAT_GEMINI, sse);
    REQUIRE(sresp.ok);
    REQUIRE(sresp.tool_calls.size() == 1);
    CHECK(sresp.tool_calls[0].name == "read_file");
}

