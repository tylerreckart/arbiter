#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "core/agent_spec.h"
#include "core/builtin_tools.h"
#include "core/cli_runner.h"
#include "core/jit_synthesizer.h"
#include "core/runtime.h"
#include "core/session_runtime.h"
#include "core/tool_registry.h"
#include "message_codec.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace arbiter;
using namespace arbiter::core;

namespace {

struct TempWorkspace {
    fs::path path;
    TempWorkspace() {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("arbiter_v2_test_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempWorkspace() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

} // namespace

TEST_CASE("AgentSpec v2 JSON round-trip, fail-closed tools, and clean-break rejection") {
    AgentSpec spec;
    spec.id = "coder";
    spec.description = "Writes and tests code";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.instructions = "Keep edits small.";
    spec.tools = {"read_file", "write_file"};
    spec.routing_examples = {"fix this bug", "write tests"};
    spec.event_types = {"git.*"};
    spec.max_tokens = 2048;
    spec.max_turns = 6;
    spec.temperature = 0.1;

    auto restored = AgentSpec::from_json(spec.to_json());
    CHECK(restored.id == "coder");
    CHECK(restored.description == "Writes and tests code");
    CHECK(restored.model == "openrouter/openai/gpt-4o-mini");
    CHECK(restored.instructions == "Keep edits small.");
    CHECK(restored.tools == std::vector<std::string>{"read_file", "write_file"});
    CHECK(restored.routing_examples == std::vector<std::string>{"fix this bug", "write tests"});
    CHECK(restored.event_types == std::vector<std::string>{"git.*"});
    CHECK(restored.max_tokens == 2048);
    CHECK(restored.max_turns == 6);
    CHECK(restored.temperature == doctest::Approx(0.1));

    // Fail-closed allowlist semantics.
    AgentSpec empty_tools;
    empty_tools.id = "plain";
    CHECK_FALSE(empty_tools.allows_tool("read_file"));
    CHECK(restored.allows_tool("read_file"));
    CHECK_FALSE(restored.allows_tool("exec"));

    AgentSpec wildcard;
    wildcard.id = "all";
    wildcard.tools = {"*"};
    CHECK(wildcard.allows_tool("exec"));

    // Clean-break 2.0: legacy v1 constitution keys throw explicitly.
    CHECK_THROWS_AS(AgentSpec::from_json(R"({"id":"x","rules":["be nice"]})"), std::runtime_error);
    CHECK_THROWS_AS(AgentSpec::from_json(R"({"id":"x","personality":"gruff"})"), std::runtime_error);
    CHECK_THROWS_AS(AgentSpec::from_json(R"({"id":"x","advisor":{"model":"m"}})"), std::runtime_error);
    CHECK_THROWS_AS(AgentSpec::from_json(R"({"version":1,"id":"x"})"), std::runtime_error);
}

TEST_CASE("attenuate_tools prevents JIT child capability escalation") {
    const std::vector<std::string> registered = {
        "read_file", "write_file", "list_files", "exec", "spawn_agent", "spawn_parallel"
    };
    const std::vector<std::string> parent = {"read_file", "list_files", "spawn_agent"};

    // Child asks for exec + write_file + read_file -> only read_file survives.
    auto child = attenuate_tools(parent, {"read_file", "exec", "write_file"}, registered, true);
    CHECK(child == std::vector<std::string>{"read_file"});

    // Empty request inherits parent's tools, stripping spawn tools at max depth.
    auto inherited_leaf = attenuate_tools(parent, {}, registered, /*allow_spawn=*/false);
    CHECK(inherited_leaf == std::vector<std::string>{"read_file", "list_files"});

    // Wildcard parent grants registered tools minus spawn when allow_spawn=false.
    auto from_wild = attenuate_tools({"*"}, {}, registered, /*allow_spawn=*/false);
    CHECK(from_wild == std::vector<std::string>{"read_file", "write_file", "list_files", "exec"});
}

TEST_CASE("ToolRegistry enforces fail-closed allowlists and handles errors safely") {
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"echo", "Echo text", R"({"type":"object","properties":{"text":{"type":"string"}}})"},
        [](const JsonValue& args, const ToolContext&) -> ToolResult {
            return {true, "ECHO:" + args.get_string("text"), {}};
        });
    reg.register_tool(
        ToolDefinition{"boom", "Throws", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult {
            throw std::runtime_error("kaboom");
        });

    CHECK(reg.definitions_for({}).empty());
    REQUIRE(reg.definitions_for({"echo"}).size() == 1);
    CHECK(reg.definitions_for({"echo"})[0].name == "echo");
    REQUIRE(reg.definitions_for({"*"}).size() == 2);
    CHECK(reg.definitions_for({"*"})[0].name == "echo");
    CHECK(reg.definitions_for({"*"})[1].name == "boom");

    ToolContext ctx;
    auto ok = reg.invoke(ToolCall{"c1", "echo", R"({"text":"hi"})"}, {"echo"}, ctx);
    CHECK(ok.ok);
    CHECK(ok.output == "ECHO:hi");

    auto denied = reg.invoke(ToolCall{"c2", "echo", R"({"text":"hi"})"}, {"boom"}, ctx);
    CHECK_FALSE(denied.ok);
    CHECK(denied.output.find("not permitted") != std::string::npos);

    auto bad_json = reg.invoke(ToolCall{"c3", "echo", "{not json"}, {"echo"}, ctx);
    CHECK_FALSE(bad_json.ok);
    CHECK(bad_json.output.find("invalid JSON") != std::string::npos);

    auto threw = reg.invoke(ToolCall{"c4", "boom", "{}"}, {"boom"}, ctx);
    CHECK_FALSE(threw.ok);
    CHECK(threw.output.find("kaboom") != std::string::npos);
}

TEST_CASE("builtin workspace tools confine reads/writes and respect ConfirmFn") {
    TempWorkspace ws;
    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fetch = false;
    cfg.exec_invoker = [](const std::string& cmd) { return "SANDBOX:" + cmd; };
    register_builtin_tools(reg, cfg);

    ToolContext ctx;
    ctx.workspace_root = ws.str();

    // Write + read + line slicing + list_files.
    auto w = reg.invoke(
        ToolCall{"1", "write_file", R"({"path":"sub/hello.txt","content":"line1\nline2\nline3\n"})"},
        {"*"}, ctx);
    CHECK(w.ok);

    auto r = reg.invoke(
        ToolCall{"2", "read_file", R"({"path":"sub/hello.txt","offset":2,"limit":1})"},
        {"*"}, ctx);
    CHECK(r.ok);
    CHECK(r.output.find("line2") != std::string::npos);
    CHECK(r.output.find("line1") == std::string::npos);

    auto l = reg.invoke(ToolCall{"3", "list_files", "{}"}, {"*"}, ctx);
    CHECK(l.ok);
    CHECK(l.output.find("hello.txt") != std::string::npos);

    // Path traversal blocked.
    auto esc = reg.invoke(ToolCall{"4", "read_file", R"({"path":"../outside.txt"})"}, {"*"}, ctx);
    CHECK_FALSE(esc.ok);
    auto abs = reg.invoke(ToolCall{"5", "read_file", R"({"path":"/etc/hosts"})"}, {"*"}, ctx);
    CHECK_FALSE(abs.ok);

    // ConfirmFn blocks write and exec when declined.
    ctx.confirm = [](const ConfirmRequest&) { return false; };
    auto declined_w = reg.invoke(
        ToolCall{"6", "write_file", R"({"path":"nope.txt","content":"x"})"},
        {"*"}, ctx);
    CHECK_FALSE(declined_w.ok);
    CHECK_FALSE(fs::exists(ws.path / "nope.txt"));

    auto declined_e = reg.invoke(ToolCall{"7", "exec", R"({"command":"echo hi"})"}, {"*"}, ctx);
    CHECK_FALSE(declined_e.ok);

    ctx.confirm = [](const ConfirmRequest&) { return true; };
    auto ok_e = reg.invoke(ToolCall{"8", "exec", R"({"command":"echo hi"})"}, {"*"}, ctx);
    CHECK(ok_e.ok);
    CHECK(ok_e.output == "SANDBOX:echo hi");
}

TEST_CASE("builtin host exec tool honors ToolContext::cancel") {
    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fs_read = false;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = true;
    register_builtin_tools(reg, cfg);

    std::atomic<bool> cancel{false};
    ToolContext ctx;
    ctx.cancel = &cancel;

    std::thread stopper([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancel.store(true, std::memory_order_release);
    });

    const auto start = std::chrono::steady_clock::now();
    auto res = reg.invoke(ToolCall{"1", "exec", R"({"command":"sleep 10"})"}, {"exec"}, ctx);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stopper.join();

    CHECK_FALSE(res.ok);
    CHECK(res.output.find("ERR: request cancelled") != std::string::npos);
    CHECK(elapsed < std::chrono::seconds(3));
}

TEST_CASE("CoreRuntime::run_turn executes multi-step native JSON tool loop and streaming") {
    TempWorkspace ws;
    ApiClient client({});
    ToolRegistry reg;
    BuiltinToolsConfig bcfg;
    bcfg.allow_fetch = false;
    bcfg.allow_host_exec = false;
    register_builtin_tools(reg, bcfg);

    int call_num = 0;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool streaming, const StreamCallback* on_delta) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            r.input_tokens = 20;
            r.output_tokens = 10;
            if (call_num == 0) {
                CHECK(req.system_prompt.empty());  // no hidden prompt bloat!
                REQUIRE(req.tools.size() == 2);
                r.tool_calls = {
                    ToolCall{"call_w", "write_file", R"({"path":"note.txt","content":"v2 core works"})"},
                    ToolCall{"call_r", "read_file", R"({"path":"note.txt"})"},
                };
                r.had_tool_calls = true;
            } else {
                // Verify assistant tool_calls + two tool result messages arrived.
                REQUIRE(req.messages.size() == 4);
                CHECK(req.messages[1].role == "assistant");
                CHECK(req.messages[1].tool_calls.size() == 2);
                CHECK(req.messages[2].role == "tool");
                CHECK(req.messages[2].tool_call_id == "call_w");
                CHECK(req.messages[3].role == "tool");
                CHECK(req.messages[3].tool_call_id == "call_r");
                CHECK(req.messages[3].content.find("v2 core works") != std::string::npos);

                r.content = "Verified: v2 core works";
                if (streaming && on_delta && *on_delta) {
                    (*on_delta)("Verified: ");
                    (*on_delta)("v2 core works");
                }
            }
            ++call_num;
            return r;
        });

    JitConfig jcfg;
    jcfg.default_model = "openrouter/openai/gpt-4o-mini";
    CoreRuntime rt(client, std::move(reg), jcfg);

    AgentSpec spec;
    spec.id = "worker";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.tools = {"read_file", "write_file"};

    std::vector<Message> history;
    std::string streamed;
    std::vector<RuntimeEvent::Kind> kinds;
    TurnOptions opts;
    opts.workspace_root = ws.str();
    opts.stream = true;
    opts.on_text_delta = [&](const std::string& d) { streamed += d; };
    opts.on_event = [&](const RuntimeEvent& ev) { kinds.push_back(ev.kind); };

    auto res = rt.run_turn(spec, history, "create and verify note.txt", opts);
    REQUIRE(res.ok);
    CHECK(res.content == "Verified: v2 core works");
    CHECK(streamed == "Verified: v2 core works");
    CHECK(res.turns_used == 2);
    CHECK(res.tool_calls_executed == 2);
    CHECK(res.input_tokens == 40);
    CHECK(res.output_tokens == 20);
    CHECK_FALSE(res.budget_exhausted);
    CHECK(history.size() == 5);  // user, asst(tools), tool, tool, asst(final)
    CHECK(std::find(kinds.begin(), kinds.end(), RuntimeEvent::Kind::ToolStart) != kinds.end());
    CHECK(std::find(kinds.begin(), kinds.end(), RuntimeEvent::Kind::ToolEnd) != kinds.end());
}

