#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "context_compaction.h"
#include "json.h"
#include "model_context.h"

#include <string>
#include <vector>

using namespace arbiter;

static std::vector<Message> make_history(size_t n) {
    std::vector<Message> h;
    h.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (i % 2 == 0)
            h.push_back(Message{"user", "user-" + std::to_string(i)});
        else
            h.push_back(Message{"assistant", "asst-" + std::to_string(i)});
    }
    return h;
}

TEST_CASE("build_model_messages: empty summary returns full history") {
    auto hist = make_history(4);
    CompactionState st;
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 4);
    CHECK(view[0].content == "user-0");
    CHECK(view[3].content == "asst-3");
}

TEST_CASE("build_model_messages: covered_until without summary does not drop") {
    auto hist = make_history(6);
    CompactionState st;
    st.covered_until = 4;  // corrupt / partial JSON — no summary
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 6);
    CHECK(view[0].content == "user-0");
    CHECK(view[5].content == "asst-5");
}

TEST_CASE("build_model_messages: summary envelope + recent tail") {
    auto hist = make_history(6);
    CompactionState st;
    st.summary = "We decided to use SQLite.";
    st.covered_until = 4;
    st.generation = 1;

    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 4);  // envelope user+asst + 2 tail msgs
    CHECK(view[0].role == "user");
    CHECK(view[0].content.find("[CONVERSATION SUMMARY]") != std::string::npos);
    CHECK(view[0].content.find("SQLite") != std::string::npos);
    CHECK(view[0].content.find("[END SUMMARY]") != std::string::npos);
    CHECK(view[1].role == "assistant");
    CHECK(view[1].content.find("Understood") != std::string::npos);
    CHECK(view[2].content == "user-4");
    CHECK(view[3].content == "asst-5");
}

TEST_CASE("build_model_messages: inconsistent covered_until clears summary") {
    auto hist = make_history(2);
    CompactionState st;
    st.summary = "stale";
    st.covered_until = 99;
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 2);
    CHECK(view[0].content == "user-0");
    CHECK(view[0].content.find("SUMMARY") == std::string::npos);
}

TEST_CASE("compute_cut_index keeps last N and snaps to user turn") {
    auto hist = make_history(20);  // user,asst,... alternating, starts at user
    CHECK(compute_cut_index(hist, 16) == 4);
    CHECK(hist[4].role == "user");

    // Cut that would land on assistant: walk back to prior user.
    // keep=15 → raw cut=5 (assistant); snap to 4 (user).
    CHECK(compute_cut_index(hist, 15) == 4);
    CHECK(hist[compute_cut_index(hist, 15)].role == "user");
}

TEST_CASE("compute_cut_index skips TOOL RESULTS as start of kept tail") {
    std::vector<Message> hist = {
        {"user", "start"},
        {"assistant", "ok"},
        {"user", "[TOOL RESULTS]\nfoo"},
        {"assistant", "done"},
        {"user", "next"},
        {"assistant", "y"},
    };
    // keep=3 → raw cut=3 (assistant). Walk back: index 2 is TOOL RESULTS
    // (skip), index 0 is real user.
    CHECK(compute_cut_index(hist, 3) == 0);
}

TEST_CASE("compute_cut_index refuses unsafe cut when no user start exists") {
    // Only tool-result "user" frames after the opener — keep window that
    // would start mid-chain must not return a raw assistant/tool cut.
    std::vector<Message> hist = {
        {"assistant", "orphan-start"},
        {"user", "[TOOL RESULTS]\na"},
        {"assistant", "mid"},
        {"user", "[TOOL RESULTS]\nb"},
        {"assistant", "end"},
    };
    CHECK(compute_cut_index(hist, 2) == 0);
}

TEST_CASE("remap without boundary prefixes full hydrated history") {
    // Legacy blob / boundary fell off replay cap.
    auto hist = make_history(4);
    CompactionState st;
    st.summary = "older context beyond replay cap";
    st.covered_until = 99;
    st.generation = 2;
    remap_compaction_onto_history(st, hist, /*keep=*/16);
    CHECK(st.summary == "older context beyond replay cap");
    CHECK(st.covered_until == 0);
    CHECK(st.generation == 2);
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 6);  // summary pair + 4
    CHECK(view[0].content.find("older context") != std::string::npos);
    CHECK(view[2].content == "user-0");
}

