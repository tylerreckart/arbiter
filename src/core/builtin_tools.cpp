#include "core/builtin_tools.h"

#include "ssrf_guard.h"
#include "workspace_map.h"
#include "workspace_root.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace arbiter::core {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kGrepMaxFileBytes = 2 * 1024 * 1024;
constexpr std::size_t kGrepBinarySniffBytes = 512;
constexpr std::size_t kGrepMaxLineChars = 400;

bool result_is_error(const std::string& out) {
    return out.rfind("ERR:", 0) == 0;
}

bool is_cancelled(const ToolContext& ctx) {
    return ctx.cancel && ctx.cancel->load(std::memory_order_acquire);
}

std::vector<std::string> preview_lines_of(const std::string& text, size_t max_lines = 8) {
    std::vector<std::string> out;
    std::istringstream ss(text);
    std::string line;
    while (out.size() < max_lines && std::getline(ss, line)) {
        if (line.size() > 160) line = line.substr(0, 157) + "...";
        out.push_back(std::move(line));
    }
    return out;
}

const ConfirmFn& pick_confirm(const ToolContext& ctx, const BuiltinToolsConfig& cfg) {
    return ctx.confirm ? ctx.confirm : cfg.confirm;
}

bool is_ignored_dir_name(std::string_view name) {
    if (name.empty() || name == "." || name == "..") return true;
    if (name.front() == '.') {
        return !(name == ".github" || name == ".gitlab" ||
                 name == ".circleci" || name == ".vscode" ||
                 name == ".cursor");
    }
    static constexpr const char* kDirs[] = {
        "node_modules", "build", "dist", "out", "target",
        "__pycache__", "venv", ".venv", "Pods", "DerivedData",
        "coverage", ".next", ".turbo", ".gradle", "vendor",
        "CMakeFiles", ".cache",
    };
    for (const char* d : kDirs) {
        if (name == d) return true;
    }
    return false;
}

bool path_has_symlink_component(const fs::path& root, const fs::path& rel) {
    fs::path cur = root;
    std::error_code ec;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            cur = cur.parent_path();
            continue;
        }
        cur /= part;
        const auto st = fs::symlink_status(cur, ec);
        if (!ec && st.type() == fs::file_type::symlink) {
            return true;
        }
    }
    return false;
}

// Resolve a workspace-relative path safely inside `root`.
// Returns empty path and sets `err` on invalid / escaping paths.
fs::path resolve_workspace_path(const std::string& root,
                                const std::string& rel,
                                std::string& err) {
    if (rel.empty()) {
        return fs::path(root);
    }
    fs::path p(rel);
    if (p.is_absolute()) {
        err = "path must be relative to workspace";
        return {};
    }
    std::error_code ec;
    fs::path candidate = fs::weakly_canonical(fs::path(root) / p, ec);
    if (ec) {
        err = "cannot resolve path '" + rel + "': " + ec.message();
        return {};
    }
    if (!path_within_canonical_root(root, candidate.string())) {
        err = "path escapes workspace root: " + rel;
        return {};
    }
    return candidate;
}

