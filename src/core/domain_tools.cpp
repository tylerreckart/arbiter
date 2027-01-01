#include "core/domain_tools.h"

#include "a2a/client.h"
#include "a2a/manager.h"
#include "a2a/types.h"
#include "json.h"
#include "schedule_parser.h"
#include "tenant_store.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace arbiter::core {

namespace {

int64_t now_epoch() {
    return static_cast<int64_t>(std::time(nullptr));
}

int64_t get_int64(const JsonValue& obj, const std::string& key, int64_t def = 0) {
    auto v = obj.get(key);
    if (!v || !v->is_number()) return def;
    return static_cast<int64_t>(v->as_number());
}

std::optional<int64_t> opt_int64(const JsonValue& obj, const std::string& key) {
    auto v = obj.get(key);
    if (!v || !v->is_number()) return std::nullopt;
    return static_cast<int64_t>(v->as_number());
}

std::optional<std::string> opt_string(const JsonValue& obj, const std::string& key) {
    auto v = obj.get(key);
    if (!v || !v->is_string()) return std::nullopt;
    return v->as_string();
}

ToolResult ok_json(const std::shared_ptr<JsonValue>& val) {
    return {true, json_serialize(*val), {}};
}

ToolResult err_msg(const std::string& msg) {
    return {false, "ERR: " + msg, {}};
}

bool valid_memory_type(const std::string& t) {
    return t == "user" || t == "feedback" || t == "project" ||
           t == "reference" || t == "learning" || t == "context";
}

bool valid_memory_relation(const std::string& r) {
    return r == "relates_to" || r == "refines" || r == "contradicts" ||
           r == "supersedes" || r == "supports";
}

bool valid_todo_status(const std::string& s) {
    return s == "pending" || s == "in_progress" ||
           s == "completed" || s == "canceled";
}

std::optional<std::string> canonical_tags(const std::shared_ptr<JsonValue>& v,
                                          std::string& err) {
    if (!v || v->is_null()) return std::string("[]");
    if (!v->is_array()) {
        err = "tags must be a JSON array of strings";
        return std::nullopt;
    }
    const auto& arr = v->as_array();
    if (arr.size() > 32) {
        err = "tags accepts at most 32 entries";
        return std::nullopt;
    }
    auto out = jarr();
    auto& a = out->as_array_mut();
    for (const auto& item : arr) {
        if (!item || !item->is_string()) {
            err = "tags entries must be strings";
            return std::nullopt;
        }
        const std::string& s = item->as_string();
        if (s.empty() || s.size() > 64) {
            err = "tag length must be 1..64 characters";
            return std::nullopt;
        }
        a.push_back(jstr(s));
    }
    return json_serialize(*out);
}

std::shared_ptr<JsonValue> parse_tags_array(const std::string& raw) {
    if (raw.empty()) return jarr();
    try {
        auto parsed = json_parse(raw);
        if (parsed && parsed->is_array()) return parsed;
    } catch (...) {}
    return jarr();
}

std::shared_ptr<JsonValue> entry_to_json(const MemoryEntry& e) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]              = jnum(static_cast<double>(e.id));
    m["type"]            = jstr(e.type);
    m["title"]           = jstr(e.title);
    m["content"]         = jstr(e.content);
    m["source"]          = jstr(e.source);
    m["tags"]            = parse_tags_array(e.tags_json);
    m["artifact_id"]     = jnum(static_cast<double>(e.artifact_id));
    m["conversation_id"] = jnum(static_cast<double>(e.conversation_id));
    m["created_at"]      = jnum(static_cast<double>(e.created_at));
    m["updated_at"]      = jnum(static_cast<double>(e.updated_at));
    m["valid_from"]      = jnum(static_cast<double>(e.valid_from));
    m["valid_to"]        = jnum(static_cast<double>(e.valid_to));
    return o;
}

std::shared_ptr<JsonValue> relation_to_json(const MemoryRelation& r) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]         = jnum(static_cast<double>(r.id));
    m["source_id"]  = jnum(static_cast<double>(r.source_id));
    m["target_id"]  = jnum(static_cast<double>(r.target_id));
    m["relation"]   = jstr(r.relation);
    m["created_at"] = jnum(static_cast<double>(r.created_at));
    return o;
}

std::shared_ptr<JsonValue> todo_to_json(const TenantStore::Todo& t) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]              = jnum(static_cast<double>(t.id));
    m["conversation_id"] = jnum(static_cast<double>(t.conversation_id));
    m["agent_id"]        = jstr(t.agent_id);
    m["subject"]         = jstr(t.subject);
    m["description"]     = jstr(t.description);
    m["status"]          = jstr(t.status);
    m["position"]        = jnum(static_cast<double>(t.position));
    m["created_at"]      = jnum(static_cast<double>(t.created_at));
    m["updated_at"]      = jnum(static_cast<double>(t.updated_at));
    m["completed_at"]    = jnum(static_cast<double>(t.completed_at));
    return o;
}

std::shared_ptr<JsonValue> scheduled_task_to_json(const TenantStore::ScheduledTask& t) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]              = jnum(static_cast<double>(t.id));
    m["agent_id"]        = jstr(t.agent_id);
    m["conversation_id"] = jnum(static_cast<double>(t.conversation_id));
    m["message"]         = jstr(t.message);
    m["schedule_phrase"] = jstr(t.schedule_phrase);
    m["schedule_kind"]   = jstr(t.schedule_kind);
    m["fire_at"]         = jnum(static_cast<double>(t.fire_at));
    m["next_fire_at"]    = jnum(static_cast<double>(t.next_fire_at));
    m["status"]          = jstr(t.status);
    m["run_count"]       = jnum(static_cast<double>(t.run_count));
    m["last_run_at"]     = jnum(static_cast<double>(t.last_run_at));
    m["last_run_id"]     = jnum(static_cast<double>(t.last_run_id));
    m["created_at"]      = jnum(static_cast<double>(t.created_at));
    m["updated_at"]      = jnum(static_cast<double>(t.updated_at));
    return o;
}

std::shared_ptr<JsonValue> task_run_to_json(const TenantStore::TaskRun& r) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]             = jnum(static_cast<double>(r.id));
    m["task_id"]        = jnum(static_cast<double>(r.task_id));
    m["status"]         = jstr(r.status);
    m["started_at"]     = jnum(static_cast<double>(r.started_at));
    m["completed_at"]   = jnum(static_cast<double>(r.completed_at));
    m["result_summary"] = jstr(r.result_summary);
    m["error_message"]  = jstr(r.error_message);
    m["input_tokens"]   = jnum(static_cast<double>(r.input_tokens));
    m["output_tokens"]  = jnum(static_cast<double>(r.output_tokens));
    return o;
}