TEST_CASE("remap with unique boundary restores cut") {
    auto hist = make_history(40);
    CompactionState st;
    st.summary = "prior compacted context";
    st.covered_until = 99;
    st.generation = 1;
    st.boundary_role = "user";
    st.boundary_content = "user-4";
    remap_compaction_onto_history(st, hist, /*keep=*/16);
    CHECK(st.covered_until == 4);
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 38);
    CHECK(view[2].content == "user-4");
}

TEST_CASE("remap with boundary_db_id prefers id over content") {
    auto hist = make_history(10);
    // Duplicate content at index 2 and 6.
    hist[2].content = "same";
    hist[6].content = "same";
    hist[2].role = "user";
    hist[6].role = "user";
    std::vector<int64_t> ids = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
    CompactionState st;
    st.summary = "s";
    st.boundary_role = "user";
    st.boundary_content = "same";
    st.boundary_db_id = 16;  // index 6
    remap_compaction_onto_history(st, hist, /*keep=*/4, &ids);
    CHECK(st.covered_until == 6);
}

TEST_CASE("find_compaction_boundary refuses ambiguous content matches") {
    std::vector<Message> hist = {
        {"user", "yes"},
        {"assistant", "ok"},
        {"user", "yes"},
        {"assistant", "ok2"},
    };
    CompactionState st;
    st.boundary_role = "user";
    st.boundary_content = "yes";
    CHECK(find_compaction_boundary(hist, st) == kCompactionBoundaryNpos);
}

TEST_CASE("remap with missing boundary falls back to full-tail prefix") {
    auto hist = make_history(40);
    CompactionState st;
    st.summary = "prior compacted context";
    st.covered_until = 4;
    st.generation = 1;
    st.boundary_role = "user";
    st.boundary_content = "user-gone";
    remap_compaction_onto_history(st, hist, /*keep=*/16);
    CHECK(st.covered_until == 0);
}

TEST_CASE("resolve_boundary_db_id unique / ambiguous / none") {
    std::vector<std::string> roles = {"user", "assistant", "user", "assistant"};
    std::vector<std::string> contents = {"a", "b", "a", "c"};
    std::vector<int64_t> ids = {1, 2, 3, 4};
    CompactionState st;
    st.boundary_role = "user";
    st.boundary_content = "a";
    auto amb = resolve_boundary_db_id(roles, contents, ids, st);
    CHECK(amb.status == BoundaryResolve::Status::Ambiguous);
    st.boundary_role = "assistant";
    st.boundary_content = "c";
    auto ok = resolve_boundary_db_id(roles, contents, ids, st);
    CHECK(ok.status == BoundaryResolve::Status::Unique);
    CHECK(ok.id == 4);
    st.boundary_content = "unique-nope";
    auto miss = resolve_boundary_db_id(roles, contents, ids, st);
    CHECK(miss.status == BoundaryResolve::Status::None);
}

TEST_CASE("strip_compaction_preambles removes todos and QUERY wrapper") {
    const std::string raw =
        "[OPEN TODOS]\n1. x\n[END OPEN TODOS]\n\n"
        "status\n\nQUERY: real user text";
    CHECK(strip_compaction_preambles(raw) == "real user text");
    CHECK(boundary_content_matches("real user text",
                                   compaction_boundary_content(
                                       strip_compaction_preambles(raw))));
}

TEST_CASE("strip_compaction_preambles keeps user-embedded QUERY delimiter") {
    // Index wrap uses the first "\n\nQUERY: ".  rfind would keep only
    // "docs" and fail to match the raw DB row on remap.
    const std::string raw =
        "AGENTS: none loaded\n"
        "\n"
        "QUERY: see\n\nQUERY: docs";
    CHECK(strip_compaction_preambles(raw) == "see\n\nQUERY: docs");
    CHECK(boundary_content_matches("see\n\nQUERY: docs",
                                   compaction_boundary_content(
                                       strip_compaction_preambles(raw))));
}