// Iterative wildcard matcher supporting `*` (non-'/'), `**` (any chars incl. '/'),
// and `?` (single non-'/'). O(N*M) worst-case without recursion blowups.
bool glob_match_single(std::string_view pat, std::string_view str) {
    const size_t pn = pat.size();
    const size_t sn = str.size();
    std::vector<unsigned char> prev(sn + 1, 0), curr(sn + 1, 0);
    prev[0] = 1;

    for (size_t i = 0; i < pn; ) {
        if (pat[i] == '*' && i + 1 < pn && pat[i + 1] == '*') {
            // Collapse consecutive '*' into '**'; handle optional trailing '/'
            // so `**/foo` also matches `foo` at the root.
            size_t next_i = i + 2;
            while (next_i < pn && pat[next_i] == '*') ++next_i;
            const bool slash_after = (next_i < pn && pat[next_i] == '/');
            std::fill(curr.begin(), curr.end(), 0);
            if (slash_after) {
                // `**/` matches either empty prefix (0 dirs) or any prefix ending in '/'.
                bool seen_match = false;
                for (size_t j = 0; j <= sn; ++j) {
                    if (prev[j]) {
                        curr[j] = 1;  // zero directories
                        seen_match = true;
                    }
                    if (seen_match && j > 0 && str[j - 1] == '/') {
                        curr[j] = 1;
                    }
                }
                i = next_i + 1;
            } else {
                // `**` matches any sequence of characters (including '/').
                bool seen_match = false;
                for (size_t j = 0; j <= sn; ++j) {
                    if (prev[j]) seen_match = true;
                    if (seen_match) curr[j] = 1;
                }
                i = next_i;
            }
            prev.swap(curr);
            continue;
        }

        std::fill(curr.begin(), curr.end(), 0);
        if (pat[i] == '*') {
            // `*` matches 0+ non-'/' characters.
            bool active = false;
            for (size_t j = 0; j <= sn; ++j) {
                if (prev[j]) active = true;
                if (active) curr[j] = 1;
                if (j < sn && str[j] == '/') active = false;
            }
        } else if (pat[i] == '?') {
            for (size_t j = 0; j < sn; ++j) {
                if (prev[j] && str[j] != '/') curr[j + 1] = 1;
            }
        } else {
            const char pc = pat[i];
            for (size_t j = 0; j < sn; ++j) {
                if (prev[j] && str[j] == pc) curr[j + 1] = 1;
            }
        }
        prev.swap(curr);
        ++i;
    }
    return prev[sn] != 0;
}

// Expand a single level of `{a,b,c}` brace alternation (e.g. `*.{h,cpp}`) and
// match against `str`.
bool glob_match(std::string_view pat, std::string_view str) {
    const size_t open = pat.find('{');
    if (open != std::string_view::npos) {
        const size_t close = pat.find('}', open + 1);
        if (close != std::string_view::npos) {
            const std::string_view prefix = pat.substr(0, open);
            const std::string_view body   = pat.substr(open + 1, close - open - 1);
            const std::string_view suffix = pat.substr(close + 1);
            size_t pos = 0;
            while (pos <= body.size()) {
                size_t comma = body.find(',', pos);
                if (comma == std::string_view::npos) comma = body.size();
                std::string expanded;
                expanded.reserve(prefix.size() + (comma - pos) + suffix.size());
                expanded.append(prefix);
                expanded.append(body.substr(pos, comma - pos));
                expanded.append(suffix);
                if (glob_match(expanded, str)) return true;
                if (comma == body.size()) break;
                pos = comma + 1;
            }
            return false;
        }
    }
    return glob_match_single(pat, str);
}

std::string normalize_rel_path(const fs::path& full, const fs::path& base) {
    std::error_code ec;
    fs::path rel = fs::relative(full, base, ec);
    if (ec) return full.filename().string();
    return rel.generic_string();
}

// Recursively collect regular files under `dir` (confined to `canon_root`),
// skipping symlinks and ignored directories in deterministic sorted order.
// Returns false if cancelled.
bool walk_workspace_files(const std::string& canon_root,
                          const fs::path& dir,
                          const ToolContext& ctx,
                          const std::function<bool(const fs::path&)>& on_file,
                          bool& cancelled_out) {
    if (is_cancelled(ctx)) {
        cancelled_out = true;
        return false;
    }
    std::error_code ec;
    std::vector<fs::directory_entry> entries;
    for (auto it = fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        entries.push_back(*it);
    }
    std::sort(entries.begin(), entries.end(),
              [](const fs::directory_entry& a, const fs::directory_entry& b) {
                  return a.path().filename().string() < b.path().filename().string();
              });

    for (const auto& entry : entries) {
        if (is_cancelled(ctx)) {
            cancelled_out = true;
            return false;
        }
        std::error_code sec;
        const auto st = fs::symlink_status(entry.path(), sec);
        if (sec || st.type() == fs::file_type::symlink) continue;

        const std::string name = entry.path().filename().string();
        if (st.type() == fs::file_type::directory) {
            if (is_ignored_dir_name(name)) continue;
            if (!walk_workspace_files(canon_root, entry.path(), ctx, on_file, cancelled_out)) {
                return false;
            }
        } else if (st.type() == fs::file_type::regular) {
            const fs::path canon = fs::weakly_canonical(entry.path(), sec);
            if (sec || !path_within_canonical_root(canon_root, canon.string())) continue;
            if (!on_file(entry.path())) return false;
        }
    }
    return true;
}