std::shared_ptr<JsonValue> lesson_to_json(const TenantStore::Lesson& l) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]           = jnum(static_cast<double>(l.id));
    m["agent_id"]     = jstr(l.agent_id);
    m["signature"]    = jstr(l.signature);
    m["lesson"]       = jstr(l.lesson_text);
    m["hit_count"]    = jnum(static_cast<double>(l.hit_count));
    m["created_at"]   = jnum(static_cast<double>(l.created_at));
    m["updated_at"]   = jnum(static_cast<double>(l.updated_at));
    m["last_seen_at"] = jnum(static_cast<double>(l.last_seen_at));
    return o;
}

std::shared_ptr<JsonValue> artifact_to_json(const ArtifactRecord& a) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["id"]              = jnum(static_cast<double>(a.id));
    m["conversation_id"] = jnum(static_cast<double>(a.conversation_id));
    m["path"]            = jstr(a.path);
    m["sha256"]          = jstr(a.sha256);
    m["mime_type"]       = jstr(a.mime_type);
    m["size"]            = jnum(static_cast<double>(a.size));
    m["created_at"]      = jnum(static_cast<double>(a.created_at));
    m["updated_at"]      = jnum(static_cast<double>(a.updated_at));
    return o;
}

std::string infer_mime_type(const std::string& path) {
    std::string ext = std::filesystem::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".json") return "application/json";
    if (ext == ".md" || ext == ".markdown") return "text/markdown";
    if (ext == ".html" || ext == ".htm") return "text/html";
    if (ext == ".css") return "text/css";
    if (ext == ".js" || ext == ".mjs") return "text/javascript";
    if (ext == ".ts" || ext == ".tsx") return "text/typescript";
    if (ext == ".csv") return "text/csv";
    if (ext == ".xml" || ext == ".svg") return "application/xml";
    if (ext == ".yaml" || ext == ".yml") return "text/yaml";
    if (ext == ".py" || ext == ".cpp" || ext == ".cc" || ext == ".h" ||
        ext == ".hpp" || ext == ".c" || ext == ".rs" || ext == ".go" ||
        ext == ".sh" || ext == ".sql" || ext == ".txt" || ext == ".log") {
        return "text/plain";
    }
    return "text/plain";
}

std::string resolve_scratchpad_scope(const JsonValue& args, const ToolContext& ctx) {
    const std::string scope = args.get_string("scope", "agent");
    if (scope.empty() || scope == "agent") {
        return ctx.agent_id.empty() ? "index" : ctx.agent_id;
    }
    if (scope == "shared") return "";
    return scope;
}

// ── memory tool handler ────────────────────────────────────────────────────