TEST_CASE("strip_compaction_preambles keeps user text that starts with '['") {
    const std::string raw =
        "[KNOWN PITFALLS — your prior lessons]\n"
        "  - [sig] body with a blank line\n"
        "\n"
        "still in the lesson (#1)\n"
        "[END KNOWN PITFALLS]\n"
        "\n"
        "[NOTE]\n"
        "\n"
        "actual question";
    CHECK(strip_compaction_preambles(raw) == "[NOTE]\n\nactual question");
    CHECK(boundary_content_matches("[NOTE]\n\nactual question",
                                   compaction_boundary_content(
                                       strip_compaction_preambles(raw))));
}

TEST_CASE("strip_compaction_preambles drops specialist INTENT envelope only") {
    const std::string raw =
        "[INTENT] kind=implement conf=0.80 source=heuristic\n"
        "GOAL: ship it\n"
        "\n"
        "[NOTE]\n"
        "\n"
        "keep this";
    CHECK(strip_compaction_preambles(raw) == "[NOTE]\n\nkeep this");
}

TEST_CASE("remap unique boundary survives user-embedded QUERY") {
    auto hist = make_history(8);
    hist[4].role = "user";
    hist[4].content = "see\n\nQUERY: docs";
    CompactionState st;
    st.summary = "prior";
    st.covered_until = 99;
    st.generation = 1;
    st.boundary_role = "user";
    st.boundary_content = compaction_boundary_content(
        strip_compaction_preambles(
            "AGENTS: none loaded\n\nQUERY: see\n\nQUERY: docs"));
    remap_compaction_onto_history(st, hist, /*keep=*/16);
    CHECK(st.covered_until == 4);
}

TEST_CASE("remap_compaction_onto_history clears empty summary") {
    auto hist = make_history(20);
    CompactionState st;
    st.covered_until = 10;
    remap_compaction_onto_history(st, hist, 16);
    CHECK(st.summary.empty());
    CHECK(st.covered_until == 0);
}

TEST_CASE("compaction JSON round-trip includes boundary") {
    CompactionState st;
    st.summary = "hello";
    st.covered_until = 8;
    st.generation = 2;
    st.boundary_role = "user";
    st.boundary_content = "keep-from-here";
    auto j = compaction_to_json(st);
    auto back = compaction_from_json(j.get());
    CHECK(back.boundary_role == "user");
    CHECK(back.boundary_content == "keep-from-here");
    CHECK(back.covered_until == 8);
}

TEST_CASE("should_auto_compact: threshold") {
    CompactionConfig cfg;
    cfg.threshold_pct = 75;
    cfg.keep_messages = 16;
    cfg.enabled = true;

    // Bare claude-sonnet-4-6 aliases OpenRouter 4.6 (1M window): 750k = 75%.
    CHECK(should_auto_compact(cfg, 750'000, "claude-sonnet-4-6",
                              /*history_len=*/40, /*chars=*/1000));
    CHECK_FALSE(should_auto_compact(cfg, 100'000, "claude-sonnet-4-6",
                                     40, 1000));
    CHECK_FALSE(should_auto_compact(cfg, 750'000, "claude-sonnet-4-6",
                                     /*history_len=*/10, 1000));
    // Haiku stays on a 200k window: 150k = 75%.
    CHECK(should_auto_compact(cfg, 150'000, "claude-haiku-4-5",
                              40, 1000));
}

TEST_CASE("should_auto_compact: char budget fallback when window unknown") {
    CompactionConfig cfg;
    cfg.keep_messages = 16;
    cfg.char_budget_fallback = 1000;

    CHECK(should_auto_compact(cfg, /*tokens=*/0, "ollama/llama3",
                              40, /*chars=*/1000));
    CHECK_FALSE(should_auto_compact(cfg, 0, "ollama/llama3",
                                     40, /*chars=*/999));
}