TEST_CASE("CoreRuntime::run_turn handles turn budget exhaustion and cancellation") {
    ApiClient client({});
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"ping", "Ping", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "pong", {}}; });

    int calls = 0;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (calls++ == 0) {
                CHECK_FALSE(req.tools.empty());
                r.tool_calls = {ToolCall{"c1", "ping", "{}"}};
            } else {
                // Final synthesis call strips tools so the model finishes cleanly.
                CHECK(req.tools.empty());
                r.content = "Done after budget";
            }
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "capped";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.tools = {"ping"};
    spec.max_turns = 1;

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "loop forever");
    REQUIRE(res.ok);
    CHECK(res.budget_exhausted);
    CHECK(res.content == "Done after budget");
    CHECK(res.turns_used == 2);
    CHECK(res.tool_calls_executed == 1);

    // Pre-cancelled CancelToken aborts immediately without touching transport.
    auto tok = std::make_shared<CancelToken>();
    tok->request_cancel();
    TurnOptions copts;
    copts.cancel = tok;
    int before = calls;
    auto cres = rt.run_turn(spec, hist, "should not run", copts);
    CHECK_FALSE(cres.ok);
    CHECK(cres.error_type == "cancelled");
    CHECK(calls == before);
}

TEST_CASE("JIT spawn_agent and spawn_parallel attenuate capabilities and enforce depth") {
    ApiClient client({});
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"read_file", "Read", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "file-data", {}}; });
    reg.register_tool(
        ToolDefinition{"exec", "Exec", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "ran", {}}; });

    std::mutex mu;
    std::vector<std::vector<std::string>> child_tool_lists;

    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            const std::string& first = req.messages.front().content;
            if (first == "delegate-test") {
                if (req.messages.size() == 1) {
                    // Parent asks child for BOTH read_file AND exec (parent does NOT have exec!).
                    r.tool_calls = {ToolCall{
                        "sp1", "spawn_agent",
                        R"({"task":"subtask-1","tools":["read_file","exec"]})",
                    }};
                } else {
                    r.content = "Parent got: " + req.messages.back().content;
                }
            } else if (first == "subtask-1") {
                std::vector<std::string> names;
                for (const auto& t : req.tools) names.push_back(t.name);
                {
                    std::lock_guard<std::mutex> lk(mu);
                    child_tool_lists.push_back(names);
                }
                r.content = "child-1-ok";
            } else if (first == "parallel-test") {
                if (req.messages.size() == 1) {
                    r.tool_calls = {ToolCall{
                        "sp2", "spawn_parallel",
                        R"({"tasks":[{"task":"p-a","tools":["read_file"]},{"task":"p-b","tools":["read_file"]}]})",
                    }};
                } else {
                    r.content = req.messages.back().content;
                }
            } else {
                r.content = "done:" + first;
            }
            return r;
        });

    JitConfig jcfg;
    jcfg.default_model = "openrouter/openai/gpt-4o-mini";
    jcfg.max_depth = 1;
    CoreRuntime rt(client, std::move(reg), jcfg);

    AgentSpec parent;
    parent.id = "lead";
    parent.model = "openrouter/openai/gpt-4o-mini";
    parent.tools = {"read_file", "spawn_agent", "spawn_parallel"};

    int spawned = 0;
    int torn_down = 0;
    TurnOptions opts;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::AgentSpawned) ++spawned;
        if (ev.kind == RuntimeEvent::Kind::AgentTeardown) ++torn_down;
    };

    auto res = rt.run_ephemeral(parent, "delegate-test", opts);
    REQUIRE(res.ok);
    CHECK(res.content == "Parent got: child-1-ok");
    CHECK(spawned == 2);    // parent + child
    CHECK(torn_down == 2);  // both torn down cleanly
    REQUIRE(child_tool_lists.size() == 1);
    // Child MUST NOT have received "exec" or "spawn_agent" (depth cap = 1).
    CHECK(child_tool_lists[0] == std::vector<std::string>{"read_file"});

    // Parallel fan-out via native spawn_parallel tool.
    auto pres = rt.run_ephemeral(parent, "parallel-test", opts);
    REQUIRE(pres.ok);
    auto arr = json_parse(pres.content);
    REQUIRE(arr);
    REQUIRE(arr->is_array());
    REQUIRE(arr->as_array().size() == 2);
    CHECK(arr->as_array()[0]->get_string("output") == "done:p-a");
    CHECK(arr->as_array()[1]->get_string("output") == "done:p-b");
}