ToolResult handle_memory(const JsonValue& args,
                         const ToolContext& ctx,
                         const DomainToolsConfig& cfg) {
    TenantStore& store = *cfg.tenants;
    const int64_t tid = cfg.tenant_id;
    const std::string action = args.get_string("action");
    if (action.empty()) {
        return err_msg("memory requires 'action'");
    }

    if (action == "search") {
        const std::string query = args.get_string("query");
        if (query.empty()) {
            return err_msg("memory action='search' requires non-empty 'query'");
        }
        TenantStore::EntryFilter f;
        f.q = query;
        const std::string type = args.get_string("type");
        if (!type.empty()) {
            if (!valid_memory_type(type)) {
                return err_msg("invalid memory type '" + type +
                               "' (expected: user, feedback, project, reference, learning, context)");
            }
            f.types.push_back(type);
        }
        f.tag = args.get_string("tag");
        f.limit = std::clamp(args.get_int("limit", 15), 1, 100);
        f.as_of = get_int64(args, "as_of", 0);
        const std::string scope = args.get_string("scope");
        if (scope == "tenant") {
            f.conversation_id = 0;
        } else {
            f.conversation_id = cfg.conversation_id;
        }
        f.exact_conversation = args.get_bool("exact_conversation", false);
        f.age_now_epoch = now_epoch();

        auto rows = store.search_entries_graduated(tid, f);
        auto arr = jarr();
        for (const auto& e : rows) arr->as_array_mut().push_back(entry_to_json(e));
        auto out = jobj();
        out->as_object_mut()["entries"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "list") {
        TenantStore::EntryFilter f;
        const std::string type = args.get_string("type");
        if (!type.empty()) {
            if (!valid_memory_type(type)) {
                return err_msg("invalid memory type '" + type + "'");
            }
            f.types.push_back(type);
        }
        f.tag = args.get_string("tag");
        f.limit = std::clamp(args.get_int("limit", 25), 1, 100);
        f.as_of = get_int64(args, "as_of", 0);
        const std::string scope = args.get_string("scope");
        f.conversation_id = (scope == "tenant") ? 0 : cfg.conversation_id;
        f.exact_conversation = args.get_bool("exact_conversation", false);

        auto rows = store.list_entries(tid, f);
        auto arr = jarr();
        for (const auto& e : rows) arr->as_array_mut().push_back(entry_to_json(e));
        auto out = jobj();
        out->as_object_mut()["entries"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "get") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("memory action='get' requires positive 'id'");
        auto e = store.get_entry(tid, id);
        if (!e) return err_msg("memory entry #" + std::to_string(id) + " not found");

        auto out = entry_to_json(*e);
        auto rels = jarr();
        for (const auto& r : store.list_relations(tid, id, 0, "", 50)) {
            rels->as_array_mut().push_back(relation_to_json(r));
        }
        for (const auto& r : store.list_relations(tid, 0, id, "", 50)) {
            if (r.source_id != id) {
                rels->as_array_mut().push_back(relation_to_json(r));
            }
        }
        out->as_object_mut()["relations"] = rels;
        return ok_json(out);
    }

    if (action == "create") {
        const std::string type    = args.get_string("type");
        const std::string title   = args.get_string("title");
        const std::string content = args.get_string("content");
        if (!valid_memory_type(type)) {
            return err_msg("memory action='create' requires valid 'type' "
                           "(user, feedback, project, reference, learning, context)");
        }
        if (title.empty())   return err_msg("memory action='create' requires non-empty 'title'");
        if (content.empty()) return err_msg("memory action='create' requires non-empty 'content'");

        std::string tags_err;
        auto tags_json = canonical_tags(args.get("tags"), tags_err);
        if (!tags_json) return err_msg(tags_err);

        const int64_t artifact_id = get_int64(args, "artifact_id", 0);
        if (artifact_id < 0) return err_msg("artifact_id must be >= 0");
        if (artifact_id > 0 && !store.get_artifact_meta(tid, artifact_id)) {
            return err_msg("artifact #" + std::to_string(artifact_id) + " not found");
        }

        std::vector<int64_t> supersedes_ids;
        if (auto sv = args.get("supersedes_ids"); sv && !sv->is_null()) {
            if (!sv->is_array()) {
                return err_msg("supersedes_ids must be an array of positive integer ids");
            }
            for (const auto& el : sv->as_array()) {
                if (!el || !el->is_number()) {
                    return err_msg("supersedes_ids entries must be positive integers");
                }
                const int64_t sid = static_cast<int64_t>(el->as_number());
                if (sid <= 0 || !store.get_entry(tid, sid)) {
                    return err_msg("supersedes_ids: entry #" + std::to_string(sid) + " not found");
                }
                supersedes_ids.push_back(sid);
            }
        }

        std::string source = args.get_string("source");
        if (source.empty()) {
            source = ctx.agent_id.empty() ? "agent" : ("agent:" + ctx.agent_id);
        }
        const std::string scope = args.get_string("scope", "conversation");
        const int64_t conv_id = (scope == "tenant") ? 0 : cfg.conversation_id;

        auto created = store.create_entry(
            tid, type, title, content, source, *tags_json, artifact_id, conv_id);

        auto superseded = jarr();
        for (int64_t sid : supersedes_ids) {
            (void)store.create_relation(tid, created.id, sid, "supersedes");
            if (store.invalidate_entry(tid, sid)) {
                superseded->as_array_mut().push_back(jnum(static_cast<double>(sid)));
            }
        }

        auto out = entry_to_json(created);
        if (!supersedes_ids.empty()) {
            out->as_object_mut()["superseded_ids"] = superseded;
        }
        return ok_json(out);
    }

    if (action == "update") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("memory action='update' requires positive 'id'");

        auto title   = opt_string(args, "title");
        auto content = opt_string(args, "content");
        auto source  = opt_string(args, "source");
        auto type    = opt_string(args, "type");
        if (type && !valid_memory_type(*type)) {
            return err_msg("invalid memory type '" + *type + "'");
        }

        std::optional<std::string> tags_json;
        if (auto tv = args.get("tags"); tv) {
            std::string tags_err;
            auto parsed = canonical_tags(tv, tags_err);
            if (!parsed) return err_msg(tags_err);
            tags_json = *parsed;
        }

        auto artifact_id = opt_int64(args, "artifact_id");
        if (artifact_id) {
            if (*artifact_id < 0) return err_msg("artifact_id must be >= 0");
            if (*artifact_id > 0 && !store.get_artifact_meta(tid, *artifact_id)) {
                return err_msg("artifact #" + std::to_string(*artifact_id) + " not found");
            }
        }

        if (!store.update_entry(tid, id, title, content, source, tags_json, type, artifact_id)) {
            return err_msg("memory entry #" + std::to_string(id) + " not found");
        }
        auto updated = store.get_entry(tid, id);
        if (!updated) return err_msg("memory entry #" + std::to_string(id) + " not found");
        return ok_json(entry_to_json(*updated));
    }

    if (action == "invalidate") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("memory action='invalidate' requires positive 'id'");
        const int64_t when = get_int64(args, "when", 0);
        if (!store.invalidate_entry(tid, id, when)) {
            return err_msg("memory entry #" + std::to_string(id) +
                           " not found or already invalidated");
        }
        auto out = jobj();
        out->as_object_mut()["invalidated_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    if (action == "delete") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("memory action='delete' requires positive 'id'");
        if (!store.delete_entry(tid, id)) {
            return err_msg("memory entry #" + std::to_string(id) + " not found");
        }
        auto out = jobj();
        out->as_object_mut()["deleted_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    if (action == "link") {
        const int64_t source_id = get_int64(args, "source_id", 0);
        const int64_t target_id = get_int64(args, "target_id", 0);
        const std::string rel   = args.get_string("relation");
        if (source_id <= 0 || target_id <= 0) {
            return err_msg("memory action='link' requires positive 'source_id' and 'target_id'");
        }
        if (source_id == target_id) {
            return err_msg("memory relation cannot link an entry to itself");
        }
        if (!valid_memory_relation(rel)) {
            return err_msg("invalid relation '" + rel +
                           "' (expected: relates_to, refines, contradicts, supersedes, supports)");
        }
        if (!store.get_entry(tid, source_id)) {
            return err_msg("source memory entry #" + std::to_string(source_id) + " not found");
        }
        if (!store.get_entry(tid, target_id)) {
            return err_msg("target memory entry #" + std::to_string(target_id) + " not found");
        }
        auto created = store.create_relation(tid, source_id, target_id, rel);
        if (!created) {
            auto existing = store.find_relation(tid, source_id, target_id, rel);
            if (existing) {
                auto out = relation_to_json(*existing);
                out->as_object_mut()["already_exists"] = jbool(true);
                return ok_json(out);
            }
            return err_msg("failed to create relation");
        }
        return ok_json(relation_to_json(*created));
    }

    if (action == "unlink") {
        const int64_t rel_id = get_int64(args, "relation_id", get_int64(args, "id", 0));
        if (rel_id <= 0) {
            return err_msg("memory action='unlink' requires positive 'relation_id'");
        }
        if (!store.delete_relation(tid, rel_id)) {
            return err_msg("memory relation #" + std::to_string(rel_id) + " not found");
        }
        auto out = jobj();
        out->as_object_mut()["deleted_relation_id"] = jnum(static_cast<double>(rel_id));
        return ok_json(out);
    }

    if (action == "relations") {
        const int64_t source_id = get_int64(args, "source_id", 0);
        const int64_t target_id = get_int64(args, "target_id", 0);
        const std::string rel   = args.get_string("relation");
        if (!rel.empty() && !valid_memory_relation(rel)) {
            return err_msg("invalid relation filter '" + rel + "'");
        }
        const int limit = std::clamp(args.get_int("limit", 50), 1, 200);
        auto rows = store.list_relations(tid, source_id, target_id, rel, limit);
        auto arr = jarr();
        for (const auto& r : rows) arr->as_array_mut().push_back(relation_to_json(r));
        auto out = jobj();
        out->as_object_mut()["relations"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "scratchpad_read") {
        const std::string scope_key = resolve_scratchpad_scope(args, ctx);
        const std::string text = store.read_scratchpad(tid, scope_key);
        auto out = jobj();
        out->as_object_mut()["scope"] = jstr(scope_key.empty() ? "shared" : scope_key);
        out->as_object_mut()["content"] = jstr(text);
        out->as_object_mut()["bytes"] = jnum(static_cast<double>(text.size()));
        return ok_json(out);
    }

    if (action == "scratchpad_append") {
        const std::string content = args.get_string("content");
        if (content.empty()) {
            return err_msg("memory action='scratchpad_append' requires non-empty 'content'");
        }
        const std::string scope_key = resolve_scratchpad_scope(args, ctx);
        const int64_t total = store.append_scratchpad(tid, scope_key, content);
        if (total < 0) {
            return err_msg("scratchpad size cap (4 MiB) exceeded");
        }
        auto out = jobj();
        out->as_object_mut()["scope"] = jstr(scope_key.empty() ? "shared" : scope_key);
        out->as_object_mut()["total_bytes"] = jnum(static_cast<double>(total));
        return ok_json(out);
    }

    if (action == "scratchpad_clear") {
        const std::string scope_key = resolve_scratchpad_scope(args, ctx);
        const bool cleared = store.clear_scratchpad(tid, scope_key);
        auto out = jobj();
        out->as_object_mut()["scope"] = jstr(scope_key.empty() ? "shared" : scope_key);
        out->as_object_mut()["cleared"] = jbool(cleared);
        return ok_json(out);
    }

    return err_msg("unknown memory action '" + action + "'");
}

// ── todo tool handler ──────────────────────────────────────────────────────

ToolResult handle_todo(const JsonValue& args,
                       const ToolContext& ctx,
                       const DomainToolsConfig& cfg) {
    TenantStore& store = *cfg.tenants;
    const int64_t tid = cfg.tenant_id;
    const std::string action = args.get_string("action");
    if (action.empty()) return err_msg("todo requires 'action'");

    auto notify = [&]() {
        if (cfg.on_todos_changed) {
            try { cfg.on_todos_changed(); } catch (...) {}
        }
    };

    if (action == "list") {
        TenantStore::TodoFilter f;
        const std::string scope = args.get_string("scope", "conversation");
        if (scope == "tenant") {
            f.conversation_id = 0;
        } else if (scope == "unscoped") {
            f.conversation_id = -1;
        } else {
            f.conversation_id = cfg.conversation_id;
        }
        f.status_filter = args.get_string("status");
        if (!f.status_filter.empty() && !valid_todo_status(f.status_filter)) {
            return err_msg("invalid todo status '" + f.status_filter + "'");
        }
        f.agent_id_filter = args.get_string("agent_id");
        f.limit = std::clamp(args.get_int("limit", 100), 1, 200);

        auto rows = store.list_todos(tid, f);
        auto arr = jarr();
        for (const auto& t : rows) arr->as_array_mut().push_back(todo_to_json(t));
        auto out = jobj();
        out->as_object_mut()["todos"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "add") {
        const std::string subject = args.get_string("subject");
        if (subject.empty()) return err_msg("todo action='add' requires non-empty 'subject'");
        const std::string desc = args.get_string("description");
        const std::string status = args.get_string("status", "pending");
        if (!valid_todo_status(status)) {
            return err_msg("invalid todo status '" + status +
                           "' (expected: pending, in_progress, completed, canceled)");
        }
        const std::string scope = args.get_string("scope", "conversation");
        const int64_t conv_id = (scope == "tenant") ? 0 : cfg.conversation_id;
        const std::string owner = ctx.agent_id.empty() ? "index" : ctx.agent_id;

        auto created = store.create_todo(tid, conv_id, owner, subject, desc, status);
        notify();
        return ok_json(todo_to_json(created));
    }

    if (action == "start" || action == "done" || action == "cancel") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("todo action='" + action + "' requires positive 'id'");
        const std::string next_status =
            (action == "start") ? "in_progress"
            : (action == "done") ? "completed"
            : "canceled";
        if (!store.update_todo(tid, id, std::nullopt, std::nullopt, next_status, std::nullopt)) {
            return err_msg("todo #" + std::to_string(id) + " not found");
        }
        notify();
        auto updated = store.get_todo(tid, id);
        return ok_json(updated ? todo_to_json(*updated) : jobj());
    }

    if (action == "update") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("todo action='update' requires positive 'id'");
        auto subject = opt_string(args, "subject");
        auto desc    = opt_string(args, "description");
        auto status  = opt_string(args, "status");
        auto pos     = opt_int64(args, "position");
        if (status && !valid_todo_status(*status)) {
            return err_msg("invalid todo status '" + *status + "'");
        }
        if (!store.update_todo(tid, id, subject, desc, status, pos)) {
            return err_msg("todo #" + std::to_string(id) + " not found");
        }
        notify();
        auto updated = store.get_todo(tid, id);
        return ok_json(updated ? todo_to_json(*updated) : jobj());
    }

    if (action == "delete") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("todo action='delete' requires positive 'id'");
        if (!store.delete_todo(tid, id)) {
            return err_msg("todo #" + std::to_string(id) + " not found");
        }
        notify();
        auto out = jobj();
        out->as_object_mut()["deleted_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    return err_msg("unknown todo action '" + action + "'");
}

// ── schedule tool handler ──────────────────────────────────────────────────

ToolResult handle_schedule(const JsonValue& args,
                           const ToolContext& ctx,
                           const DomainToolsConfig& cfg) {
    TenantStore& store = *cfg.tenants;
    const int64_t tid = cfg.tenant_id;
    const std::string action = args.get_string("action");
    if (action.empty()) return err_msg("schedule requires 'action'");

    auto notify = [&]() {
        if (cfg.on_schedules_changed) {
            try { cfg.on_schedules_changed(); } catch (...) {}
        }
    };

    if (action == "create") {
        const std::string when    = args.get_string("when");
        const std::string message = args.get_string("message");
        if (when.empty())    return err_msg("schedule action='create' requires non-empty 'when'");
        if (message.empty()) return err_msg("schedule action='create' requires non-empty 'message'");

        const int64_t now = now_epoch();
        auto parsed = parse_schedule_phrase(when, now);
        if (!parsed.ok) {
            return err_msg(parsed.error.message + "\n\n" + schedule_parser_help());
        }

        std::string target_agent = args.get_string("agent_id");
        if (target_agent.empty()) {
            // Ephemeral JIT worker ids ("jit-*") do not exist in the stored
            // agent catalog when the scheduler fires later; route via "index".
            if (ctx.agent_id.empty() || ctx.agent_id.rfind("jit-", 0) == 0) {
                target_agent = "index";
            } else {
                target_agent = ctx.agent_id;
            }
        }
        const std::string scope = args.get_string("scope", "conversation");
        const int64_t conv_id = (scope == "tenant") ? 0 : cfg.conversation_id;

        const std::string kind =
            (parsed.spec.kind == ScheduleSpec::Kind::Recurring) ? "recurring" : "once";
        auto task = store.create_scheduled_task(
            tid, target_agent, conv_id, message, when, kind,
            parsed.spec.fire_at, parsed.spec.recur_json, parsed.spec.next_fire_at);
        notify();
        auto out = scheduled_task_to_json(task);
        out->as_object_mut()["normalized"] = jstr(parsed.spec.normalized);
        return ok_json(out);
    }

    if (action == "list") {
        const std::string status = args.get_string("status");
        const int limit = std::clamp(args.get_int("limit", 50), 1, 200);
        auto rows = store.list_scheduled_tasks(tid, status, limit);
        auto arr = jarr();
        for (const auto& t : rows) arr->as_array_mut().push_back(scheduled_task_to_json(t));
        auto out = jobj();
        out->as_object_mut()["tasks"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "get") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("schedule action='get' requires positive 'id'");
        auto task = store.get_scheduled_task(tid, id);
        if (!task) return err_msg("scheduled task #" + std::to_string(id) + " not found");
        auto out = scheduled_task_to_json(*task);
        auto runs = jarr();
        for (const auto& r : store.list_task_runs(tid, id, 0, 5)) {
            runs->as_array_mut().push_back(task_run_to_json(r));
        }
        out->as_object_mut()["recent_runs"] = runs;
        return ok_json(out);
    }

    if (action == "pause") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("schedule action='pause' requires positive 'id'");
        auto task = store.get_scheduled_task(tid, id);
        if (!task) return err_msg("scheduled task #" + std::to_string(id) + " not found");
        const std::string blocked = schedule_pause_block_reason(task->status);
        if (!blocked.empty()) return err_msg(blocked);
        if (!store.update_scheduled_task(
                tid, id, std::string("paused"), std::nullopt,
                std::nullopt, std::nullopt, std::nullopt)) {
            return err_msg("failed to pause scheduled task #" + std::to_string(id));
        }
        notify();
        auto updated = store.get_scheduled_task(tid, id);
        return ok_json(updated ? scheduled_task_to_json(*updated) : jobj());
    }

    if (action == "resume") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("schedule action='resume' requires positive 'id'");
        auto task = store.get_scheduled_task(tid, id);
        if (!task) return err_msg("scheduled task #" + std::to_string(id) + " not found");
        const std::string blocked = schedule_resume_block_reason(task->status);
        if (!blocked.empty()) return err_msg(blocked);

        const int64_t now = now_epoch();
        std::optional<int64_t> next_fire;
        if (task->schedule_kind == "recurring" && task->next_fire_at <= now) {
            const int64_t computed = next_fire_for_recur(task->recur_json, now);
            if (computed > 0) next_fire = computed;
        }
        if (!store.update_scheduled_task(
                tid, id, std::string("active"), next_fire,
                std::nullopt, std::nullopt, std::nullopt)) {
            return err_msg("failed to resume scheduled task #" + std::to_string(id));
        }
        notify();
        auto updated = store.get_scheduled_task(tid, id);
        return ok_json(updated ? scheduled_task_to_json(*updated) : jobj());
    }

    if (action == "cancel") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("schedule action='cancel' requires positive 'id'");
        if (!store.update_scheduled_task(
                tid, id, std::string("canceled"), std::nullopt,
                std::nullopt, std::nullopt, std::nullopt)) {
            return err_msg("scheduled task #" + std::to_string(id) + " not found");
        }
        notify();
        auto updated = store.get_scheduled_task(tid, id);
        return ok_json(updated ? scheduled_task_to_json(*updated) : jobj());
    }

    if (action == "delete") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("schedule action='delete' requires positive 'id'");
        if (!store.delete_scheduled_task(tid, id)) {
            return err_msg("scheduled task #" + std::to_string(id) + " not found");
        }
        notify();
        auto out = jobj();
        out->as_object_mut()["deleted_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    return err_msg("unknown schedule action '" + action + "'");
}