TEST_CASE("resolve_summarize_model prefers advisor") {
    CHECK(resolve_summarize_model("claude-opus-4-7", "claude-sonnet-4-6")
          == "claude-opus-4-7");
    CHECK(resolve_summarize_model("", "claude-sonnet-4-6")
          == "claude-sonnet-4-6");
}

TEST_CASE("run_compaction fail-open leaves state unchanged on empty model") {
    auto hist = make_history(40);
    CompactionState st;
    CompactionConfig cfg;
    cfg.keep_messages = 16;
    ApiClient client({});
    CHECK_FALSE(run_compaction(client, /*model=*/"", hist, st, cfg));
    CHECK(st.summary.empty());
    CHECK(st.covered_until == 0);
    CHECK(st.generation == 0);
}

TEST_CASE("compaction JSON round-trip") {
    CompactionState st;
    st.summary = "hello \"world\"";
    st.covered_until = 12;
    st.generation = 3;
    st.boundary_role = "user";
    st.boundary_content = "boundary-msg";
    auto j = compaction_to_json(st);
    auto back = compaction_from_json(j.get());
    CHECK(back.summary == st.summary);
    CHECK(back.covered_until == st.covered_until);
    CHECK(back.generation == st.generation);
    CHECK(back.boundary_role == st.boundary_role);
    CHECK(back.boundary_content == st.boundary_content);
}

TEST_CASE("session v2 compaction map round-trip shape") {
    auto root = jobj();
    auto& m = root->as_object_mut();
    m["version"] = jnum(2);
    m["index"] = jarr();
    m["agents"] = jobj();

    CompactionState a;
    a.summary = "agent summary";
    a.covered_until = 8;
    a.generation = 1;
    CompactionState idx;
    idx.summary = "index summary";
    idx.covered_until = 4;
    idx.generation = 2;

    auto compaction = jobj();
    compaction->as_object_mut()["index"] = compaction_to_json(idx);
    compaction->as_object_mut()["worker"] = compaction_to_json(a);
    m["compaction"] = compaction;

    const std::string blob = json_serialize(*root);
    auto parsed = json_parse(blob);
    REQUIRE(parsed);
    CHECK(parsed->get_int("version") == 2);
    auto c = parsed->get("compaction");
    REQUIRE(c);
    REQUIRE(c->is_object());
    auto worker = compaction_from_json(c->get("worker").get());
    CHECK(worker.summary == "agent summary");
    CHECK(worker.covered_until == 8);
    auto index = compaction_from_json(c->get("index").get());
    CHECK(index.generation == 2);
}

TEST_CASE("sanitize_compaction_state clears when past history") {
    CompactionState st;
    st.summary = "x";
    st.covered_until = 10;
    st.generation = 1;
    sanitize_compaction_state(st, 5);
    CHECK(st.summary.empty());
    CHECK(st.covered_until == 0);
    CHECK(st.generation == 0);

    CompactionState ok;
    ok.summary = "y";
    ok.covered_until = 5;
    ok.generation = 2;
    sanitize_compaction_state(ok, 5);
    CHECK(ok.summary == "y");
    CHECK(ok.covered_until == 5);
}

TEST_CASE("sanitize_compaction_state clears covered_until without summary") {
    CompactionState st;
    st.covered_until = 4;
    st.generation = 1;
    sanitize_compaction_state(st, 10);
    CHECK(st.summary.empty());
    CHECK(st.covered_until == 0);
    CHECK(st.generation == 0);
}