bool contains_case_insensitive(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != haystack.end();
}

ToolResult handle_read_file(const JsonValue& args,
                            const ToolContext& ctx,
                            std::size_t max_read_bytes) {
    const std::string rel = args.get_string("path");
    if (rel.empty()) return {false, "ERR: read_file requires 'path'", {}};

    std::string err;
    const std::string root = canonical_workspace_root(ctx.workspace_root, &err);
    if (root.empty()) {
        return {false, "ERR: " + (err.empty() ? "invalid workspace root" : err), {}};
    }

    fs::path candidate = resolve_workspace_path(root, rel, err);
    if (candidate.empty()) {
        return {false, "ERR: read_file " + err, {}};
    }
    std::error_code ec;
    if (!fs::exists(candidate, ec) || fs::is_directory(candidate, ec)) {
        return {false, "ERR: file not found: " + rel, {}};
    }

    std::ifstream in(candidate, std::ios::binary);
    if (!in) {
        return {false, "ERR: cannot open file: " + rel, {}};
    }

    const int offset = std::max(1, args.get_int("offset", 1));
    const int limit  = args.get_int("limit", 0);  // 0 = no line limit

    std::ostringstream out;
    std::string line;
    int line_no = 0;
    int emitted = 0;
    std::size_t bytes = 0;
    bool truncated = false;

    while (std::getline(in, line)) {
        ++line_no;
        if (line_no < offset) continue;
        if (limit > 0 && emitted >= limit) {
            truncated = true;
            break;
        }
        std::string chunk = line + "\n";
        if (max_read_bytes > 0 && bytes + chunk.size() > max_read_bytes) {
            const std::size_t remain = max_read_bytes > bytes ? (max_read_bytes - bytes) : 0;
            if (remain > 0) out.write(chunk.data(), static_cast<std::streamsize>(remain));
            truncated = true;
            break;
        }
        out << chunk;
        bytes += chunk.size();
        ++emitted;
    }

    std::string text = out.str();
    if (truncated) {
        text += "\n[truncated]";
    }
    return {true, std::move(text), {}};
}