// ── lesson tool handler ────────────────────────────────────────────────────

ToolResult handle_lesson(const JsonValue& args,
                         const ToolContext& ctx,
                         const DomainToolsConfig& cfg) {
    TenantStore& store = *cfg.tenants;
    const int64_t tid = cfg.tenant_id;
    const std::string action = args.get_string("action");
    if (action.empty()) return err_msg("lesson requires 'action'");

    auto resolve_agent = [&](bool allow_empty) -> std::string {
        if (args.get_bool("all_agents", false)) return "";
        std::string a = args.get_string("agent_id");
        if (!a.empty()) return a;
        if (!ctx.agent_id.empty()) return ctx.agent_id;
        return allow_empty ? "" : "index";
    };

    if (action == "record") {
        const std::string sig  = args.get_string("signature");
        const std::string text = args.get_string("lesson");
        if (sig.empty())  return err_msg("lesson action='record' requires non-empty 'signature'");
        if (text.empty()) return err_msg("lesson action='record' requires non-empty 'lesson'");
        auto created = store.create_lesson(tid, resolve_agent(/*allow_empty=*/false), sig, text);
        return ok_json(lesson_to_json(created));
    }

    if (action == "list") {
        const int limit = std::clamp(args.get_int("limit", 30), 1, 200);
        auto rows = store.list_lessons(tid, resolve_agent(/*allow_empty=*/true), limit);
        auto arr = jarr();
        for (const auto& l : rows) arr->as_array_mut().push_back(lesson_to_json(l));
        auto out = jobj();
        out->as_object_mut()["lessons"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "search") {
        const std::string query = args.get_string("query");
        if (query.empty()) return err_msg("lesson action='search' requires non-empty 'query'");
        const int limit = std::clamp(args.get_int("limit", 20), 1, 200);
        auto rows = store.search_lessons(tid, resolve_agent(/*allow_empty=*/true), query, limit);
        auto arr = jarr();
        for (const auto& l : rows) arr->as_array_mut().push_back(lesson_to_json(l));
        auto out = jobj();
        out->as_object_mut()["lessons"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "update") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("lesson action='update' requires positive 'id'");
        auto sig  = opt_string(args, "signature");
        auto text = opt_string(args, "lesson");
        if (!store.update_lesson(tid, id, sig, text)) {
            return err_msg("lesson #" + std::to_string(id) + " not found");
        }
        auto updated = store.get_lesson(tid, id);
        return ok_json(updated ? lesson_to_json(*updated) : jobj());
    }

    if (action == "hit") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("lesson action='hit' requires positive 'id'");
        if (!store.bump_lesson_hit(tid, id)) {
            return err_msg("lesson #" + std::to_string(id) + " not found");
        }
        auto updated = store.get_lesson(tid, id);
        return ok_json(updated ? lesson_to_json(*updated) : jobj());
    }

    if (action == "delete") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("lesson action='delete' requires positive 'id'");
        if (!store.delete_lesson(tid, id)) {
            return err_msg("lesson #" + std::to_string(id) + " not found");
        }
        auto out = jobj();
        out->as_object_mut()["deleted_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    return err_msg("unknown lesson action '" + action + "'");
}

// ── artifact tool handler ──────────────────────────────────────────────────

ToolResult handle_artifact(const JsonValue& args,
                           const ToolContext&,
                           const DomainToolsConfig& cfg) {
    TenantStore& store = *cfg.tenants;
    const int64_t tid = cfg.tenant_id;
    const std::string action = args.get_string("action");
    if (action.empty()) return err_msg("artifact requires 'action'");

    if (action == "put") {
        if (cfg.conversation_id <= 0) {
            return err_msg("artifact action='put' requires an active conversation");
        }
        const std::string raw_path = args.get_string("path");
        auto content_val = args.get("content");
        if (!content_val || !content_val->is_string()) {
            return err_msg("artifact action='put' requires string 'content'");
        }
        std::string path_err;
        auto clean = sanitize_artifact_path(raw_path, path_err);
        if (!clean) {
            return err_msg("invalid artifact path: " + path_err);
        }
        std::string mime = args.get_string("mime_type");
        if (mime.empty()) mime = infer_mime_type(*clean);

        auto res = store.put_artifact(
            tid, cfg.conversation_id, *clean, content_val->as_string(), mime);
        if (res.status == PutArtifactResult::Status::PathRejected ||
            res.status == PutArtifactResult::Status::QuotaExceeded ||
            !res.record) {
            return err_msg(res.error_msg.empty() ? "artifact put rejected" : res.error_msg);
        }

        auto out = artifact_to_json(*res.record);
        out->as_object_mut()["status"] = jstr(
            res.status == PutArtifactResult::Status::Created ? "created" : "updated");
        out->as_object_mut()["conversation_used_bytes"] =
            jnum(static_cast<double>(res.conversation_used_bytes));
        out->as_object_mut()["tenant_used_bytes"] =
            jnum(static_cast<double>(res.tenant_used_bytes));
        return ok_json(out);
    }

    if (action == "get") {
        std::optional<ArtifactRecord> meta;
        const int64_t id = get_int64(args, "id", 0);
        const std::string raw_path = args.get_string("path");
        const std::string scope = args.get_string("scope", "conversation");
        const int64_t conv_scope = (scope == "tenant") ? 0 : cfg.conversation_id;

        if (id > 0) {
            meta = store.get_artifact_meta(tid, id, conv_scope);
        } else if (!raw_path.empty()) {
            if (cfg.conversation_id <= 0) {
                return err_msg("artifact get by 'path' requires an active conversation (pass 'id' instead)");
            }
            std::string path_err;
            auto clean = sanitize_artifact_path(raw_path, path_err);
            if (!clean) return err_msg("invalid artifact path: " + path_err);
            meta = store.get_artifact_meta_by_path(tid, cfg.conversation_id, *clean);
        } else {
            return err_msg("artifact action='get' requires 'id' or 'path'");
        }

        if (!meta) return err_msg("artifact not found");
        auto content = store.get_artifact_content(tid, meta->id, meta->conversation_id);
        if (!content) return err_msg("artifact content not found");

        bool truncated = false;
        std::string text = std::move(*content);
        if (cfg.max_artifact_read_bytes > 0 && text.size() > cfg.max_artifact_read_bytes) {
            text.resize(cfg.max_artifact_read_bytes);
            text += "\n[truncated]";
            truncated = true;
        }
        auto out = artifact_to_json(*meta);
        out->as_object_mut()["content"] = jstr(text);
        out->as_object_mut()["truncated"] = jbool(truncated);
        return ok_json(out);
    }

    if (action == "list") {
        const std::string scope = args.get_string("scope",
            cfg.conversation_id > 0 ? "conversation" : "tenant");
        const int limit = std::clamp(args.get_int("limit", 50), 1, 200);
        std::vector<ArtifactRecord> rows =
            (scope == "conversation" && cfg.conversation_id > 0)
                ? store.list_artifacts_conversation(tid, cfg.conversation_id, limit)
                : store.list_artifacts_tenant(tid, limit);
        auto arr = jarr();
        for (const auto& a : rows) arr->as_array_mut().push_back(artifact_to_json(a));
        auto out = jobj();
        out->as_object_mut()["artifacts"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(rows.size()));
        return ok_json(out);
    }

    if (action == "delete") {
        const int64_t id = get_int64(args, "id", 0);
        if (id <= 0) return err_msg("artifact action='delete' requires positive 'id'");
        const std::string scope = args.get_string("scope", "conversation");
        const int64_t conv_scope = (scope == "tenant") ? 0 : cfg.conversation_id;
        if (!store.delete_artifact(tid, id, conv_scope)) {
            return err_msg("artifact #" + std::to_string(id) + " not found");
        }
        auto out = jobj();
        out->as_object_mut()["deleted_id"] = jnum(static_cast<double>(id));
        return ok_json(out);
    }

    return err_msg("unknown artifact action '" + action + "'");
}

// ── a2a_call tool handler ──────────────────────────────────────────────────

std::string extract_parts_text(const std::vector<a2a::Part>& parts) {
    std::string out;
    for (const auto& p : parts) {
        if (p.kind == "text" && !p.text.empty()) {
            if (!out.empty()) out += "\n";
            out += p.text;
        } else if (p.kind == "data" && p.data) {
            if (!out.empty()) out += "\n";
            out += json_serialize(*p.data);
        }
    }
    return out;
}

std::string extract_task_text(const a2a::Task& task) {
    std::string out;
    for (const auto& art : task.artifacts) {
        std::string t = extract_parts_text(art.parts);
        if (!t.empty()) {
            if (!out.empty()) out += "\n";
            out += t;
        }
    }
    if (out.empty() && task.status.message) {
        out = extract_parts_text(task.status.message->parts);
    }
    if (out.empty()) {
        for (auto it = task.history.rbegin(); it != task.history.rend(); ++it) {
            if (it->role == "agent") {
                out = extract_parts_text(it->parts);
                if (!out.empty()) break;
            }
        }
    }
    return out;
}

std::shared_ptr<JsonValue> card_summary_to_json(const a2a::AgentCard& card) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["name"]        = jstr(card.name);
    m["description"] = jstr(card.description);
    m["url"]         = jstr(card.url);
    m["version"]     = jstr(card.version);
    m["streaming"]   = jbool(card.capabilities.streaming);
    auto skills = jarr();
    for (const auto& s : card.skills) {
        auto so = jobj();
        so->as_object_mut()["id"] = jstr(s.id);
        so->as_object_mut()["name"] = jstr(s.name);
        so->as_object_mut()["description"] = jstr(s.description);
        skills->as_array_mut().push_back(std::move(so));
    }
    m["skills"] = skills;
    return o;
}

