#include "core/agent_spec.h"

#include "json.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace arbiter::core {

namespace {

bool is_spawn_tool(const std::string& name) {
    return name == "spawn_agent" || name == "spawn_parallel";
}

bool list_contains(const std::vector<std::string>& vec, const std::string& item) {
    return std::find(vec.begin(), vec.end(), item) != vec.end();
}

std::vector<std::string> read_string_array(const JsonValue& root, const char* key) {
    std::vector<std::string> out;
    auto v = root.get(key);
    if (!v || !v->is_array()) return out;
    for (const auto& item : v->as_array()) {
        if (item && item->is_string() && !item->as_string().empty()) {
            out.push_back(item->as_string());
        }
    }
    return out;
}

std::shared_ptr<JsonValue> write_string_array(const std::vector<std::string>& vec) {
    auto arr = jarr();
    for (const auto& s : vec) arr->as_array_mut().push_back(jstr(s));
    return arr;
}

} // namespace

bool AgentSpec::allows_tool(const std::string& name) const {
    if (name.empty() || tools.empty()) return false;
    for (const auto& entry : tools) {
        if (entry == "*" || entry == name) return true;
    }
    return false;
}

std::string AgentSpec::to_json() const {
    auto obj = jobj();
    auto& m = obj->as_object_mut();
    m["version"] = jnum(static_cast<double>(kAgentSpecVersion));
    m["id"] = jstr(id);
    if (!description.empty()) m["description"] = jstr(description);
    m["model"] = jstr(model);
    if (!instructions.empty()) m["instructions"] = jstr(instructions);
    m["tools"] = write_string_array(tools);
    if (!routing_examples.empty()) m["routing_examples"] = write_string_array(routing_examples);
    if (!event_types.empty()) m["event_types"] = write_string_array(event_types);
    m["max_tokens"] = jnum(static_cast<double>(max_tokens));
    m["max_turns"] = jnum(static_cast<double>(max_turns));
    m["temperature"] = jnum(temperature);
    return json_serialize(*obj);
}

AgentSpec AgentSpec::from_json(const std::string& json_str) {
    auto root = json_parse(json_str);
    if (!root || !root->is_object()) {
        throw std::runtime_error("AgentSpec JSON must be an object");
    }
    if (root->get("version") != nullptr) {
        int ver = root->get_int("version", 0);
        if (ver != kAgentSpecVersion) {
            throw std::runtime_error(
                "Unsupported AgentSpec version " + std::to_string(ver) +
                " (expected " + std::to_string(kAgentSpecVersion) + ")");
        }
    }
    // Reject legacy v1 constitution keys loudly so clean-break 2.0 callers
    // notice immediately rather than silently dropping prompt rules.
    for (const char* legacy_key : {"rules", "personality", "brevity", "advisor", "presence"}) {
        if (root->get(legacy_key) != nullptr) {
            throw std::runtime_error(
                std::string("Legacy v1 constitution field '") + legacy_key +
                "' is not supported in v2 AgentSpec");
        }
    }

    AgentSpec spec;
    spec.id = root->get_string("id");
    if (spec.id.empty()) {
        throw std::runtime_error("AgentSpec requires non-empty 'id'");
    }
    spec.description = root->get_string("description");
    spec.model = root->get_string("model");
    spec.instructions = root->get_string("instructions");
    spec.tools = read_string_array(*root, "tools");
    spec.routing_examples = read_string_array(*root, "routing_examples");
    spec.event_types = read_string_array(*root, "event_types");
    spec.max_tokens = std::max(1, root->get_int("max_tokens", spec.max_tokens));
    spec.max_turns = std::max(1, root->get_int("max_turns", spec.max_turns));
    spec.temperature = root->get_number("temperature", spec.temperature);
    return spec;
}

AgentSpec AgentSpec::from_file(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("Could not open AgentSpec file: " + path);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return from_json(ss.str());
}

IntentRosterEntry to_roster_entry(const AgentSpec& spec) {
    IntentRosterEntry entry;
    entry.id = spec.id;
    entry.role = spec.description;
    entry.goal = spec.instructions;
    entry.capabilities = spec.tools;
    entry.routing_examples = spec.routing_examples;
    return entry;
}

std::vector<std::string> attenuate_tools(
    const std::vector<std::string>& parent_allowlist,
    const std::vector<std::string>& requested,
    const std::vector<std::string>& registered_tools,
    bool allow_spawn) {
    if (parent_allowlist.empty()) return {};

    const bool parent_wildcard = list_contains(parent_allowlist, "*");
    const bool req_wildcard = requested.empty() || list_contains(requested, "*");

    std::vector<std::string> candidates;
    if (req_wildcard) {
        candidates = parent_wildcard ? registered_tools : parent_allowlist;
    } else {
        candidates = requested;
    }

    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    for (const auto& name : candidates) {
        if (name.empty() || name == "*") continue;
        if (!allow_spawn && is_spawn_tool(name)) continue;
        if (!parent_wildcard && !list_contains(parent_allowlist, name)) continue;
        if (!registered_tools.empty() && !list_contains(registered_tools, name)) continue;
        if (seen.insert(name).second) out.push_back(name);
    }
    return out;
}

} // namespace arbiter::core