TEST_CASE("is_tool_results_message detects prefix") {
    CHECK(is_tool_results_message(Message{"user", "[TOOL RESULTS]\nok"}));
    CHECK_FALSE(is_tool_results_message(Message{"user", "hello"}));
    CHECK_FALSE(is_tool_results_message(Message{"assistant", "[TOOL RESULTS]"}));

    // Native v2 tool messages and synthetic attachment carrier user messages.
    Message tool_msg;
    tool_msg.role = "tool";
    tool_msg.tool_call_id = "tc_1";
    tool_msg.tool_name = "read_file";
    tool_msg.content = "file contents";
    CHECK(is_tool_results_message(tool_msg));

    Message att_text;
    att_text.role = "user";
    att_text.content = "Tool attachments:";
    CHECK(is_tool_results_message(att_text));

    Message att_parts;
    att_parts.role = "user";
    att_parts.parts.push_back(ContentPart{ContentPart::TEXT, "Tool attachments:"});
    CHECK(is_tool_results_message(att_parts));
}

TEST_CASE("compute_cut_index allow_mid_turn cuts cleanly on native tool-loop assistant steps") {
    // Simulate a single user turn with 5 assistant(tool_calls) -> tool cycles.
    std::vector<Message> hist;
    hist.push_back(Message{"user", "inspect all five modules"});
    for (int i = 0; i < 5; ++i) {
        Message a;
        a.role = "assistant";
        a.tool_calls.push_back(ToolCall{"tc_" + std::to_string(i), "read_file", "{}"});
        hist.push_back(std::move(a));

        Message t;
        t.role = "tool";
        t.tool_call_id = "tc_" + std::to_string(i);
        t.tool_name = "read_file";
        t.content = "contents " + std::to_string(i);
        hist.push_back(std::move(t));
    }
    // Total = 11 messages: [0]=user, [1]=asst0, [2]=tool0, ..., [9]=asst4, [10]=tool4.

    // Without allow_mid_turn, there is no real user turn in (0, 7] so cut is 0.
    CHECK(compute_cut_index(hist, /*keep_messages=*/4, /*allow_mid_turn=*/false) == 0);

    // With allow_mid_turn, cut lands on an assistant step boundary (never on tool).
    const size_t cut = compute_cut_index(hist, /*keep_messages=*/4, /*allow_mid_turn=*/true);
    REQUIRE(cut > 0);
    REQUIRE(cut < hist.size());
    CHECK(hist[cut].role == "assistant");

    // build_model_messages omits the redundant assistant filler when tail starts
    // with role == "assistant" so providers receive strict user -> assistant alternation.
    CompactionState st;
    st.summary = "Earlier tool steps summarized.";
    st.covered_until = cut;
    st.generation = 1;
    auto view = build_model_messages(hist, st);
    REQUIRE(view.size() == 1 + (hist.size() - cut));
    CHECK(view[0].role == "user");
    CHECK(view[0].content.find("[CONVERSATION SUMMARY]") != std::string::npos);
    CHECK(view[1].role == "assistant");
    CHECK(view[2].role == "tool");

    // Subsequent mid-turn compaction with min_cut = cut advances past the
    // previous cut inside the same tool loop.
    for (int i = 5; i < 8; ++i) {
        Message a;
        a.role = "assistant";
        a.tool_calls.push_back(ToolCall{"tc_" + std::to_string(i), "read_file", "{}"});
        hist.push_back(std::move(a));

        Message t;
        t.role = "tool";
        t.tool_call_id = "tc_" + std::to_string(i);
        t.tool_name = "read_file";
        t.content = "contents " + std::to_string(i);
        hist.push_back(std::move(t));
    }
    const size_t cut2 = compute_cut_index(
        hist, /*keep_messages=*/4, /*allow_mid_turn=*/true, /*min_cut=*/cut);
    CHECK(cut2 > cut);
    CHECK(hist[cut2].role == "assistant");
}

TEST_CASE("model_view_char_count counts thinking, tool_calls, and text parts") {
    Message m;
    m.role = "assistant";
    m.content = "abc";
    m.thinking = "12345";
    m.tool_calls.push_back(ToolCall{"c1", "read_file", R"({"path":"a.txt"})"});
    m.parts.push_back(ContentPart{ContentPart::TEXT, "xyz"});

    const size_t expected = m.content.size() + m.thinking.size() +
                            m.tool_calls[0].name.size() +
                            m.tool_calls[0].arguments.size() + 3;
    CHECK(model_view_char_count({m}) == expected);
}