std::shared_ptr<JsonValue> task_to_tool_json(const std::string& agent,
                                             const a2a::Task& task) {
    auto o = jobj();
    auto& m = o->as_object_mut();
    m["agent"]      = jstr(agent);
    m["task_id"]    = jstr(task.id);
    m["context_id"] = jstr(task.context_id);
    m["state"]      = jstr(a2a::task_state_to_string(task.status.state));
    m["text"]       = jstr(extract_task_text(task));
    return o;
}

std::string next_a2a_message_id() {
    static std::atomic<uint64_t> seq{1};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    return "arb-msg-" + std::to_string(now_epoch()) + "-" + std::to_string(n);
}

ToolResult handle_a2a_call(const JsonValue& args,
                           const ToolContext&,
                           const std::shared_ptr<a2a::Manager>& mgr) {
    const std::string action = args.get_string("action", "send");
    if (action == "list") {
        const bool include_cards = args.get_bool("include_cards", false);
        auto arr = jarr();
        for (const auto& name : mgr->agent_names()) {
            auto item = jobj();
            item->as_object_mut()["name"] = jstr(name);
            if (include_cards) {
                try {
                    item->as_object_mut()["card"] = card_summary_to_json(mgr->client(name).card());
                } catch (const std::exception& e) {
                    item->as_object_mut()["card_error"] = jstr(e.what());
                }
            }
            arr->as_array_mut().push_back(std::move(item));
        }
        auto out = jobj();
        out->as_object_mut()["agents"] = arr;
        out->as_object_mut()["count"] = jnum(static_cast<double>(arr->as_array().size()));
        return ok_json(out);
    }

    const std::string agent = args.get_string("agent");
    if (agent.empty()) return err_msg("a2a_call requires 'agent'");
    if (!mgr->has(agent)) {
        return err_msg("unknown remote A2A agent '" + agent + "'");
    }

    a2a::Client& cli = mgr->client(agent);

    if (action == "card") {
        try {
            const auto& card = args.get_bool("refresh", false)
                ? cli.refresh_card()
                : cli.card();
            return ok_json(card_summary_to_json(card));
        } catch (const std::exception& e) {
            return err_msg(std::string("failed to fetch A2A card for '") +
                           agent + "': " + e.what());
        }
    }

    if (action == "send") {
        const std::string text = args.get_string("message");
        if (text.empty()) return err_msg("a2a_call action='send' requires non-empty 'message'");
        a2a::Message msg;
        msg.role = "user";
        msg.message_id = next_a2a_message_id();
        a2a::Part part;
        part.kind = "text";
        part.text = text;
        msg.parts.push_back(std::move(part));
        const std::string context_id = args.get_string("context_id");
        if (!context_id.empty()) msg.context_id = context_id;

        std::string err;
        auto task = cli.send_message(msg, err);
        if (!task) {
            return err_msg("A2A send to '" + agent + "' failed: " +
                           (err.empty() ? "unknown error" : err));
        }
        return ok_json(task_to_tool_json(agent, *task));
    }

    if (action == "get_task") {
        const std::string task_id = args.get_string("task_id");
        if (task_id.empty()) return err_msg("a2a_call action='get_task' requires 'task_id'");
        std::string err;
        auto task = cli.get_task(task_id, err);
        if (!task) {
            return err_msg("A2A get_task failed: " + (err.empty() ? "unknown error" : err));
        }
        return ok_json(task_to_tool_json(agent, *task));
    }

    if (action == "cancel_task") {
        const std::string task_id = args.get_string("task_id");
        if (task_id.empty()) return err_msg("a2a_call action='cancel_task' requires 'task_id'");
        std::string err;
        auto task = cli.cancel_task(task_id, err);
        if (!task) {
            return err_msg("A2A cancel_task failed: " + (err.empty() ? "unknown error" : err));
        }
        return ok_json(task_to_tool_json(agent, *task));
    }

    return err_msg("unknown a2a_call action '" + action + "'");
}

} // namespace

