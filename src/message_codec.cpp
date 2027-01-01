#include "message_codec.h"

#include "json.h"

namespace arbiter {

namespace {

std::shared_ptr<JsonValue> tool_trace_to_json(
    const std::vector<ToolTraceEntry>& trace) {
    auto arr = jarr();
    for (const auto& t : trace) {
        auto obj = jobj();
        auto& m = obj->as_object_mut();
        m["id"] = jstr(t.id);
        m["label"] = jstr(t.label);
        m["kind"] = jstr(t.kind);
        m["detail"] = jstr(t.detail);
        m["ok"] = jbool(t.ok);
        m["result_preview"] = jstr(t.result_preview);
        arr->as_array_mut().push_back(obj);
    }
    return arr;
}

std::vector<ToolTraceEntry> tool_trace_from_json(const JsonValue* arr) {
    std::vector<ToolTraceEntry> out;
    if (!arr || !arr->is_array()) return out;
    for (auto& v : arr->as_array()) {
        if (!v || !v->is_object()) continue;
        ToolTraceEntry t;
        t.id = v->get_string("id");
        t.label = v->get_string("label");
        t.kind = v->get_string("kind");
        t.detail = v->get_string("detail");
        t.ok = v->get_bool("ok", true);
        t.result_preview = v->get_string("result_preview");
        out.push_back(std::move(t));
    }
    return out;
}

std::shared_ptr<JsonValue> tool_calls_to_json(
    const std::vector<ToolCall>& calls) {
    auto arr = jarr();
    for (const auto& tc : calls) {
        auto obj = jobj();
        auto& m = obj->as_object_mut();
        m["id"] = jstr(tc.id);
        m["name"] = jstr(tc.name);
        m["arguments"] = jstr(tc.arguments);
        arr->as_array_mut().push_back(obj);
    }
    return arr;
}

std::vector<ToolCall> tool_calls_from_json(const JsonValue* arr) {
    std::vector<ToolCall> out;
    if (!arr || !arr->is_array()) return out;
    for (const auto& v : arr->as_array()) {
        if (!v || !v->is_object()) continue;
        ToolCall tc;
        tc.id = v->get_string("id");
        tc.name = v->get_string("name");
        tc.arguments = v->get_string("arguments");
        if (!tc.name.empty()) out.push_back(std::move(tc));
    }
    return out;
}

} // namespace

std::string encode_messages_json(const std::vector<Message>& msgs) {
    auto arr = jarr();
    for (const auto& m : msgs) {
        auto obj = jobj();
        auto& om = obj->as_object_mut();
        om["role"]    = jstr(m.role);
        om["content"] = jstr(m.content);
        if (!m.thinking.empty()) {
            om["thinking"] = jstr(m.thinking);
        }
        if (!m.tool_calls.empty()) {
            om["tool_calls"] = tool_calls_to_json(m.tool_calls);
        }
        if (!m.tool_call_id.empty()) {
            om["tool_call_id"] = jstr(m.tool_call_id);
        }
        if (!m.tool_name.empty()) {
            om["tool_name"] = jstr(m.tool_name);
        }
        if (m.tool_is_error) {
            om["tool_is_error"] = jbool(true);
        }
        if (!m.tool_trace.empty()) {
            om["tool_trace"] = tool_trace_to_json(m.tool_trace);
        }
        arr->as_array_mut().push_back(obj);
    }
    return json_serialize(*arr);
}

std::vector<Message> decode_messages_json(const std::string& json) {
    std::vector<Message> out;
    if (json.empty()) return out;
    try {
        auto root = json_parse(json);
        if (!root || !root->is_array()) return out;
        for (auto& v : root->as_array()) {
            // get_string() on a non-object is a silent empty default, so a
            // JSON null / string / number / array would otherwise become a
            // Message with empty role.  Those rows then go back into the
            // model view on TUI/session restore and providers reject them.
            // Skip the same way tool_trace_from_json already skips
            // non-object trace entries.  Null shared_ptr (sparse arrays)
            // is the same class of invalid element.
            if (!v || !v->is_object()) continue;
            Message msg;
            msg.role = v->get_string("role");
            msg.content = v->get_string("content");
            msg.thinking = v->get_string("thinking");
            msg.tool_calls = tool_calls_from_json(v->get("tool_calls").get());
            msg.tool_call_id = v->get_string("tool_call_id");
            msg.tool_name = v->get_string("tool_name");
            msg.tool_is_error = v->get_bool("tool_is_error", false);
            msg.tool_trace = tool_trace_from_json(v->get("tool_trace").get());
            out.push_back(std::move(msg));
        }
    } catch (...) {
        return {};
    }
    return out;
}

} // namespace arbiter