TEST_CASE("run_compaction includes tool attachment text from parts and skips summary filler cut") {
    std::vector<Message> hist;
    hist.push_back(Message{"user", "[CONVERSATION SUMMARY]\nPrior facts\n[END SUMMARY]"});
    hist.push_back(Message{"assistant", "Understood — continuing from the summary."});
    hist.push_back(Message{"user", "inspect screenshot"});

    Message a0;
    a0.role = "assistant";
    a0.tool_calls.push_back(ToolCall{"tc_0", "browse", "{}"});
    hist.push_back(std::move(a0));

    Message t0;
    t0.role = "tool";
    t0.tool_call_id = "tc_0";
    t0.tool_name = "browse";
    t0.content = "captured screenshot";
    hist.push_back(std::move(t0));

    // Tool attachment message with empty content and authoritative parts body.
    Message att;
    att.role = "user";
    att.parts.push_back(ContentPart{ContentPart::TEXT, "Tool attachments:"});
    att.parts.push_back(ContentPart{ContentPart::TEXT, "Screenshot caption: checkout error 502"});
    ContentPart img;
    img.kind = ContentPart::IMAGE;
    img.image_data = "AAAA";
    img.media_type = "image/png";
    att.parts.push_back(std::move(img));
    hist.push_back(std::move(att));

    for (int i = 1; i <= 3; ++i) {
        Message a;
        a.role = "assistant";
        a.tool_calls.push_back(ToolCall{"tc_" + std::to_string(i), "read_file", "{}"});
        hist.push_back(std::move(a));

        Message t;
        t.role = "tool";
        t.tool_call_id = "tc_" + std::to_string(i);
        t.tool_name = "read_file";
        t.content = "file " + std::to_string(i);
        hist.push_back(std::move(t));
    }

    // Even with a large keep_messages that would otherwise reach index 1,
    // compute_cut_index must never land on the synthetic assistant filler.
    const size_t cut_near_front = compute_cut_index(
        hist, /*keep_messages=*/hist.size() - 2, /*allow_mid_turn=*/true);
    CHECK(cut_near_front != 1);

    std::string observed_summarizer_prompt;
    ApiClient client({});
    client.set_scripted_transport(
        [&](const ApiRequest& req, bool, const StreamCallback*) -> ApiResponse {
            if (!req.messages.empty()) {
                observed_summarizer_prompt = req.messages.front().content;
            }
            ApiResponse r;
            r.ok = true;
            r.content = "Summary preserving checkout error 502.";
            return r;
        });

    CompactionState st;
    CompactionConfig cfg;
    cfg.keep_messages = 4;
    // First compaction cuts at the real user turn (index 2).
    REQUIRE(run_compaction(client, "ollama/test", hist, st, cfg, "", /*allow_mid_turn=*/true));
    CHECK(st.covered_until == 2);

    // Second mid-turn compaction advances past the tool attachment message at index 5
    // and must include its authoritative `parts` text and image marker in the prompt.
    observed_summarizer_prompt.clear();
    REQUIRE(run_compaction(client, "ollama/test", hist, st, cfg, "", /*allow_mid_turn=*/true));
    CHECK(st.covered_until > 5);
    CHECK(observed_summarizer_prompt.find("Screenshot caption: checkout error 502") != std::string::npos);
    CHECK(observed_summarizer_prompt.find("[image attachment]") != std::string::npos);
}

TEST_CASE("context_window helpers match prior sidebar behavior") {
    // Bare hyphenated aliases share the OpenRouter dotted-slug window.
    CHECK(context_window_for_model("claude-sonnet-4-6") == 1'000'000);
    CHECK(context_window_for_model("anthropic/claude-sonnet-4.6") == 1'000'000);
    CHECK(context_window_for_model("claude-haiku-4-5") == 200'000);
    CHECK(context_pct_value(40'000, "claude-sonnet-4-6") == 4);
    CHECK(context_pct_value(40'000, "claude-haiku-4-5") == 20);
    CHECK(context_pct_value(10'000, "ollama/llama3") == -1);
}