std::shared_ptr<a2a::Manager> load_a2a_manager(
    const std::string& registry_path,
    const std::function<void(const std::string&)>& log_error) {
    if (registry_path.empty()) return nullptr;
    try {
        auto configs = a2a::load_registry(registry_path);
        if (configs.empty()) return nullptr;
        return std::make_shared<a2a::Manager>(std::move(configs));
    } catch (const std::exception& e) {
        if (log_error) log_error(std::string("a2a registry load failed: ") + e.what());
        return nullptr;
    }
}

void register_domain_tools(ToolRegistry& registry,
                           const DomainToolsConfig& cfg) {
    if (cfg.tenants && cfg.tenant_id > 0) {
        registry.register_tool(
            ToolDefinition{
                "memory",
                "Read, search, write, link, and invalidate structured tenant memory entries and agent scratchpads.",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["search","list","get","create","update","invalidate","delete","link","unlink","relations","scratchpad_read","scratchpad_append","scratchpad_clear"]},"query":{"type":"string","description":"FTS search query (for action='search')"},"id":{"type":"integer","description":"Memory entry id (for get, update, invalidate, delete)"},"type":{"type":"string","enum":["user","feedback","project","reference","learning","context"],"description":"Memory entry type"},"title":{"type":"string","description":"Short entry title"},"content":{"type":"string","description":"Entry body or scratchpad text"},"tags":{"type":"array","items":{"type":"string"},"description":"Up to 32 short tag strings"},"source":{"type":"string","description":"Provenance label"},"artifact_id":{"type":"integer","description":"Optional linked artifact id (0 to clear)"},"supersedes_ids":{"type":"array","items":{"type":"integer"},"description":"Existing entry ids superseded and invalidated by a new entry"},"source_id":{"type":"integer","description":"Source entry id for relations"},"target_id":{"type":"integer","description":"Target entry id for relations"},"relation":{"type":"string","enum":["relates_to","refines","contradicts","supersedes","supports"]},"relation_id":{"type":"integer","description":"Relation id (for action='unlink')"},"scope":{"type":"string","description":"'conversation' or 'tenant' for entries; 'agent', 'shared', or custom key for scratchpads"},"exact_conversation":{"type":"boolean","description":"Match only the active conversation without unscoped rows"},"as_of":{"type":"integer","description":"Historical epoch timestamp filter"},"when":{"type":"integer","description":"Optional epoch timestamp for invalidate"},"limit":{"type":"integer","description":"Maximum rows to return"}},"required":["action"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_memory(args, ctx, cfg);
            });

        registry.register_tool(
            ToolDefinition{
                "todo",
                "Track concrete tasks for the active conversation or tenant (list, add, start, done, cancel, update, delete).",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["list","add","start","done","cancel","update","delete"]},"id":{"type":"integer","description":"Todo id"},"subject":{"type":"string","description":"Short task title"},"description":{"type":"string","description":"Optional task details"},"status":{"type":"string","enum":["pending","in_progress","completed","canceled"]},"position":{"type":"integer","description":"Sort position within status bucket"},"scope":{"type":"string","enum":["conversation","tenant","unscoped"],"description":"Scope for list/add (default: conversation)"},"agent_id":{"type":"string","description":"Optional owner filter for list"},"limit":{"type":"integer","description":"Maximum rows to return"}},"required":["action"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_todo(args, ctx, cfg);
            });

        registry.register_tool(
            ToolDefinition{
                "schedule",
                "Create, inspect, pause, resume, cancel, or delete background scheduled agent tasks using natural-language schedules.",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["create","list","get","pause","resume","cancel","delete"]},"id":{"type":"integer","description":"Scheduled task id"},"when":{"type":"string","description":"Natural-language schedule (e.g. 'in 30 minutes', 'every monday at 09:00', 'tomorrow at 10:00')"},"message":{"type":"string","description":"Prompt to send when the scheduled task fires"},"agent_id":{"type":"string","description":"Target agent id (defaults to calling agent)"},"status":{"type":"string","description":"Optional status filter for list"},"scope":{"type":"string","enum":["conversation","tenant"],"description":"Pin task to active conversation or leave unscoped"},"limit":{"type":"integer","description":"Maximum rows to return"}},"required":["action"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_schedule(args, ctx, cfg);
            });

        registry.register_tool(
            ToolDefinition{
                "lesson",
                "Record, search, list, update, hit-count, or delete agent-scoped lessons learned from prior failures and pitfalls.",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["record","list","search","update","hit","delete"]},"id":{"type":"integer","description":"Lesson id"},"signature":{"type":"string","description":"Failure pattern or tool signature"},"lesson":{"type":"string","description":"Actionable remedy or rule to apply next time"},"query":{"type":"string","description":"Substring search query"},"agent_id":{"type":"string","description":"Owner agent id (defaults to calling agent)"},"all_agents":{"type":"boolean","description":"Query across all agents in the tenant"},"limit":{"type":"integer","description":"Maximum rows to return"}},"required":["action"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_lesson(args, ctx, cfg);
            });

        registry.register_tool(
            ToolDefinition{
                "artifact",
                "Store, retrieve, list, or delete persistent conversation/tenant file artifacts in SQLite storage.",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["put","get","list","delete"]},"id":{"type":"integer","description":"Artifact id"},"path":{"type":"string","description":"Relative artifact path (no traversal or leading slash)"},"content":{"type":"string","description":"Artifact text contents (for action='put')"},"mime_type":{"type":"string","description":"Optional MIME type (inferred from extension if omitted)"},"scope":{"type":"string","enum":["conversation","tenant"],"description":"Artifact scope"},"limit":{"type":"integer","description":"Maximum rows to return"}},"required":["action"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_artifact(args, ctx, cfg);
            });
    }

    if (cfg.a2a_manager && !cfg.a2a_manager->agent_names().empty()) {
        registry.register_tool(
            ToolDefinition{
                "a2a_call",
                "Discover and invoke configured remote Agent2Agent (A2A) peers via JSON-RPC.",
                R"json({"type":"object","properties":{"action":{"type":"string","enum":["list","card","send","get_task","cancel_task"],"description":"Operation to perform (default: send)"},"agent":{"type":"string","description":"Configured remote A2A agent name"},"message":{"type":"string","description":"User message text to send (for action='send')"},"context_id":{"type":"string","description":"Optional A2A contextId for multi-turn continuity"},"task_id":{"type":"string","description":"Remote task id (for get_task / cancel_task)"},"include_cards":{"type":"boolean","description":"Fetch agent cards during list"},"refresh":{"type":"boolean","description":"Bypass cached agent card"}},"required":["action"]})json",
            },
            [mgr = cfg.a2a_manager](const JsonValue& args, const ToolContext& ctx) {
                return handle_a2a_call(args, ctx, mgr);
            });
    }
}

} // namespace arbiter::core