ToolResult handle_edit_file(const JsonValue& args,
                            const ToolContext& ctx,
                            const BuiltinToolsConfig& cfg) {
    const std::string rel = args.get_string("path");
    if (rel.empty()) return {false, "ERR: edit_file requires 'path'", {}};

    const auto old_val = args.get("old_string");
    if (!old_val || !old_val->is_string() || old_val->as_string().empty()) {
        return {false, "ERR: edit_file requires non-empty string 'old_string'", {}};
    }
    const auto new_val = args.get("new_string");
    if (!new_val || !new_val->is_string()) {
        return {false, "ERR: edit_file requires string 'new_string'", {}};
    }
    const std::string& old_str = old_val->as_string();
    const std::string& new_str = new_val->as_string();
    if (old_str == new_str) {
        return {false, "ERR: edit_file 'new_string' must differ from 'old_string'", {}};
    }
    const bool replace_all = args.get_bool("replace_all", false);

    std::string err;
    const std::string root = canonical_workspace_root(ctx.workspace_root, &err);
    if (root.empty()) {
        return {false, "ERR: " + (err.empty() ? "invalid workspace root" : err), {}};
    }

    const fs::path rel_path(rel);
    if (rel_path.is_absolute()) {
        return {false, "ERR: edit_file path must be relative to workspace", {}};
    }
    const fs::path lexical = (fs::path(root) / rel_path).lexically_normal();
    if (!path_within_canonical_root(root, lexical.string())) {
        return {false, "ERR: edit_file path escapes workspace root: " + rel, {}};
    }
    if (path_has_symlink_component(fs::path(root), rel_path)) {
        return {false, "ERR: refusing to edit through symlink: " + rel, {}};
    }

    fs::path candidate = resolve_workspace_path(root, rel, err);
    if (candidate.empty()) {
        return {false, "ERR: edit_file " + err, {}};
    }

    std::error_code ec;
    const auto sym_st = fs::symlink_status(candidate, ec);
    if (ec || sym_st.type() == fs::file_type::not_found) {
        return {false, "ERR: file not found: " + rel, {}};
    }
    if (sym_st.type() == fs::file_type::symlink) {
        return {false, "ERR: refusing to edit through symlink: " + rel, {}};
    }
    if (sym_st.type() != fs::file_type::regular) {
        return {false, "ERR: edit target is not a regular file: " + rel, {}};
    }

    const auto file_size = fs::file_size(candidate, ec);
    if (ec) return {false, "ERR: cannot stat file: " + rel, {}};
    if (file_size > kMaxWriteBytes) {
        return {false, "ERR: file exceeds 10 MiB edit cap: " + rel, {}};
    }

    std::ifstream in(candidate, std::ios::binary);
    if (!in) return {false, "ERR: cannot open file: " + rel, {}};
    std::string content(static_cast<size_t>(file_size), '\0');
    if (file_size > 0) {
        in.read(content.data(), static_cast<std::streamsize>(file_size));
        content.resize(static_cast<size_t>(in.gcount()));
    }
    in.close();

    // Count non-overlapping occurrences.
    size_t count = 0;
    size_t pos = 0;
    while ((pos = content.find(old_str, pos)) != std::string::npos) {
        ++count;
        pos += old_str.size();
    }
    if (count == 0) {
        return {false, "ERR: edit_file did not find 'old_string' in " + rel, {}};
    }
    if (count > 1 && !replace_all) {
        return {false,
                "ERR: edit_file found " + std::to_string(count) +
                    " occurrences of 'old_string' in " + rel +
                    "; provide more surrounding context or set replace_all=true",
                {}};
    }

    std::string updated;
    updated.reserve(content.size() +
                    (new_str.size() > old_str.size()
                         ? count * (new_str.size() - old_str.size())
                         : 0));
    size_t cursor = 0;
    size_t replaced = 0;
    while (true) {
        const size_t hit = content.find(old_str, cursor);
        if (hit == std::string::npos) {
            updated.append(content, cursor, std::string::npos);
            break;
        }
        updated.append(content, cursor, hit - cursor);
        updated.append(new_str);
        cursor = hit + old_str.size();
        ++replaced;
        if (!replace_all) {
            updated.append(content, cursor, std::string::npos);
            break;
        }
    }

    if (const auto& confirm = pick_confirm(ctx, cfg)) {
        ConfirmRequest req;
        req.action = "write";
        req.target = rel;
        req.summary = "replace " + std::to_string(replaced) +
                      (replaced == 1 ? " occurrence" : " occurrences") +
                      " (" + std::to_string(updated.size()) + " bytes)";
        req.preview_lines = preview_lines_of(new_str);
        if (!confirm(req)) {
            return {false, "ERR: user declined edit to " + rel, {}};
        }
    }

    const std::string res = cfg.write_interceptor
        ? cfg.write_interceptor(rel, updated)
        : cmd_write(rel, updated, root);
    if (result_is_error(res)) {
        return {false, res, {}};
    }
    return {true,
            "OK: replaced " + std::to_string(replaced) +
                (replaced == 1 ? " occurrence in " : " occurrences in ") + rel +
                " (" + res + ")",
            {}};
}