TEST_CASE("CoreRuntime::dispatch routes intents and synthesizes JIT agents with model tiers") {
    ApiClient client({});
    ToolRegistry reg;
    BuiltinToolsConfig bcfg;
    bcfg.allow_fetch = true;
    bcfg.allow_host_exec = true;
    register_builtin_tools(reg, bcfg);

    std::string seen_model;
    std::vector<std::string> seen_tools;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            seen_model = req.model;
            seen_tools.clear();
            for (const auto& t : req.tools) seen_tools.push_back(t.name);
            ApiResponse r;
            r.ok = true;
            r.content = "answered";
            return r;
        });

    JitConfig jcfg;
    jcfg.default_model = "openrouter/openai/gpt-4o-mini";
    jcfg.cheap_model = "openrouter/openai/gpt-4o-mini";
    jcfg.strong_model = "openrouter/anthropic/claude-sonnet-4-6";

    IntentConfig icfg;
    icfg.mode = "heuristic";

    CoreRuntime rt(client, std::move(reg), jcfg, icfg);

    // Mock local embed router returning "research" with high confidence.
    rt.set_embed_router([](const DecisionRequest&) -> DecisionResult {
        DecisionResult d;
        d.ok = true;
        d.choice = "research";
        d.probability = 0.95;
        d.confidence = 0.92;
        d.distribution = {{"research", 0.95}, {"code", 0.05}};
        return d;
    });

    bool saw_intent_event = false;
    TurnOptions opts;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::IntentRouted) saw_intent_event = true;
    };

    // Zero static profiles registered -> pure JIT synthesis for "research".
    auto res = rt.dispatch("research how ONNX quantization works", nullptr, "", opts);
    REQUIRE(res.ok);
    CHECK(saw_intent_event);
    CHECK(res.agent_id == "jit-research");
    // Research JIT worker must NOT receive write_file or exec!
    CHECK(std::find(seen_tools.begin(), seen_tools.end(), "read_file") != seen_tools.end());
    CHECK(std::find(seen_tools.begin(), seen_tools.end(), "fetch_url") != seen_tools.end());
    CHECK(std::find(seen_tools.begin(), seen_tools.end(), "write_file") == seen_tools.end());
    CHECK(std::find(seen_tools.begin(), seen_tools.end(), "exec") == seen_tools.end());

    // Registering a slim v2 profile lets explicit or routed dispatch use it.
    AgentSpec custom;
    custom.id = "reviewer";
    custom.description = "Reviews diffs";
    custom.model = "openrouter/anthropic/claude-sonnet-4-6";
    custom.tools = {"read_file", "list_files"};
    rt.register_profile(custom);

    std::vector<Message> conv;
    auto r2 = rt.dispatch("check this diff", &conv, "reviewer");
    REQUIRE(r2.ok);
    CHECK(r2.agent_id == "reviewer");
    CHECK(seen_model == "openrouter/anthropic/claude-sonnet-4-6");
    CHECK(seen_tools == std::vector<std::string>{"read_file", "list_files"});
    CHECK(conv.size() == 2);
}

TEST_CASE("CoreRuntime::reconcile drives JIT waves with native tools and zero constitutions") {
    TempWorkspace ws;
    ApiClient client({});
    ToolRegistry reg;
    BuiltinToolsConfig bcfg;
    bcfg.allow_fetch = false;
    bcfg.allow_host_exec = false;
    register_builtin_tools(reg, bcfg);

    // Scripted JIT worker uses native write_file tool to satisfy the reconcile clauses.
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (req.messages.size() == 1) {
                r.tool_calls = {ToolCall{
                    "rc_1", "write_file",
                    R"({"path":"hello.txt","content":"reconciled by v2 jit"})",
                }};
            } else {
                r.content = "Created hello.txt";
            }
            return r;
        });

    JitConfig jcfg;
    jcfg.default_model = "openrouter/openai/gpt-4o-mini";
    CoreRuntime rt(client, std::move(reg), jcfg);

    ReconcileSpec spec;
    spec.target_state_json = R"({"hello":"reconciled"})";
    spec.extra_clauses = {
        StateClause{"c_file", "file.exists", "hello.txt", ""},
        StateClause{"c_text", "workspace.mentions", "reconciled", ""},
    };
    spec.workspace.kind = "path";
    spec.workspace.root = ws.str();
    spec.verification.require_tests = false;
    spec.mode = "ensure";
    spec.max_waves = 3;

    int jit_spawns = 0;
    int jit_teardowns = 0;
    TurnOptions opts;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::AgentSpawned) ++jit_spawns;
        if (ev.kind == RuntimeEvent::Kind::AgentTeardown) ++jit_teardowns;
    };

    auto result = rt.reconcile(spec, {}, opts);
    CHECK(result.status == "satisfied");
    CHECK(result.delta.empty());
    CHECK(result.waves == 1);
    CHECK(jit_spawns >= 1);
    CHECK(jit_spawns == jit_teardowns);
    CHECK(fs::exists(ws.path / "hello.txt"));
}

TEST_CASE("CoreRuntime handles disallowed tool calls, error teardown, and difficulty model tiers") {
    ApiClient client({});
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"read_file", "Read", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "ok", {}}; });
    reg.register_tool(
        ToolDefinition{"exec", "Exec", "{}"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "should-not-run", {}}; });

    int step = 0;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            if (req.messages.front().content == "fail-me") {
                r.ok = false;
                r.error = "upstream 500";
                r.error_type = "server_error";
                return r;
            }
            r.ok = true;
            if (step++ == 0) {
                // Model hallucinates a call to a disallowed tool ("exec").
                r.tool_calls = {ToolCall{"bad_1", "exec", "{}"}};
            } else {
                REQUIRE(req.messages.size() == 3);
                CHECK(req.messages[2].role == "tool");
                CHECK(req.messages[2].tool_is_error == true);
                CHECK(req.messages[2].content.find("not permitted") != std::string::npos);
                r.content = "Recovered after denial";
            }
            return r;
        });

    JitConfig jcfg;
    jcfg.default_model = "openrouter/openai/gpt-4o-mini";
    jcfg.cheap_model = "openrouter/openai/gpt-4o-mini";
    jcfg.strong_model = "openrouter/anthropic/claude-sonnet-4-6";
    CoreRuntime rt(client, std::move(reg), jcfg);

    AgentSpec ro;
    ro.id = "ro";
    ro.model = jcfg.default_model;
    ro.tools = {"read_file"};

    std::vector<Message> hist;
    auto res = rt.run_turn(ro, hist, "try exec");
    REQUIRE(res.ok);
    CHECK(res.content == "Recovered after denial");

    // Failed run_ephemeral MUST still emit AgentTeardown with ok=false.
    bool saw_spawn = false;
    bool saw_teardown = false;
    bool teardown_ok = true;
    TurnOptions opts;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::AgentSpawned) saw_spawn = true;
        if (ev.kind == RuntimeEvent::Kind::AgentTeardown) {
            saw_teardown = true;
            teardown_ok = ev.ok;
        }
    };
    auto fres = rt.run_ephemeral(ro, "fail-me", opts);
    CHECK_FALSE(fres.ok);
    CHECK(saw_spawn);
    CHECK(saw_teardown);
    CHECK_FALSE(teardown_ok);

    // Difficulty tier selection in synthesize_for_intent.
    Intent intent;
    intent.kind = "code";
    auto cheap_spec = synthesize_for_intent(intent, jcfg, {"read_file", "write_file"}, 0.2, true);
    auto strong_spec = synthesize_for_intent(intent, jcfg, {"read_file", "write_file"}, 0.9, true);
    CHECK(cheap_spec.model == jcfg.cheap_model);
    CHECK(strong_spec.model == jcfg.strong_model);
}

TEST_CASE("run_oneshot_v2 loads v2 profiles, skips legacy v1 files, and runs native tool loops") {
    TempWorkspace ws;
    fs::path agents_dir = ws.path / "agents";
    fs::create_directories(agents_dir);

    // Valid v2 AgentSpec profile.
    {
        AgentSpec s;
        s.id = "helper";
        s.description = "Workspace helper";
        s.model = "openrouter/openai/gpt-4o-mini";
        s.tools = {"read_file", "write_file"};
        std::ofstream f(agents_dir / "helper.json");
        f << s.to_json();
    }
    // Legacy v1 constitution file -> must be skipped silently without crashing.
    {
        std::ofstream f(agents_dir / "legacy.json");
        f << R"({"id":"legacy","rules":["old rule"],"personality":"verbose"})";
    }

    auto loaded = load_agent_specs_dir(agents_dir.string());
    REQUIRE(loaded.size() == 1);
    CHECK(loaded[0].id == "helper");

    ApiClient client({});
    int step = 0;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool streaming, const StreamCallback* on_delta) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (step++ == 0) {
                CHECK(req.model == "openrouter/anthropic/claude-sonnet-4-6");
                r.tool_calls = {ToolCall{
                    "cli_w", "write_file",
                    R"({"path":"cli_out.txt","content":"from --send v2"})",
                }};
            } else {
                r.content = "Wrote cli_out.txt";
                if (streaming && on_delta && *on_delta) {
                    (*on_delta)("Wrote ");
                    (*on_delta)("cli_out.txt");
                }
            }
            return r;
        });

    OneshotOptions opts;
    opts.agent_id = "helper";
    opts.message = "write cli_out.txt";
    opts.model = "openrouter/anthropic/claude-sonnet-4-6";
    opts.agents_dir = agents_dir.string();
    opts.workspace_root = ws.str();
    opts.allow_fetch = false;
    opts.allow_host_exec = false;
    opts.stream = true;

    std::string streamed;
    auto res = run_oneshot_v2(client, opts, [&](const std::string& d) { streamed += d; });
    REQUIRE(res.ok);
    CHECK(res.agent_id == "helper");
    CHECK(streamed == "Wrote cli_out.txt");
    CHECK(fs::exists(ws.path / "cli_out.txt"));
}

