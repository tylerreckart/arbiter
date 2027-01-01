#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "core/agent_spec.h"
#include "core/builtin_tools.h"
#include "core/cli_runner.h"
#include "core/jit_synthesizer.h"
#include "core/runtime.h"
#include "core/tool_registry.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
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

    // Built-in read-only tools are concurrent-safe; mutating tools are not.
    CHECK(reg.is_concurrent_safe(ToolCall{"1", "read_file", R"({"path":"a"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"2", "list_files", R"({})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"3", "fetch_url", R"({"url":"https://example.com"})"}));
    CHECK(reg.is_concurrent_safe(ToolCall{"4", "web_search", R"({"query":"x"})"}));
    CHECK_FALSE(reg.is_concurrent_safe(ToolCall{"5", "write_file", R"({"path":"a","content":"b"})"}));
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

    std::mutex mu;
    std::condition_variable cv;
    int active_reads = 0;
    int max_concurrent_reads = 0;
    int wave1_arrived = 0;
    int wave2_arrived = 0;
    bool mut_ran_alone = false;
    bool wave2_started_after_mut = false;
    std::atomic<bool> mut_finished{false};

    reg.register_tool(
        ToolDefinition{"par_read", "parallel read", R"({"type":"object"})"},
        [&](const JsonValue& args, const ToolContext&) -> ToolResult {
            const int wave = args.get_int("wave", 1);
            const std::string tag = args.get_string("tag");
            {
                std::unique_lock<std::mutex> lk(mu);
                ++active_reads;
                if (active_reads > max_concurrent_reads) {
                    max_concurrent_reads = active_reads;
                }
                if (wave == 1) {
                    ++wave1_arrived;
                    cv.notify_all();
                    cv.wait_for(lk, std::chrono::seconds(2),
                                [&] { return wave1_arrived >= 2; });
                } else {
                    if (mut_finished.load(std::memory_order_acquire)) {
                        wave2_started_after_mut = true;
                    }
                    ++wave2_arrived;
                    cv.notify_all();
                    cv.wait_for(lk, std::chrono::seconds(2),
                                [&] { return wave2_arrived >= 2; });
                }
            }
            // Deliberately let the first item finish slightly later to verify
            // history & ToolEnd events preserve call order rather than completion order.
            if (tag == "r0") {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            {
                std::lock_guard<std::mutex> lk(mu);
                --active_reads;
            }
            return {true, "out:" + tag, {}};
        },
        ToolOptions{true, {}});

    reg.register_tool(
        ToolDefinition{"mut_barrier", "mutating barrier", R"({"type":"object"})"},
        [&](const JsonValue&, const ToolContext&) -> ToolResult {
            {
                std::lock_guard<std::mutex> lk(mu);
                mut_ran_alone = (active_reads == 0 && wave1_arrived == 2 && wave2_arrived == 0);
            }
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