ToolResult handle_glob(const JsonValue& args, const ToolContext& ctx) {
    std::string pattern = args.get_string("pattern");
    if (pattern.empty()) return {false, "ERR: glob requires 'pattern'", {}};
    if (pattern.rfind("./", 0) == 0) pattern.erase(0, 2);

    const std::string rel_dir = args.get_string("path");
    const int max_results = std::clamp(args.get_int("max_results", 200), 1, 1000);

    std::string err;
    const std::string root = canonical_workspace_root(ctx.workspace_root, &err);
    if (root.empty()) {
        return {false, "ERR: " + (err.empty() ? "invalid workspace root" : err), {}};
    }

    fs::path search_root = resolve_workspace_path(root, rel_dir, err);
    if (search_root.empty()) {
        return {false, "ERR: glob " + err, {}};
    }
    std::error_code ec;
    if (!fs::exists(search_root, ec) || !fs::is_directory(search_root, ec)) {
        return {false, "ERR: glob directory not found: " + (rel_dir.empty() ? "." : rel_dir), {}};
    }

    const bool match_full_path = (pattern.find('/') != std::string::npos);
    const fs::path root_path(root);
    std::vector<std::string> matches;
    bool truncated = false;
    bool cancelled = false;

    walk_workspace_files(
        root, search_root, ctx,
        [&](const fs::path& file_path) -> bool {
            const std::string rel_to_search = normalize_rel_path(file_path, search_root);
            const std::string target = match_full_path
                ? rel_to_search
                : file_path.filename().string();
            if (glob_match(pattern, target)) {
                if (static_cast<int>(matches.size()) >= max_results) {
                    truncated = true;
                    return false;
                }
                matches.push_back(normalize_rel_path(file_path, root_path));
            }
            return true;
        },
        cancelled);

    if (cancelled) return {false, "ERR: request cancelled", {}};
    if (matches.empty()) return {true, "(no matches)", {}};

    std::ostringstream out;
    for (size_t i = 0; i < matches.size(); ++i) {
        if (i > 0) out << "\n";
        out << matches[i];
    }
    if (truncated) {
        out << "\n[truncated at " << max_results << " files]";
    }
    return {true, out.str(), {}};
}

ToolResult handle_grep(const JsonValue& args, const ToolContext& ctx) {
    const std::string pattern = args.get_string("pattern");
    if (pattern.empty()) return {false, "ERR: grep requires 'pattern'", {}};

    const std::string rel_target = args.get_string("path");
    std::string glob_filter = args.get_string("glob");
    if (glob_filter.rfind("./", 0) == 0) glob_filter.erase(0, 2);
    const bool case_insensitive = args.get_bool("case_insensitive", false);
    const bool fixed_strings = args.get_bool("fixed_strings", false);
    const int max_results = std::clamp(args.get_int("max_results", 100), 1, 500);

    std::regex re;
    if (!fixed_strings) {
        try {
            auto flags = std::regex::ECMAScript;
            if (case_insensitive) flags |= std::regex::icase;
            re = std::regex(pattern, flags);
        } catch (const std::regex_error& e) {
            return {false, std::string("ERR: invalid regex: ") + e.what(), {}};
        }
    }

    std::string err;
    const std::string root = canonical_workspace_root(ctx.workspace_root, &err);
    if (root.empty()) {
        return {false, "ERR: " + (err.empty() ? "invalid workspace root" : err), {}};
    }

    fs::path target = resolve_workspace_path(root, rel_target, err);
    if (target.empty()) {
        return {false, "ERR: grep " + err, {}};
    }
    std::error_code ec;
    if (!fs::exists(target, ec)) {
        return {false, "ERR: grep path not found: " + (rel_target.empty() ? "." : rel_target), {}};
    }

    const fs::path root_path(root);
    const bool glob_has_slash = (glob_filter.find('/') != std::string::npos);
    std::ostringstream out;
    int match_count = 0;
    bool truncated = false;
    bool cancelled = false;

    auto line_matches = [&](const std::string& line) -> bool {
        if (fixed_strings) {
            return case_insensitive
                ? contains_case_insensitive(line, pattern)
                : (line.find(pattern) != std::string::npos);
        }
        return std::regex_search(line, re);
    };

    auto search_file = [&](const fs::path& file_path) -> bool {
        if (is_cancelled(ctx)) {
            cancelled = true;
            return false;
        }
        if (!glob_filter.empty()) {
            const std::string candidate = glob_has_slash
                ? normalize_rel_path(file_path, root_path)
                : file_path.filename().string();
            if (!glob_match(glob_filter, candidate)) return true;
        }

        std::error_code fec;
        const auto fsize = fs::file_size(file_path, fec);
        if (fec || fsize == 0 || fsize > kGrepMaxFileBytes) return true;

        std::ifstream in(file_path, std::ios::binary);
        if (!in) return true;

        // Skip binary files (NUL byte in initial sniff buffer).
        char sniff[kGrepBinarySniffBytes];
        in.read(sniff, static_cast<std::streamsize>(sizeof(sniff)));
        const std::streamsize sniffed = in.gcount();
        for (std::streamsize i = 0; i < sniffed; ++i) {
            if (sniff[i] == '\0') return true;
        }
        in.clear();
        in.seekg(0);

        const std::string display_path = normalize_rel_path(file_path, root_path);
        std::string line;
        int line_no = 0;
        while (std::getline(in, line)) {
            ++line_no;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line_matches(line)) {
                if (match_count >= max_results) {
                    truncated = true;
                    return false;
                }
                if (match_count > 0) out << "\n";
                if (line.size() > kGrepMaxLineChars) {
                    out << display_path << ":" << line_no << ":"
                        << line.substr(0, kGrepMaxLineChars) << "...";
                } else {
                    out << display_path << ":" << line_no << ":" << line;
                }
                ++match_count;
            }
        }
        return true;
    };

    if (fs::is_regular_file(target, ec)) {
        search_file(target);
    } else if (fs::is_directory(target, ec)) {
        walk_workspace_files(root, target, ctx, search_file, cancelled);
    } else {
        return {false, "ERR: grep target is not a file or directory: " + rel_target, {}};
    }

    if (cancelled) return {false, "ERR: request cancelled", {}};
    if (match_count == 0) return {true, "(no matches)", {}};
    if (truncated) {
        out << "\n[truncated at " << max_results << " matches]";
    }
    return {true, out.str(), {}};
}