TEST_CASE("ToolRegistry::is_concurrent_safe respects static flags, predicates, and fail-closed defaults") {
    ToolRegistry reg;
    BuiltinToolsConfig bcfg;
    bcfg.allow_fetch = true;
    bcfg.allow_host_exec = true;
    bcfg.search_invoker = [](const std::string&, int) { return std::string("ok"); };
    bcfg.mcp_invoker = [](const std::string&, const std::string&) {
        return std::string("ok");
    };
    register_builtin_tools(reg, bcfg);

    // Built-in read-only tools are concurrent-safe; mutating/stateful tools are not.
    CHECK(reg.is_concurrent_safe(ToolCall{"1", "read_file", R"({"path":"a"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"2", "list_files", R"({})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"2b", "glob", R"({"pattern":"*.cpp"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"2c", "grep", R"({"pattern":"foo"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"3", "fetch_url", R"({"url":"https://example.com"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"4", "web_search", R"({"query":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"5", "write_file", R"({"path":"a","content":"b"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"5b", "edit_file", R"({"path":"a","old_string":"x","new_string":"y"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"5c", "browse", R"({"url":"https://example.com"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"6", "exec", R"({"command":"echo hi"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"7", "mcp_call", R"({"server":"s","tool":"t"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"8", "unknown_tool", R"({})"}));

    // Dynamic predicate tool: safe only for action=="get"; invalid JSON fails closed.
    reg.register_tool(
        ToolDefinition{"kv", "kv store", R"({"type":"object"})"},
        [](const JsonValue&, const ToolContext&) -> ToolResult { return {true, "ok", {}}; },
        ToolOptions{false, [](const JsonValue& args) {
            return args.get_string("action") == "get";
        }});
    CHECK(reg.is_concurrent_safe(ToolCall{"9", "kv", R"({"action":"get"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"10", "kv", R"({"action":"set"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"11", "kv", "not valid json"}));
}

TEST_CASE("CoreRuntime runs contiguous read-only tool calls in parallel and serializes mutating barriers") {
    ToolRegistry reg;

    std::atomic<int> active_reads{0};
    std::atomic<int> max_concurrent_reads{0};
    std::atomic<int> wave1_arrived{0};
    std::atomic<int> wave2_arrived{0};
    std::atomic<bool> mut_ran_alone{false};
    std::atomic<bool> wave2_started_after_mut{false};
    std::atomic<bool> mut_finished{false};

    auto record_max = [&](int cur) {
        int prev = max_concurrent_reads.load(std::memory_order_relaxed);
        while (cur > prev &&
               !max_concurrent_reads.compare_exchange_weak(
                   prev, cur, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        }
    };

    reg.register_tool(
        ToolDefinition{"par_read", "parallel read", R"({"type":"object"})"},
        [&](const JsonValue& args, const ToolContext&) -> ToolResult {
            const int wave = args.get_int("wave", 1);
            const std::string tag = args.get_string("tag");
            const int cur = active_reads.fetch_add(1, std::memory_order_acq_rel) + 1;
            record_max(cur);

            if (wave == 1) {
                wave1_arrived.fetch_add(1, std::memory_order_acq_rel);
                for (int i = 0; i < 400 &&
                                wave1_arrived.load(std::memory_order_acquire) < 2;
                     ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            } else {
                if (mut_finished.load(std::memory_order_acquire)) {
                    wave2_started_after_mut.store(true, std::memory_order_release);
                }
                wave2_arrived.fetch_add(1, std::memory_order_acq_rel);
                for (int i = 0; i < 400 &&
                                wave2_arrived.load(std::memory_order_acquire) < 2;
                     ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }

            // Deliberately let the first item finish slightly later to verify
            // history & ToolEnd events preserve call order rather than completion order.
            if (tag == "r0") {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            active_reads.fetch_sub(1, std::memory_order_acq_rel);
            return {true, "out:" + tag, {}};
        },
        ToolOptions{true, {}});

    reg.register_tool(
        ToolDefinition{"mut_barrier", "mutating barrier", R"({"type":"object"})"},
        [&](const JsonValue&, const ToolContext&) -> ToolResult {
            const bool alone =
                (active_reads.load(std::memory_order_acquire) == 0 &&
                 wave1_arrived.load(std::memory_order_acquire) == 2 &&
                 wave2_arrived.load(std::memory_order_acquire) == 0);
            mut_ran_alone.store(alone, std::memory_order_release);
            mut_finished.store(true, std::memory_order_release);
            return {true, "out:mut", {}};
        });

    ApiClient client({});
    int step = 0;
    std::vector<std::string> seen_tool_ids;
    std::vector<std::string> seen_tool_outputs;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (step++ == 0) {
                r.tool_calls = {
                    ToolCall{"id_0", "par_read", R"({"wave":1,"tag":"r0"})"},
                    ToolCall{"id_1", "par_read", R"({"wave":1,"tag":"r1"})"},
                    ToolCall{"id_2", "mut_barrier", R"({})"},
                    ToolCall{"id_3", "par_read", R"({"wave":2,"tag":"r3"})"},
                    ToolCall{"id_4", "par_read", R"({"wave":2,"tag":"r4"})"},
                };
            } else {
                for (const auto& m : req.messages) {
                    if (m.role == "tool") {
                        seen_tool_ids.push_back(m.tool_call_id);
                        seen_tool_outputs.push_back(m.content);
                    }
                }
                r.content = "all done";
            }
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "par";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.tools = {"par_read", "mut_barrier"};

    std::vector<std::string> event_end_ids;
    TurnOptions opts;
    opts.max_parallel_tools = 4;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::ToolEnd) {
            event_end_ids.push_back(ev.tool_call_id);
        }
    };

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "run mixed wave", opts);
    REQUIRE(res.ok);
    CHECK(res.content == "all done");
    CHECK(res.tool_calls_executed == 5);
    CHECK(max_concurrent_reads >= 2);
    CHECK(mut_ran_alone);
    CHECK(wave2_started_after_mut);
    CHECK(seen_tool_ids == std::vector<std::string>{"id_0", "id_1", "id_2", "id_3", "id_4"});
    CHECK(seen_tool_outputs == std::vector<std::string>{"out:r0", "out:r1", "out:mut", "out:r3", "out:r4"});
    CHECK(event_end_ids == std::vector<std::string>{"id_0", "id_1", "id_2", "id_3", "id_4"});
}

TEST_CASE("CoreRuntime truncates oversized tool output UTF-8 safely with head and tail preserved") {
    ToolRegistry reg;
    // Build a multi-byte UTF-8 payload: head marker + repeated 3-byte chars + tail marker.
    std::string big_output = "HEAD_MARKER:";
    for (int i = 0; i < 400; ++i) {
        big_output += "\xE6\x97\xA5"; // U+65E5 (3 UTF-8 bytes)
    }
    big_output += ":TAIL_MARKER";

    reg.register_tool(
        ToolDefinition{"big_tool", "returns large output", R"({"type":"object"})"},
        [&](const JsonValue&, const ToolContext&) -> ToolResult {
            return {true, big_output, {}};
        },
        ToolOptions{true, {}});

    ApiClient client({});
    int step = 0;
    std::string observed_tool_content;
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (step++ == 0) {
                r.tool_calls = {ToolCall{"big_1", "big_tool", "{}"}};
            } else {
                for (const auto& m : req.messages) {
                    if (m.role == "tool") observed_tool_content = m.content;
                }
                r.content = "seen";
            }
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "trunc";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.tools = {"big_tool"};

    TurnOptions opts;
    opts.max_tool_output_chars = 300;

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "call big_tool", opts);
    REQUIRE(res.ok);
    CHECK(res.tool_outputs_truncated == 1);
    REQUIRE(observed_tool_content.size() <= 300);
    CHECK(observed_tool_content.find("HEAD_MARKER:") == 0);
    CHECK(observed_tool_content.find(":TAIL_MARKER") != std::string::npos);
    CHECK(observed_tool_content.find("...[truncated ") != std::string::npos);

    // Verify valid UTF-8 (no orphaned continuation bytes or truncated multi-byte sequences).
    size_t i = 0;
    bool valid_utf8 = true;
    while (i < observed_tool_content.size()) {
        unsigned char c = static_cast<unsigned char>(observed_tool_content[i]);
        size_t need = 0;
        if ((c & 0x80) == 0x00) need = 1;
        else if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        else { valid_utf8 = false; break; }
        if (i + need > observed_tool_content.size()) { valid_utf8 = false; break; }
        for (size_t j = 1; j < need; ++j) {
            if ((static_cast<unsigned char>(observed_tool_content[i + j]) & 0xC0) != 0x80) {
                valid_utf8 = false;
                break;
            }
        }
        if (!valid_utf8) break;
        i += need;
    }
    CHECK(valid_utf8);
}

TEST_CASE("CoreRuntime compacts mid-turn tool loops when char budget is exceeded") {
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"step_tool", "returns chunk", R"({"type":"object"})"},
        [](const JsonValue& args, const ToolContext&) -> ToolResult {
            const int n = args.get_int("n", 0);
            return {true, "chunk_" + std::to_string(n) + "_" + std::string(180, 'x'), {}};
        },
        ToolOptions{true, {}});

    ApiClient client({});
    int tool_turns = 0;
    int summary_calls = 0;
    bool saw_compacted_view = false;
    bool compacted_view_alternates_cleanly = false;

    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            // Summarizer call from run_compaction: no tools + compaction system prompt.
            if (req.tools.empty() &&
                req.system_prompt.find("compress conversation history") != std::string::npos) {
                ++summary_calls;
                r.content = "- Earlier step_tool chunks collected.\n- Ready to continue.";
                return r;
            }

            if (!req.messages.empty() &&
                req.messages[0].role == "user" &&
                req.messages[0].content.find("[CONVERSATION SUMMARY]") != std::string::npos) {
                saw_compacted_view = true;
                compacted_view_alternates_cleanly =
                    (req.messages.size() >= 3 &&
                     req.messages[1].role == "assistant" &&
                     req.messages[2].role == "tool");
            }

            if (tool_turns < 4) {
                r.input_tokens = 100 + tool_turns * 50;
                r.output_tokens = 10;
                r.tool_calls = {ToolCall{
                    "s_" + std::to_string(tool_turns),
                    "step_tool",
                    R"({"n":)" + std::to_string(tool_turns) + "}",
                }};
                ++tool_turns;
            } else {
                r.input_tokens = 77;
                r.output_tokens = 15;
                r.content = "synthesized after compaction";
            }
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "compactor";
    // Unknown window model so char_budget_fallback triggers deterministically.
    spec.model = "ollama/test-compactor";
    spec.tools = {"step_tool"};
    spec.max_turns = 8;

    CompactionConfig ccfg;
    ccfg.enabled = true;
    ccfg.keep_messages = 4;
    ccfg.char_budget_fallback = 500;

    int compacted_events = 0;
    TurnOptions opts;
    opts.compaction_config = &ccfg;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::ContextCompacted) {
            ++compacted_events;
        }
    };

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "run four steps", opts);
    REQUIRE(res.ok);
    CHECK(res.content == "synthesized after compaction");
    CHECK(summary_calls >= 1);
    CHECK(res.compactions_performed >= 1);
    CHECK(compacted_events == res.compactions_performed);
    CHECK(saw_compacted_view);
    CHECK(compacted_view_alternates_cleanly);
    // last_input_tokens records the final API call (77), not the cumulative sum.
    CHECK(res.last_input_tokens == 77);
    CHECK(res.input_tokens > 77);
    // Raw history was never destructively pruned: user + 4*(asst+tool) + final asst = 10.
    CHECK(hist.size() == 10);
}

TEST_CASE("CoreRuntime mid-turn compaction accounts for newly appended tool output on known-window models") {
    ToolRegistry reg;
    reg.register_tool(
        ToolDefinition{"big_chunk", "returns 40 KiB chunk", R"({"type":"object"})"},
        [](const JsonValue&, const ToolContext&) -> ToolResult {
            return {true, std::string(40 * 1024, 'a'), {}};
        },
        ToolOptions{true, {}});

    ApiClient client({});
    int main_calls = 0;
    int summary_calls = 0;
    bool compacted_before_next_call = false;

    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (req.tools.empty() &&
                req.system_prompt.find("compress conversation history") != std::string::npos) {
                ++summary_calls;
                r.input_tokens = 5'000;
                r.output_tokens = 300;
                r.has_cost = true;
                r.cost_usd = 0.0125;
                r.content = "Compacted large batch.";
                return r;
            }
            const int call = main_calls++;
            if (call == 0) {
                // Report 130k / 200k = 65% (below 75% threshold) for Haiku, then
                // emit 3 parallel 40 KiB tool calls (+120 KiB ~= +30k tokens -> 80%).
                r.input_tokens = 130'000;
                r.output_tokens = 20;
                r.has_cost = true;
                r.cost_usd = 0.05;
                r.tool_calls = {
                    ToolCall{"c0", "big_chunk", "{}"},
                    ToolCall{"c1", "big_chunk", "{}"},
                    ToolCall{"c2", "big_chunk", "{}"},
                };
            } else if (call == 1) {
                // Still need > keep_messages (4) so history has 1 + 1 + 3 = 5 msgs.
                // Compaction MUST already have fired before call 1 was sent.
                compacted_before_next_call =
                    (!req.messages.empty() &&
                     req.messages[0].role == "user" &&
                     req.messages[0].content.find("Compacted large batch.") != std::string::npos);
                r.input_tokens = 20'000;
                r.output_tokens = 10;
                r.has_cost = true;
                r.cost_usd = 0.01;
                r.content = "done";
            }
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "haiku_worker";
    spec.model = "claude-haiku-4-5"; // 200,000-token known context window
    spec.tools = {"big_chunk"};
    spec.max_turns = 5;

    CompactionConfig ccfg;
    ccfg.enabled = true;
    ccfg.threshold_pct = 75;
    ccfg.keep_messages = 4;

    TurnOptions opts;
    opts.compaction_config = &ccfg;

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "fetch 3 big chunks", opts);
    REQUIRE(res.ok);
    CHECK(summary_calls == 1);
    CHECK(res.compactions_performed == 1);
    CHECK(compacted_before_next_call);
    // Cumulative totals include the summarizer call, while last_input_tokens
    // stays tied to the executor's latest prompt.
    CHECK(res.input_tokens == 155'000);
    CHECK(res.output_tokens == 330);
    CHECK(res.has_cost);
    CHECK(res.cost_usd == doctest::Approx(0.0725));
    CHECK(res.last_input_tokens == 20'000);
}

TEST_CASE("CoreRuntime cancellation mid-parallel-wave preserves tool_call to tool_result parity") {
    ToolRegistry reg;
    auto cancel = std::make_shared<CancelToken>();
    std::atomic<bool> mut_invoked{false};

    reg.register_tool(
        ToolDefinition{"par_item", "parallel item", R"({"type":"object"})"},
        [&](const JsonValue& args, const ToolContext&) -> ToolResult {
            const std::string tag = args.get_string("tag");
            if (tag == "cancel_me") {
                cancel->request_cancel();
                return {false, "ERR: cancelled", {}};
            }
            return {true, "ok:" + tag, {}};
        },
        ToolOptions{true, {}});

    reg.register_tool(
        ToolDefinition{"mut_after", "mutating tool after wave", R"({"type":"object"})"},
        [&](const JsonValue&, const ToolContext&) -> ToolResult {
            mut_invoked.store(true, std::memory_order_release);
            return {true, "mutated", {}};
        });

    ApiClient client({});
    client.set_scripted_transport(
        [&](const ApiRequest&, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            r.tool_calls = {
                ToolCall{"id_0", "par_item", R"({"tag":"ok0"})"},
                ToolCall{"id_1", "par_item", R"({"tag":"cancel_me"})"},
                ToolCall{"id_2", "mut_after", R"({})"},
            };
            return r;
        });

    CoreRuntime rt(client, std::move(reg));
    AgentSpec spec;
    spec.id = "cancel_wave";
    spec.model = "openrouter/openai/gpt-4o-mini";
    spec.tools = {"par_item", "mut_after"};

    int starts = 0;
    int ends = 0;
    TurnOptions opts;
    opts.cancel = cancel;
    opts.max_parallel_tools = 2;
    opts.on_event = [&](const RuntimeEvent& ev) {
        if (ev.kind == RuntimeEvent::Kind::ToolStart) ++starts;
        if (ev.kind == RuntimeEvent::Kind::ToolEnd) ++ends;
    };

    std::vector<Message> hist;
    auto res = rt.run_turn(spec, hist, "run and cancel", opts);
    CHECK_FALSE(res.ok);
    CHECK(res.error_type == "cancelled");
    CHECK_FALSE(mut_invoked.load(std::memory_order_acquire));
    CHECK(starts == ends);

    // Every tool_call in the assistant message must have a matching tool reply in history.
    std::vector<std::string> reply_ids;
    for (const auto& m : hist) {
        if (m.role == "tool") reply_ids.push_back(m.tool_call_id);
    }
    CHECK(reply_ids == std::vector<std::string>{"id_0", "id_1", "id_2"});
}

TEST_CASE("SessionRuntime persists mid-turn compaction summary and boundary into durable session state") {
    SessionRuntime session;
    int turn1_calls = 0;
    int summary_calls = 0;
    bool turn2_saw_midturn_summary = false;
    bool in_turn2 = false;

    session.client().set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            ApiResponse r;
            r.ok = true;
            if (req.tools.empty() &&
                req.system_prompt.find("compress conversation history") != std::string::npos) {
                ++summary_calls;
                r.content = "MIDTURN_SUMMARY_PERSISTED";
                return r;
            }
            if (in_turn2) {
                if (!req.messages.empty() &&
                    req.messages[0].role == "user" &&
                    req.messages[0].content.find("MIDTURN_SUMMARY_PERSISTED") != std::string::npos) {
                    turn2_saw_midturn_summary = true;
                }
                r.input_tokens = 14'000;
                r.output_tokens = 10;
                r.content = "turn2 ok";
                return r;
            }
            const int step = turn1_calls++;
            if (step < 7) {
                // Step 6 pushes prompt tokens above 75% of Haiku's 200k window
                // once history has > 16 messages, triggering mid-turn compaction
                // before step 7.
                r.input_tokens = (step == 6) ? 160'000 : 50'000;
                r.output_tokens = 10;
                r.tool_calls = {
                    ToolCall{"p_" + std::to_string(step) + "_a", "ping", "{}"},
                    ToolCall{"p_" + std::to_string(step) + "_b", "ping", "{}"},
                };
            } else {
                r.input_tokens = 12'000;
                r.output_tokens = 15;
                r.content = "turn1 ok";
            }
            return r;
        });

    AgentSpec spec;
    spec.id = "worker";
    spec.model = "claude-haiku-4-5";
    spec.tools = {"ping"};
    spec.max_turns = 12;
    session.create_agent("worker", spec);

    // Seed an existing session with 6 messages and a prior compaction summary
    // covering [0..2) so prefix_len == 2 translation is also exercised.
    {
        auto root = jobj();
        auto& rm = root->as_object_mut();
        rm["version"] = jnum(2);
        rm["index"] = jarr();
        std::vector<Message> seed;
        for (int i = 0; i < 3; ++i) {
            seed.push_back(Message{"user", "prior user " + std::to_string(i)});
            seed.push_back(Message{"assistant", "prior assistant " + std::to_string(i)});
        }
        auto agents_obj = jobj();
        agents_obj->as_object_mut()["worker"] = json_parse(encode_messages_json(seed));
        rm["agents"] = agents_obj;

        CompactionState prior;
        prior.summary = "PRIOR_SUMMARY";
        prior.covered_until = 2;
        prior.generation = 1;
        prior.boundary_role = "user";
        prior.boundary_content = "prior user 1";
        auto comp_obj = jobj();
        comp_obj->as_object_mut()["worker"] = compaction_to_json(prior);
        rm["compaction"] = comp_obj;

        REQUIRE(session.load_session_json("conv1", json_serialize(*root)));
    }

    int checkpoints = 0;
    SessionTurnOptions sopts;
    sopts.enable_intent_routing = false;
    sopts.tools_cfg.allow_fetch = false;
    sopts.tools_cfg.allow_host_exec = false;
    sopts.register_extra_tools = [](ToolRegistry& reg) {
        reg.register_tool(
            ToolDefinition{"ping", "ping", R"({"type":"object"})"},
            [](const JsonValue&, const ToolContext&) -> ToolResult {
                return {true, "pong", {}};
            },
            ToolOptions{true, {}});
    };
    sopts.on_checkpoint = [&]() { ++checkpoints; };

    auto r1 = session.run_turn("conv1", "worker", "run long loop", sopts);
    REQUIRE(r1.ok);
    CHECK(r1.content == "turn1 ok");
    CHECK(summary_calls == 1);
    CHECK(r1.compactions_performed == 1);
    CHECK(checkpoints >= 1);

    // Durable session JSON must contain the mid-turn summary and translated boundary.
    auto saved = json_parse(session.session_to_json("conv1"));
    REQUIRE(saved);
    auto comp_map = saved->get("compaction");
    REQUIRE(comp_map);
    auto wcomp_json = comp_map->get("worker");
    REQUIRE(wcomp_json);
    CompactionState wcomp = compaction_from_json(wcomp_json.get());
    CHECK(wcomp.summary == "MIDTURN_SUMMARY_PERSISTED");
    CHECK(wcomp.generation == 2);
    CHECK(wcomp.covered_until > 2);

    // Verify boundary index matches the actual message in durable history.
    auto worker_msgs_json = saved->get("agents")->get("worker");
    REQUIRE(worker_msgs_json);
    auto durable_msgs = decode_messages_json(json_serialize(*worker_msgs_json));
    REQUIRE(wcomp.covered_until < durable_msgs.size());
    CHECK(durable_msgs[wcomp.covered_until].role == wcomp.boundary_role);

    // Turn 2 must reuse the persisted mid-turn summary immediately on its first request.
    in_turn2 = true;
    auto r2 = session.run_turn("conv1", "worker", "follow up", sopts);
    REQUIRE(r2.ok);
    CHECK(r2.content == "turn2 ok");
    CHECK(turn2_saw_midturn_summary);
}

TEST_CASE("builtin edit_file handles unique, replace_all, safety, confirm, and interceptor") {
    TempWorkspace ws;
    {
        std::ofstream out(ws.path / "code.cpp");
        out << "int alpha = 1;\nint beta = 2;\nint alpha_copy = alpha;\n";
    }
    fs::create_symlink(ws.path / "code.cpp", ws.path / "link.cpp");

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    register_builtin_tools(reg, cfg);

    ToolContext ctx;
    ctx.workspace_root = ws.str();

    // Missing substring fails.
    auto miss = reg.invoke(
        ToolCall{"1", "edit_file",
                 R"({"path":"code.cpp","old_string":"gamma","new_string":"delta"})"},
        {"*"}, ctx);
    CHECK_FALSE(miss.ok);
    CHECK(miss.output.find("did not find") != std::string::npos);

    // Ambiguous match fails when replace_all is false.
    auto ambig = reg.invoke(
        ToolCall{"2", "edit_file",
                 R"({"path":"code.cpp","old_string":"alpha","new_string":"omega"})"},
        {"*"}, ctx);
    CHECK_FALSE(ambig.ok);
    CHECK(ambig.output.find("replace_all") != std::string::npos);

    // Unique match succeeds.
    auto uniq = reg.invoke(
        ToolCall{"3", "edit_file",
                 R"({"path":"code.cpp","old_string":"int beta = 2;","new_string":"int beta = 42;"})"},
        {"*"}, ctx);
    REQUIRE(uniq.ok);
    {
        std::ifstream in(ws.path / "code.cpp");
        std::string body((std::istreambuf_iterator<char>(in)), {});
        CHECK(body.find("int beta = 42;") != std::string::npos);
        CHECK(body.find("int beta = 2;") == std::string::npos);
    }

    // replace_all=true updates every occurrence.
    auto all = reg.invoke(
        ToolCall{"4", "edit_file",
                 R"({"path":"code.cpp","old_string":"alpha","new_string":"omega","replace_all":true})"},
        {"*"}, ctx);
    REQUIRE(all.ok);
    {
        std::ifstream in(ws.path / "code.cpp");
        std::string body((std::istreambuf_iterator<char>(in)), {});
        CHECK(body.find("alpha") == std::string::npos);
        CHECK(body.find("omega_copy = omega;") != std::string::npos);
    }

    // Symlink and traversal are rejected.
    auto sym = reg.invoke(
        ToolCall{"5", "edit_file",
                 R"({"path":"link.cpp","old_string":"omega","new_string":"z","replace_all":true})"},
        {"*"}, ctx);
    CHECK_FALSE(sym.ok);
    CHECK(sym.output.find("symlink") != std::string::npos);

    auto esc = reg.invoke(
        ToolCall{"6", "edit_file",
                 R"({"path":"../outside.cpp","old_string":"a","new_string":"b"})"},
        {"*"}, ctx);
    CHECK_FALSE(esc.ok);

    // ConfirmFn decline leaves file untouched.
    ctx.confirm = [](const ConfirmRequest& req) {
        CHECK(req.action == "write");
        CHECK(req.target == "code.cpp");
        return false;
    };
    auto declined = reg.invoke(
        ToolCall{"7", "edit_file",
                 R"({"path":"code.cpp","old_string":"beta = 42","new_string":"beta = 99"})"},
        {"*"}, ctx);
    CHECK_FALSE(declined.ok);
    CHECK(declined.output.find("declined") != std::string::npos);

    // WriteInterceptor intercepts edited output without touching disk.
    std::string intercepted_path, intercepted_body;
    ToolRegistry ireg;
    BuiltinToolsConfig icfg;
    icfg.allow_fetch = false;
    icfg.allow_host_exec = false;
    icfg.write_interceptor = [&](const std::string& p, const std::string& body) {
        intercepted_path = p;
        intercepted_body = body;
        return "OK: intercepted " + p;
    };
    register_builtin_tools(ireg, icfg);
    ctx.confirm = nullptr;
    auto ires = ireg.invoke(
        ToolCall{"8", "edit_file",
                 R"({"path":"code.cpp","old_string":"beta = 42","new_string":"beta = 77"})"},
        {"*"}, ctx);
    REQUIRE(ires.ok);
    CHECK(intercepted_path == "code.cpp");
    CHECK(intercepted_body.find("beta = 77") != std::string::npos);
}

TEST_CASE("builtin glob and grep tools support patterns, filters, binary skip, and workspace confinement") {
    TempWorkspace ws;
    fs::create_directories(ws.path / "src/core");
    fs::create_directories(ws.path / "include");
    fs::create_directories(ws.path / "build");
    {
        std::ofstream(ws.path / "src/core/runtime.cpp")
            << "int fn_123() { return 1; }\n// Hello World\n";
        std::ofstream(ws.path / "include/runtime.h")
            << "int fn_123();\n// hello world\n";
        std::ofstream(ws.path / "README.md")
            << "Literal [brackets] and fn_999\n";
        std::ofstream(ws.path / "build/ignored.cpp")
            << "int fn_123() { /* ignored build dir */ }\n";
        std::ofstream bin(ws.path / "src/blob.bin", std::ios::binary);
        bin.write("fn_123\0binary_payload", 21);
    }

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    register_builtin_tools(reg, cfg);

    ToolContext ctx;
    ctx.workspace_root = ws.str();

    // glob: basename match skips build/
    auto g1 = reg.invoke(ToolCall{"1", "glob", R"({"pattern":"*.cpp"})"}, {"*"}, ctx);
    REQUIRE(g1.ok);
    CHECK(g1.output == "src/core/runtime.cpp");

    // glob: brace expansion + recursive path
    auto g2 = reg.invoke(ToolCall{"2", "glob", R"({"pattern":"**/*.{h,cpp}"})"}, {"*"}, ctx);
    REQUIRE(g2.ok);
    CHECK(g2.output.find("include/runtime.h") != std::string::npos);
    CHECK(g2.output.find("src/core/runtime.cpp") != std::string::npos);
    CHECK(g2.output.find("ignored.cpp") == std::string::npos);

    // glob: traversal blocked
    auto g_esc = reg.invoke(ToolCall{"3", "glob", R"({"pattern":"*","path":".."})"}, {"*"}, ctx);
    CHECK_FALSE(g_esc.ok);

    // grep: regex match skips binary and ignored dirs
    auto r1 = reg.invoke(ToolCall{"4", "grep", R"({"pattern":"fn_[0-9]+"})"}, {"*"}, ctx);
    REQUIRE(r1.ok);
    CHECK(r1.output.find("src/core/runtime.cpp:1:") != std::string::npos);
    CHECK(r1.output.find("include/runtime.h:1:") != std::string::npos);
    CHECK(r1.output.find("README.md:1:") != std::string::npos);
    CHECK(r1.output.find("blob.bin") == std::string::npos);
    CHECK(r1.output.find("ignored.cpp") == std::string::npos);

    // grep: glob filter restricts to *.h
    auto r2 = reg.invoke(
        ToolCall{"5", "grep", R"({"pattern":"fn_123","glob":"*.h"})"}, {"*"}, ctx);
    REQUIRE(r2.ok);
    CHECK(r2.output.find("include/runtime.h:1:") != std::string::npos);
    CHECK(r2.output.find("runtime.cpp") == std::string::npos);

    // grep: fixed_strings + case_insensitive
    auto r3 = reg.invoke(
        ToolCall{"6", "grep", R"({"pattern":"[BRACKETS]","fixed_strings":true,"case_insensitive":true})"},
        {"*"}, ctx);
    REQUIRE(r3.ok);
    CHECK(r3.output.find("README.md:1:") != std::string::npos);

    // grep: invalid regex surfaces clean ERR
    auto r_bad = reg.invoke(ToolCall{"7", "grep", R"({"pattern":"[unclosed"})"}, {"*"}, ctx);
    CHECK_FALSE(r_bad.ok);
    CHECK(r_bad.output.find("ERR: invalid regex") != std::string::npos);

    // grep: honors ToolContext::cancel
    std::atomic<bool> cancel{true};
    ctx.cancel = &cancel;
    auto r_cancel = reg.invoke(ToolCall{"8", "grep", R"({"pattern":"fn_123"})"}, {"*"}, ctx);
    CHECK_FALSE(r_cancel.ok);
    CHECK(r_cancel.output.find("cancelled") != std::string::npos);
}

TEST_CASE("builtin browse tool composes Playwright MCP navigate+snapshot and enforces SSRF") {
    std::vector<std::pair<std::string, std::string>> calls;
    bool fail_nav = false;

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fs_read = false;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    cfg.mcp_invoker = [&](const std::string& kind, const std::string& args) {
        calls.push_back({kind, args});
        if (args.find("browser_navigate") != std::string::npos) {
            if (fail_nav) return std::string("ERR: timeout navigating");
            return std::string("Navigated");
        }
        if (args.find("browser_snapshot") != std::string::npos) {
            return std::string("- heading: Example Domain\n");
        }
        return std::string("ERR: unexpected");
    };
    register_builtin_tools(reg, cfg);

    ToolContext ctx;

    // Non-HTTP and SSRF targets blocked without invoking MCP.
    auto bad_scheme = reg.invoke(
        ToolCall{"1", "browse", R"({"url":"file:///etc/passwd"})"}, {"*"}, ctx);
    CHECK_FALSE(bad_scheme.ok);
    auto ssrf_loopback = reg.invoke(
        ToolCall{"2", "browse", R"({"url":"http://127.0.0.1:8080/admin"})"}, {"*"}, ctx);
    CHECK_FALSE(ssrf_loopback.ok);
    CHECK(ssrf_loopback.output.find("SSRF") != std::string::npos);
    auto ssrf_meta = reg.invoke(
        ToolCall{"3", "browse", R"({"url":"http://metadata.google.internal/"})"}, {"*"}, ctx);
    CHECK_FALSE(ssrf_meta.ok);
    CHECK(calls.empty());

    // Happy path navigates with properly JSON-escaped URL then snapshots.
    auto ok = reg.invoke(
        ToolCall{"4", "browse", R"({"url":"https://example.com/a?q=\"hi\"\\x"})"}, {"*"}, ctx);
    REQUIRE(ok.ok);
    CHECK(ok.output.find("Example Domain") != std::string::npos);
    REQUIRE(calls.size() == 2);
    CHECK(calls[0].first == "call");
    CHECK(calls[0].second.find("playwright browser_navigate ") == 0);
    CHECK(calls[0].second.find(R"(\"hi\")") != std::string::npos);
    CHECK(calls[1].second == "playwright browser_snapshot");

    // Navigate failure short-circuits before snapshot.
    calls.clear();
    fail_nav = true;
    auto err = reg.invoke(
        ToolCall{"5", "browse", R"({"url":"https://example.com/"})"}, {"*"}, ctx);
    CHECK_FALSE(err.ok);
    CHECK(err.output.find("ERR: timeout") != std::string::npos);
    CHECK(calls.size() == 1);
}

TEST_CASE("builtin grep linear regex resists catastrophic backtracking") {
    TempWorkspace ws;
    // 5000 'a's followed by '!' would hang a backtracking engine on `(a+)+$`.
    {
        std::ofstream out(ws.path / "adversarial.txt");
        out << std::string(5000, 'a') << "!\n";
        out << "word_boundary_test foo123 bar\n";
    }

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    register_builtin_tools(reg, cfg);

    ToolContext ctx;
    ctx.workspace_root = ws.path.string();

    auto t0 = std::chrono::steady_clock::now();
    auto redos = reg.invoke(
        ToolCall{"1", "grep", R"({"pattern":"(a+)+$"})"}, {"*"}, ctx);
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(redos.ok);
    CHECK(redos.output == "(no matches)");
    CHECK(elapsed_ms < 1000);

    // Anchors, word boundaries, alternation, and bounded repetition work cleanly.
    auto wb = reg.invoke(
        ToolCall{"2", "grep", R"({"pattern":"\\bfoo[0-9]{2,4}\\b"})"}, {"*"}, ctx);
    REQUIRE(wb.ok);
    CHECK(wb.output.find("adversarial.txt:2:") != std::string::npos);

    // Backreferences and lookarounds are cleanly rejected.
    auto backref = reg.invoke(
        ToolCall{"3", "grep", R"({"pattern":"(a)\\1"})"}, {"*"}, ctx);
    CHECK_FALSE(backref.ok);
    CHECK(backref.output.find("ERR: invalid regex") != std::string::npos);

    // Hex escapes work both outside and inside [...], while unsupported escapes error.
    {
        std::ofstream out(ws.path / "hex.txt");
        out << "ABC\nxyz\n";
    }
    auto hex_out = reg.invoke(
        ToolCall{"4", "grep", R"({"pattern":"\\x41[\\x42-\\x43]","path":"hex.txt"})"}, {"*"}, ctx);
    REQUIRE(hex_out.ok);
    CHECK(hex_out.output.find("hex.txt:1:ABC") != std::string::npos);

    auto bad_esc = reg.invoke(
        ToolCall{"5", "grep", R"({"pattern":"\\u0041","path":"hex.txt"})"}, {"*"}, ctx);
    CHECK_FALSE(bad_esc.ok);
    CHECK(bad_esc.output.find("ERR: invalid regex") != std::string::npos);

    auto bad_cls_esc = reg.invoke(
        ToolCall{"6", "grep", R"({"pattern":"[\\u0041]","path":"hex.txt"})"}, {"*"}, ctx);
    CHECK_FALSE(bad_cls_esc.ok);
    CHECK(bad_cls_esc.output.find("ERR: invalid regex") != std::string::npos);
}

TEST_CASE("builtin edit_file caps expanded size and guards concurrent/post-confirm edits") {
    TempWorkspace ws;
    // 1) Expanded size check rejects replace_all blowup before allocating > 10 MiB.
    {
        std::ofstream out(ws.path / "expand.txt", std::ios::binary);
        out << std::string(4096, 'a');
    }

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    register_builtin_tools(reg, cfg);

    ToolContext ctx;
    ctx.workspace_root = ws.path.string();

    // 4096 * 4096 = 16 MiB > 10 MiB write cap.
    std::string big_new(4096, 'b');
    auto blowup = reg.invoke(
        ToolCall{"1", "edit_file",
                 std::string(R"({"path":"expand.txt","old_string":"a","new_string":")") +
                     big_new + R"(","replace_all":true})"},
        {"*"}, ctx);
    CHECK_FALSE(blowup.ok);
    CHECK(blowup.output.find("10 MiB") != std::string::npos);

    // 2) File modified on disk during confirmation is rejected instead of clobbered.
    {
        std::ofstream out(ws.path / "shared.txt", std::ios::binary);
        out << "line1\nline2\n";
    }
    ToolContext confirm_ctx = ctx;
    confirm_ctx.confirm = [&](const ConfirmRequest&) {
        // Simulate external user edit while approval dialog is open.
        std::ofstream out(ws.path / "shared.txt", std::ios::binary);
        out << "line1\nuser_edit\n";
        return true;
    };
    auto stale = reg.invoke(
        ToolCall{"2", "edit_file",
                 R"({"path":"shared.txt","old_string":"line1","new_string":"agent_edit"})"},
        {"*"}, confirm_ctx);
    CHECK_FALSE(stale.ok);
    CHECK(stale.output.find("changed on disk") != std::string::npos);
    {
        std::ifstream in(ws.path / "shared.txt");
        std::string content((std::istreambuf_iterator<char>(in)), {});
        CHECK(content == "line1\nuser_edit\n");
    }

    // 3) Parallel edits to different lines of the same file serialize cleanly.
    {
        std::ofstream out(ws.path / "parallel.txt", std::ios::binary);
        out << "alpha=1\nbeta=2\n";
    }
    ToolResult res_a, res_b;
    std::thread ta([&]() {
        res_a = reg.invoke(
            ToolCall{"3a", "edit_file",
                     R"({"path":"parallel.txt","old_string":"alpha=1","new_string":"alpha=10"})"},
            {"*"}, ctx);
    });
    std::thread tb([&]() {
        res_b = reg.invoke(
            ToolCall{"3b", "edit_file",
                     R"({"path":"parallel.txt","old_string":"beta=2","new_string":"beta=20"})"},
            {"*"}, ctx);
    });
    ta.join();
    tb.join();
    REQUIRE(res_a.ok);
    REQUIRE(res_b.ok);
    {
        std::ifstream in(ws.path / "parallel.txt");
        std::string content((std::istreambuf_iterator<char>(in)), {});
        CHECK(content == "alpha=10\nbeta=20\n");
    }
}

TEST_CASE("builtin browse serializes navigate+snapshot and blocks SSRF redirects") {
    std::mutex trace_mu;
    std::vector<std::string> trace;
    bool redirect_to_private = false;

    ToolRegistry reg;
    BuiltinToolsConfig cfg;
    cfg.allow_fs_read = false;
    cfg.allow_fetch = false;
    cfg.allow_host_exec = false;
    cfg.mcp_invoker = [&](const std::string&, const std::string& args) {
        if (args.find("browser_navigate") != std::string::npos) {
            if (args.find("about:blank") != std::string::npos) {
                std::lock_guard<std::mutex> lk(trace_mu);
                trace.push_back("reset");
                return std::string("Navigated to about:blank");
            }
            {
                std::lock_guard<std::mutex> lk(trace_mu);
                trace.push_back("nav:" + args);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (redirect_to_private) {
                return std::string("### Page\n- Page URL: http://127.0.0.1:8080/internal\n");
            }
            return std::string("### Page\n- Page URL: https://93.184.216.34/ok\n");
        }
        if (args.find("browser_snapshot") != std::string::npos) {
            std::lock_guard<std::mutex> lk(trace_mu);
            trace.push_back("snap");
            return std::string("- Page URL: https://93.184.216.34/ok\n- heading: OK\n");
        }
        return std::string("ERR: unexpected");
    };
    register_builtin_tools(reg, cfg);

    ToolContext ctx;

    // Parallel browse calls must keep each navigate immediately paired with its snapshot.
    ToolResult r1, r2;
    std::thread t1([&]() {
        r1 = reg.invoke(
            ToolCall{"1", "browse", R"({"url":"https://93.184.216.34/pageA"})"}, {"*"}, ctx);
    });
    std::thread t2([&]() {
        r2 = reg.invoke(
            ToolCall{"2", "browse", R"({"url":"https://93.184.216.34/pageB"})"}, {"*"}, ctx);
    });
    t1.join();
    t2.join();
    REQUIRE(r1.ok);
    REQUIRE(r2.ok);
    REQUIRE(trace.size() == 4);
    CHECK(trace[0].rfind("nav:", 0) == 0);
    CHECK(trace[1] == "snap");
    CHECK(trace[2].rfind("nav:", 0) == 0);
    CHECK(trace[3] == "snap");

    // Redirect landing on a loopback/private URL is blocked and resets tab to about:blank.
    trace.clear();
    redirect_to_private = true;
    auto redir = reg.invoke(
        ToolCall{"3", "browse", R"({"url":"https://93.184.216.34/redir"})"}, {"*"}, ctx);
    CHECK_FALSE(redir.ok);
    CHECK(redir.output.find("SSRF") != std::string::npos);
    REQUIRE(trace.size() == 2);
    CHECK(trace[0].rfind("nav:", 0) == 0);
    CHECK(trace[1] == "reset");

    // Cancelled waiter exits promptly without waiting for a slow browse on the same session,
    // and separate ToolRegistry sessions do not block each other.
    std::atomic<bool> hold_nav{true};
    std::atomic<bool> entered_nav{false};
    ToolRegistry reg_slow;
    BuiltinToolsConfig cfg_slow;
    cfg_slow.allow_fs_read = false;
    cfg_slow.allow_fetch = false;
    cfg_slow.allow_host_exec = false;
    cfg_slow.mcp_invoker = [&](const std::string&, const std::string& args) {
        if (args.find("browser_navigate") != std::string::npos) {
            entered_nav.store(true, std::memory_order_release);
            while (hold_nav.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return std::string("Navigated");
        }
        return std::string("Snapshot");
    };
    register_builtin_tools(reg_slow, cfg_slow);

    std::thread holder([&]() {
        (void)reg_slow.invoke(
            ToolCall{"h", "browse", R"({"url":"https://93.184.216.34/slow"})"}, {"*"}, ctx);
    });
    while (!entered_nav.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    // Separate session is NOT blocked by reg_slow.
    ToolRegistry reg_other;
    BuiltinToolsConfig cfg_other = cfg_slow;
    cfg_other.mcp_invoker = [](const std::string&, const std::string&) {
        return std::string("FastOK");
    };
    register_builtin_tools(reg_other, cfg_other);
    auto other_res = reg_other.invoke(
        ToolCall{"o", "browse", R"({"url":"https://93.184.216.34/fast"})"}, {"*"}, ctx);
    REQUIRE(other_res.ok);
    CHECK(other_res.output == "FastOK");

    // Waiter on reg_slow cancels cleanly while holder still holds the session lock.
    std::atomic<bool> cancel_waiter{false};
    ToolContext cancel_ctx;
    cancel_ctx.cancel = &cancel_waiter;
    ToolResult waiter_res;
    std::thread waiter([&]() {
        waiter_res = reg_slow.invoke(
            ToolCall{"w", "browse", R"({"url":"https://93.184.216.34/wait"})"}, {"*"}, cancel_ctx);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    cancel_waiter.store(true, std::memory_order_release);
    waiter.join();
    CHECK_FALSE(waiter_res.ok);
    CHECK(waiter_res.output.find("cancelled") != std::string::npos);

    hold_nav.store(false, std::memory_order_release);
    holder.join();
}