ToolResult handle_browse(const JsonValue& args, const MCPInvoker& mcp) {
    const std::string url = args.get_string("url");
    if (url.empty()) return {false, "ERR: browse requires 'url'", {}};

    const bool is_http  = url.size() >= 7 && url.compare(0, 7, "http://")  == 0;
    const bool is_https = url.size() >= 8 && url.compare(0, 8, "https://") == 0;
    if (!is_http && !is_https) {
        return {false, "ERR: URL must start with http:// or https://", {}};
    }

    if (auto reject = ssrf_preflight_url(url); !reject.empty()) {
        return {false, "ERR: refused — " + reject + " (SSRF guard)", {}};
    }

    JsonValue nav_obj(JsonValue::Value{JsonObject{{"url", jstr(url)}}});
    const std::string nav_res =
        mcp("call", "playwright browser_navigate " + json_serialize(nav_obj));
    if (result_is_error(nav_res)) {
        return {false, nav_res, {}};
    }

    const std::string snap = mcp("call", "playwright browser_snapshot");
    return {!result_is_error(snap), snap, {}};
}

} // namespace

void register_builtin_tools(ToolRegistry& registry,
                            const BuiltinToolsConfig& cfg) {
    if (cfg.allow_fs_read) {
        registry.register_tool(
            ToolDefinition{
                "read_file",
                "Read a UTF-8 file inside the workspace, with optional 1-based line offset and line limit.",
                R"({"type":"object","properties":{"path":{"type":"string","description":"Relative path within the workspace"},"offset":{"type":"integer","description":"1-based starting line number"},"limit":{"type":"integer","description":"Maximum number of lines to return"}},"required":["path"]})",
            },
            [max_bytes = cfg.max_read_bytes](const JsonValue& args, const ToolContext& ctx) {
                return handle_read_file(args, ctx, max_bytes);
            });
    }

    if (cfg.allow_fs_read || cfg.write_interceptor) {
        registry.register_tool(
            ToolDefinition{
                "write_file",
                "Write or overwrite a file inside the workspace, creating parent directories as needed.",
                R"({"type":"object","properties":{"path":{"type":"string","description":"Relative path within the workspace"},"content":{"type":"string","description":"Full file contents to write"}},"required":["path","content"]})",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string path = args.get_string("path");
                if (path.empty()) return {false, "ERR: write_file requires 'path'", {}};
                auto content_val = args.get("content");
                if (!content_val || !content_val->is_string()) {
                    return {false, "ERR: write_file requires string 'content'", {}};
                }
                const std::string& content = content_val->as_string();

                if (const auto& confirm = pick_confirm(ctx, cfg)) {
                    ConfirmRequest req;
                    req.action = "write";
                    req.target = path;
                    req.summary = std::to_string(content.size()) + " bytes";
                    req.preview_lines = preview_lines_of(content);
                    if (!confirm(req)) {
                        return {false, "ERR: user declined write to " + path, {}};
                    }
                }

                const std::string res = cfg.write_interceptor
                    ? cfg.write_interceptor(path, content)
                    : cmd_write(path, content, ctx.workspace_root);
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.allow_fs_read) {
        registry.register_tool(
            ToolDefinition{
                "edit_file",
                "Replace an exact substring inside an existing workspace file. Errors if old_string is not found or matches multiple times unless replace_all is true.",
                R"json({"type":"object","properties":{"path":{"type":"string","description":"Relative path within the workspace"},"old_string":{"type":"string","description":"Exact text to find and replace"},"new_string":{"type":"string","description":"Replacement text"},"replace_all":{"type":"boolean","description":"Replace every occurrence instead of requiring a unique match (default false)"}},"required":["path","old_string","new_string"]})json",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) {
                return handle_edit_file(args, ctx, cfg);
            });

        registry.register_tool(
            ToolDefinition{
                "list_files",
                "List the directory tree of the workspace or a relative subdirectory.",
                R"json({"type":"object","properties":{"path":{"type":"string","description":"Optional relative subdirectory"},"max_depth":{"type":"integer","description":"Maximum directory nesting depth"}}})json",
            },
            [](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string rel = args.get_string("path");
                WorkspaceMapOptions opts;
                int depth = args.get_int("max_depth", opts.max_depth);
                if (depth > 0 && depth <= 16) opts.max_depth = depth;
                const std::string res = cmd_map(ctx.workspace_root, rel, opts);
                return {!result_is_error(res), res, {}};
            });

        registry.register_tool(
            ToolDefinition{
                "glob",
                "Find files in the workspace matching a glob pattern (supports *, ?, **, and {a,b}).",
                R"json({"type":"object","properties":{"pattern":{"type":"string","description":"Glob pattern (e.g. '*.cpp', 'src/**/*.h', '*.{ts,tsx}')"},"path":{"type":"string","description":"Optional relative subdirectory to search under"},"max_results":{"type":"integer","description":"Maximum files to return (1-1000, default 200)"}},"required":["pattern"]})json",
            },
            [](const JsonValue& args, const ToolContext& ctx) {
                return handle_glob(args, ctx);
            });

        registry.register_tool(
            ToolDefinition{
                "grep",
                "Search workspace text files for a regex or literal string and return path:line:text matches.",
                R"json({"type":"object","properties":{"pattern":{"type":"string","description":"Regex or literal search pattern"},"path":{"type":"string","description":"Optional relative file or directory to search"},"glob":{"type":"string","description":"Optional filename or path glob filter (e.g. '*.cpp')"},"case_insensitive":{"type":"boolean","description":"Case-insensitive matching (default false)"},"fixed_strings":{"type":"boolean","description":"Treat pattern as a literal string instead of regex (default false)"},"max_results":{"type":"integer","description":"Maximum matching lines to return (1-500, default 100)"}},"required":["pattern"]})json",
            },
            [](const JsonValue& args, const ToolContext& ctx) {
                return handle_grep(args, ctx);
            });
    }

    if (cfg.allow_host_exec || cfg.exec_invoker) {
        registry.register_tool(
            ToolDefinition{
                "exec",
                "Run a shell or workspace command and return stdout/stderr.",
                R"({"type":"object","properties":{"command":{"type":"string","description":"Command to execute"}},"required":["command"]})",
            },
            [cfg](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                const std::string command = args.get_string("command");
                if (command.empty()) return {false, "ERR: exec requires 'command'", {}};

                bool confirmed = false;
                if (const auto& confirm = pick_confirm(ctx, cfg)) {
                    ConfirmRequest req;
                    req.action = "exec";
                    req.target = command;
                    req.summary = cfg.exec_invoker ? "sandbox exec" : "host exec";
                    req.preview_lines = {command};
                    if (!confirm(req)) {
                        return {false, "ERR: user declined exec", {}};
                    }
                    confirmed = true;
                }

                auto run_host_exec = [&]() {
                    if (ctx.cancel) {
                        CommandCancelScope scope([c = ctx.cancel]() {
                            return c->load(std::memory_order_acquire);
                        });
                        return cmd_exec(command, confirmed);
                    }
                    return cmd_exec(command, confirmed);
                };

                const std::string res = cfg.exec_invoker
                    ? cfg.exec_invoker(command)
                    : run_host_exec();
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.allow_fetch) {
        registry.register_tool(
            ToolDefinition{
                "fetch_url",
                "Fetch the text content of an HTTP(S) URL (SSRF-guarded).",
                R"({"type":"object","properties":{"url":{"type":"string","description":"HTTP or HTTPS URL to fetch"}},"required":["url"]})",
            },
            [](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string url = args.get_string("url");
                if (url.empty()) return {false, "ERR: fetch_url requires 'url'", {}};
                const std::string res = cmd_fetch(url);
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.search_invoker) {
        registry.register_tool(
            ToolDefinition{
                "web_search",
                "Search the web and return top results with URLs and snippets.",
                R"json({"type":"object","properties":{"query":{"type":"string","description":"Search query"},"top_n":{"type":"integer","description":"Maximum results (1-20)"}},"required":["query"]})json",
            },
            [search = cfg.search_invoker](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string query = args.get_string("query");
                if (query.empty()) return {false, "ERR: web_search requires 'query'", {}};
                const int top_n = std::clamp(args.get_int("top_n", 10), 1, 20);
                const std::string res = search(query, top_n);
                return {!result_is_error(res), res, {}};
            });
    }

    if (cfg.mcp_invoker) {
        registry.register_tool(
            ToolDefinition{
                "mcp_call",
                "List or invoke a tool exposed by a configured MCP server.",
                R"json({"type":"object","properties":{"server":{"type":"string","description":"MCP server name (omit to list all servers/tools)"},"tool":{"type":"string","description":"MCP tool name to invoke"},"arguments":{"type":"object","description":"JSON arguments object for the MCP tool"}}})json",
            },
            [mcp = cfg.mcp_invoker](const JsonValue& args, const ToolContext&) -> ToolResult {
                const std::string server = args.get_string("server");
                const std::string tool   = args.get_string("tool");
                std::string res;
                if (tool.empty()) {
                    res = mcp("tools", server);
                } else {
                    if (server.empty()) {
                        return {false, "ERR: mcp_call requires 'server' when 'tool' is set", {}};
                    }
                    auto tool_args = args.get("arguments");
                    std::string call_str = server + " " + tool;
                    if (tool_args && !tool_args->is_null()) {
                        call_str += " " + json_serialize(*tool_args);
                    }
                    res = mcp("call", call_str);
                }
                return {!result_is_error(res), res, {}};
            });

        registry.register_tool(
            ToolDefinition{
                "browse",
                "Render a JS-heavy HTTP(S) page via the configured Playwright MCP server and return its accessibility snapshot (SSRF-guarded).",
                R"json({"type":"object","properties":{"url":{"type":"string","description":"HTTP or HTTPS URL to browse"}},"required":["url"]})json",
            },
            [mcp = cfg.mcp_invoker](const JsonValue& args, const ToolContext&) -> ToolResult {
                return handle_browse(args, mcp);
            });
    }
}

} // namespace arbiter::core
