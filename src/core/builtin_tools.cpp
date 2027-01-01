#include "core/builtin_tools.h"

#include "ssrf_guard.h"
#include "workspace_map.h"
#include "workspace_root.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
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

std::shared_ptr<std::mutex> edit_file_mutex_for(const std::string& canonical_path) {
    static std::mutex table_mu;
    static std::unordered_map<std::string, std::weak_ptr<std::mutex>> table;
    std::lock_guard<std::mutex> lk(table_mu);
    auto it = table.find(canonical_path);
    if (it != table.end()) {
        if (auto existing = it->second.lock()) return existing;
    }
    auto created = std::make_shared<std::mutex>();
    table[canonical_path] = created;
    if (table.size() > 256) {
        for (auto pit = table.begin(); pit != table.end(); ) {
            if (pit->second.expired()) pit = table.erase(pit);
            else ++pit;
        }
    }
    return created;
}

// Linear-time Thompson NFA regex engine (O(len * states), zero backtracking).
// Immune to catastrophic backtracking (ReDoS) and checks cancellation mid-line.
class LinearRegex {
public:
    static constexpr size_t kMaxPatternLen = 2048;
    static constexpr int    kMaxAstDepth   = 64;
    static constexpr int    kMaxRepeat     = 200;
    static constexpr size_t kMaxStates     = 4096;

    bool compile(std::string_view pattern, bool case_insensitive, std::string& err) {
        states_.clear();
        start_ = -1;
        icase_ = case_insensitive;

        if (pattern.size() > kMaxPatternLen) {
            err = "pattern exceeds maximum length of 2048 characters";
            return false;
        }

        Parser parser(pattern, case_insensitive);
        Node root;
        if (!parser.parse(root, err)) return false;

        Frag frag;
        if (!compile_node(root, frag, err)) return false;

        int match_id = add_nfa_state(State{Kind::Match}, err);
        if (match_id < 0) return false;
        patch(frag.outs, match_id);
        start_ = frag.start;

        visited_.assign(states_.size(), 0);
        gen_ = 0;
        return true;
    }

    bool search(std::string_view line, const ToolContext& ctx, bool& cancelled) {
        if (start_ < 0) return false;
        curr_.clear();
        next_.clear();
        bool matched = false;

        bump_gen();
        add_state(curr_, start_, line, 0, matched);
        if (matched) return true;

        const size_t n = line.size();
        for (size_t pos = 0; pos < n; ++pos) {
            if ((pos & 4095) == 0 && is_cancelled(ctx)) {
                cancelled = true;
                return false;
            }
            bump_gen();
            next_.clear();
            const unsigned char ch = static_cast<unsigned char>(line[pos]);
            for (int id : curr_) {
                if (state_matches_byte(states_[id], ch)) {
                    add_state(next_, states_[id].out, line, pos + 1, matched);
                    if (matched) return true;
                }
            }
            add_state(next_, start_, line, pos + 1, matched);
            if (matched) return true;
            curr_.swap(next_);
        }
        return false;
    }

private:
    using CharBits = std::array<uint64_t, 4>;

    static bool is_word_char(unsigned char c) {
        return std::isalnum(c) != 0 || c == '_';
    }
    static void set_bit(CharBits& b, unsigned char c) {
        b[c >> 6] |= (uint64_t{1} << (c & 63));
    }
    static bool test_bit(const CharBits& b, unsigned char c) {
        return (b[c >> 6] & (uint64_t{1} << (c & 63))) != 0;
    }
    static void set_char(CharBits& b, unsigned char c, bool icase) {
        set_bit(b, c);
        if (icase) {
            set_bit(b, static_cast<unsigned char>(std::tolower(c)));
            set_bit(b, static_cast<unsigned char>(std::toupper(c)));
        }
    }
    static void add_shorthand(CharBits& b, char esc) {
        auto fill = [&](auto pred, bool invert) {
            for (int i = 0; i < 256; ++i) {
                const auto uc = static_cast<unsigned char>(i);
                const bool ok = pred(uc);
                if (invert ? !ok : ok) set_bit(b, uc);
            }
        };
        switch (esc) {
            case 'd': fill([](unsigned char c) { return std::isdigit(c) != 0; }, false); break;
            case 'D': fill([](unsigned char c) { return std::isdigit(c) != 0; }, true);  break;
            case 'w': fill([](unsigned char c) { return is_word_char(c); }, false);      break;
            case 'W': fill([](unsigned char c) { return is_word_char(c); }, true);       break;
            case 's': fill([](unsigned char c) { return std::isspace(c) != 0; }, false); break;
            case 'S': fill([](unsigned char c) { return std::isspace(c) != 0; }, true);  break;
            default: break;
        }
    }

    enum class NodeKind {
        Empty, Literal, Any, CharClass,
        AnchorStart, AnchorEnd, WordBoundary, NonWordBoundary,
        Concat, Alt, Repeat
    };

    struct Node {
        NodeKind kind = NodeKind::Empty;
        unsigned char ch = 0;
        CharBits bits{};
        std::vector<Node> children;
        std::unique_ptr<Node> child;
        int min_rep = 0;
        int max_rep = 0;  // -1 = unbounded
    };

    class Parser {
    public:
        Parser(std::string_view pat, bool icase) : pat_(pat), icase_(icase) {}

        bool parse(Node& out, std::string& err) {
            if (!parse_expr(out, 0, err)) return false;
            if (pos_ != pat_.size()) {
                err = "unexpected ')'";
                return false;
            }
            return true;
        }

    private:
        std::string_view pat_;
        size_t pos_ = 0;
        bool icase_ = false;

        bool parse_expr(Node& out, int depth, std::string& err) {
            if (depth > kMaxAstDepth) {
                err = "regex nesting depth exceeded";
                return false;
            }
            std::vector<Node> branches;
            Node first;
            if (!parse_branch(first, depth, err)) return false;
            branches.push_back(std::move(first));
            while (pos_ < pat_.size() && pat_[pos_] == '|') {
                ++pos_;
                Node next;
                if (!parse_branch(next, depth, err)) return false;
                branches.push_back(std::move(next));
            }
            if (branches.size() == 1) {
                out = std::move(branches[0]);
            } else {
                out.kind = NodeKind::Alt;
                out.children = std::move(branches);
            }
            return true;
        }

        bool parse_branch(Node& out, int depth, std::string& err) {
            std::vector<Node> pieces;
            while (pos_ < pat_.size() && pat_[pos_] != '|' && pat_[pos_] != ')') {
                Node piece;
                if (!parse_piece(piece, depth, err)) return false;
                pieces.push_back(std::move(piece));
            }
            if (pieces.empty()) {
                out.kind = NodeKind::Empty;
            } else if (pieces.size() == 1) {
                out = std::move(pieces[0]);
            } else {
                out.kind = NodeKind::Concat;
                out.children = std::move(pieces);
            }
            return true;
        }

        bool parse_piece(Node& out, int depth, std::string& err) {
            Node atom;
            if (!parse_atom(atom, depth, err)) return false;

            if (pos_ < pat_.size()) {
                int min_r = -1, max_r = -1;
                bool has_quant = false;
                const char c = pat_[pos_];
                if (c == '*') {
                    ++pos_;
                    min_r = 0; max_r = -1; has_quant = true;
                } else if (c == '+') {
                    ++pos_;
                    min_r = 1; max_r = -1; has_quant = true;
                } else if (c == '?') {
                    ++pos_;
                    min_r = 0; max_r = 1; has_quant = true;
                } else if (c == '{') {
                    if (!try_parse_brace_quant(min_r, max_r, has_quant, err)) return false;
                }
                if (has_quant) {
                    if (atom.kind == NodeKind::AnchorStart ||
                        atom.kind == NodeKind::AnchorEnd ||
                        atom.kind == NodeKind::WordBoundary ||
                        atom.kind == NodeKind::NonWordBoundary) {
                        err = "cannot quantify zero-width assertion";
                        return false;
                    }
                    // Accept optional lazy '?' suffix (boolean match is unaffected).
                    if (pos_ < pat_.size() && pat_[pos_] == '?') ++pos_;
                    // Reject stacked quantifiers like a** or a++
                    if (pos_ < pat_.size() &&
                        (pat_[pos_] == '*' || pat_[pos_] == '+' || pat_[pos_] == '?')) {
                        err = "nested quantifier without grouping";
                        return false;
                    }
                    out.kind = NodeKind::Repeat;
                    out.child = std::make_unique<Node>(std::move(atom));
                    out.min_rep = min_r;
                    out.max_rep = max_r;
                    return true;
                }
            }
            out = std::move(atom);
            return true;
        }

        bool try_parse_brace_quant(int& min_r, int& max_r, bool& parsed, std::string& err) {
            const size_t saved = pos_;
            ++pos_;  // consume '{'
            if (pos_ >= pat_.size() || !std::isdigit(static_cast<unsigned char>(pat_[pos_]))) {
                pos_ = saved;
                parsed = false;
                return true;
            }
            int m = 0;
            while (pos_ < pat_.size() && std::isdigit(static_cast<unsigned char>(pat_[pos_]))) {
                m = m * 10 + (pat_[pos_] - '0');
                if (m > kMaxRepeat) {
                    err = "repetition count exceeds limit of 200";
                    return false;
                }
                ++pos_;
            }
            if (pos_ < pat_.size() && pat_[pos_] == '}') {
                ++pos_;
                min_r = m; max_r = m; parsed = true;
                return true;
            }
            if (pos_ < pat_.size() && pat_[pos_] == ',') {
                ++pos_;
                if (pos_ < pat_.size() && pat_[pos_] == '}') {
                    ++pos_;
                    min_r = m; max_r = -1; parsed = true;
                    return true;
                }
                if (pos_ < pat_.size() && std::isdigit(static_cast<unsigned char>(pat_[pos_]))) {
                    int n = 0;
                    while (pos_ < pat_.size() && std::isdigit(static_cast<unsigned char>(pat_[pos_]))) {
                        n = n * 10 + (pat_[pos_] - '0');
                        if (n > kMaxRepeat) {
                            err = "repetition count exceeds limit of 200";
                            return false;
                        }
                        ++pos_;
                    }
                    if (pos_ < pat_.size() && pat_[pos_] == '}') {
                        ++pos_;
                        if (n < m) {
                            err = "invalid repetition range {m,n} with n < m";
                            return false;
                        }
                        min_r = m; max_r = n; parsed = true;
                        return true;
                    }
                }
            }
            pos_ = saved;
            parsed = false;
            return true;
        }

        bool parse_atom(Node& out, int depth, std::string& err) {
            const char c = pat_[pos_];
            if (c == '*' || c == '+' || c == '?') {
                err = std::string("nothing to repeat before '") + c + "'";
                return false;
            }
            if (c == '(') {
                ++pos_;
                if (pos_ < pat_.size() && pat_[pos_] == '?') {
                    if (pos_ + 1 < pat_.size() && pat_[pos_ + 1] == ':') {
                        pos_ += 2;
                    } else {
                        err = "lookaround and inline flag groups '(?...)' are not supported";
                        return false;
                    }
                }
                if (!parse_expr(out, depth + 1, err)) return false;
                if (pos_ >= pat_.size() || pat_[pos_] != ')') {
                    err = "unclosed '('";
                    return false;
                }
                ++pos_;
                return true;
            }
            if (c == '[') {
                return parse_char_class(out, err);
            }
            if (c == '^') {
                ++pos_;
                out.kind = NodeKind::AnchorStart;
                return true;
            }
            if (c == '$') {
                ++pos_;
                out.kind = NodeKind::AnchorEnd;
                return true;
            }
            if (c == '.') {
                ++pos_;
                out.kind = NodeKind::Any;
                return true;
            }
            if (c == '\\') {
                return parse_escape(out, err);
            }
            ++pos_;
            out.kind = NodeKind::Literal;
            out.ch = static_cast<unsigned char>(c);
            return true;
        }

        static int hex_val(char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        }

        bool parse_char_escape(char e, unsigned char& ch, std::string& err) {
            switch (e) {
                case 'n': ch = '\n'; return true;
                case 'r': ch = '\r'; return true;
                case 't': ch = '\t'; return true;
                case 'f': ch = '\f'; return true;
                case 'v': ch = '\v'; return true;
                case '0':
                    if (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '7') {
                        err = "octal escapes are not supported";
                        return false;
                    }
                    ch = '\0';
                    return true;
                case 'x': {
                    if (pos_ + 1 >= pat_.size()) {
                        err = "invalid \\xHH hex escape";
                        return false;
                    }
                    const int hi = hex_val(pat_[pos_]);
                    const int lo = hex_val(pat_[pos_ + 1]);
                    if (hi < 0 || lo < 0) {
                        err = "invalid \\xHH hex escape";
                        return false;
                    }
                    pos_ += 2;
                    ch = static_cast<unsigned char>((hi << 4) | lo);
                    return true;
                }
                default:
                    if (std::isalnum(static_cast<unsigned char>(e))) {
                        err = std::string("unsupported escape sequence '\\") + e + "'";
                        return false;
                    }
                    ch = static_cast<unsigned char>(e);
                    return true;
            }
        }

        bool parse_escape(Node& out, std::string& err) {
            ++pos_;  // consume '\'
            if (pos_ >= pat_.size()) {
                err = "trailing backslash";
                return false;
            }
            const char e = pat_[pos_++];
            if (e >= '1' && e <= '9') {
                err = "backreferences are not supported";
                return false;
            }
            switch (e) {
                case 'd': case 'D': case 'w': case 'W': case 's': case 'S':
                    out.kind = NodeKind::CharClass;
                    out.bits = {};
                    add_shorthand(out.bits, e);
                    return true;
                case 'b':
                    out.kind = NodeKind::WordBoundary;
                    return true;
                case 'B':
                    out.kind = NodeKind::NonWordBoundary;
                    return true;
                default: {
                    unsigned char ch = 0;
                    if (!parse_char_escape(e, ch, err)) return false;
                    out.kind = NodeKind::Literal;
                    out.ch = ch;
                    return true;
                }
            }
        }

        bool parse_class_atom(unsigned char& ch, bool& is_shorthand, char& shorthand, std::string& err) {
            is_shorthand = false;
            if (pat_[pos_] == '\\') {
                ++pos_;
                if (pos_ >= pat_.size()) {
                    err = "unclosed '['";
                    return false;
                }
                const char e = pat_[pos_++];
                switch (e) {
                    case 'd': case 'D': case 'w': case 'W': case 's': case 'S':
                        is_shorthand = true;
                        shorthand = e;
                        return true;
                    case 'b':
                        // Inside `[...]`, `\b` matches backspace (0x08) in ECMAScript.
                        ch = '\b';
                        return true;
                    default:
                        return parse_char_escape(e, ch, err);
                }
            }
            ch = static_cast<unsigned char>(pat_[pos_++]);
            return true;
        }

        bool parse_char_class(Node& out, std::string& err) {
            ++pos_;  // consume '['
            bool negate = false;
            if (pos_ < pat_.size() && pat_[pos_] == '^') {
                negate = true;
                ++pos_;
            }
            CharBits bits{};
            bool any_item = false;
            while (pos_ < pat_.size() && (pat_[pos_] != ']' || !any_item)) {
                if (pat_[pos_] == ']' && !any_item) {
                    err = "empty character class '[]'";
                    return false;
                }
                unsigned char ch1 = 0;
                bool is_sh1 = false;
                char sh1 = 0;
                if (!parse_class_atom(ch1, is_sh1, sh1, err)) return false;
                any_item = true;

                if (is_sh1) {
                    add_shorthand(bits, sh1);
                    continue;
                }
                if (pos_ + 1 < pat_.size() && pat_[pos_] == '-' && pat_[pos_ + 1] != ']') {
                    ++pos_;  // consume '-'
                    unsigned char ch2 = 0;
                    bool is_sh2 = false;
                    char sh2 = 0;
                    if (!parse_class_atom(ch2, is_sh2, sh2, err)) return false;
                    if (is_sh2) {
                        err = "invalid range in character class";
                        return false;
                    }
                    if (ch2 < ch1) {
                        err = "out-of-order character range in '[...]'";
                        return false;
                    }
                    for (int c = ch1; c <= ch2; ++c) {
                        set_char(bits, static_cast<unsigned char>(c), icase_);
                    }
                } else {
                    set_char(bits, ch1, icase_);
                }
            }
            if (pos_ >= pat_.size() || pat_[pos_] != ']') {
                err = "unclosed '['";
                return false;
            }
            ++pos_;  // consume ']'
            if (negate) {
                for (auto& w : bits) w = ~w;
            }
            out.kind = NodeKind::CharClass;
            out.bits = bits;
            return true;
        }
    };

    enum class Kind {
        Match, Epsilon, Split,
        Literal, Any, CharClass,
        AnchorStart, AnchorEnd, WordBoundary, NonWordBoundary
    };

    struct State {
        Kind kind = Kind::Epsilon;
        unsigned char ch = 0;
        CharBits bits{};
        int out = -1;
        int out2 = -1;
    };

    struct Patch {
        int state = -1;
        bool second = false;
    };

    struct Frag {
        int start = -1;
        std::vector<Patch> outs;
    };

    int add_nfa_state(State st, std::string& err) {
        if (states_.size() >= kMaxStates) {
            err = "regex exceeds maximum NFA state limit";
            return -1;
        }
        const int id = static_cast<int>(states_.size());
        states_.push_back(st);
        return id;
    }

    void patch(const std::vector<Patch>& outs, int target) {
        for (const auto& p : outs) {
            if (p.second) states_[p.state].out2 = target;
            else          states_[p.state].out  = target;
        }
    }

    bool compile_node(const Node& node, Frag& out, std::string& err) {
        switch (node.kind) {
            case NodeKind::Empty: {
                int s = add_nfa_state(State{Kind::Epsilon}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::Literal: {
                State st{Kind::Literal};
                st.ch = icase_ ? static_cast<unsigned char>(std::tolower(node.ch)) : node.ch;
                int s = add_nfa_state(st, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::Any: {
                int s = add_nfa_state(State{Kind::Any}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::CharClass: {
                State st{Kind::CharClass};
                st.bits = node.bits;
                int s = add_nfa_state(st, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::AnchorStart: {
                int s = add_nfa_state(State{Kind::AnchorStart}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::AnchorEnd: {
                int s = add_nfa_state(State{Kind::AnchorEnd}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::WordBoundary: {
                int s = add_nfa_state(State{Kind::WordBoundary}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::NonWordBoundary: {
                int s = add_nfa_state(State{Kind::NonWordBoundary}, err);
                if (s < 0) return false;
                out = {s, {{s, false}}};
                return true;
            }
            case NodeKind::Concat: {
                if (node.children.empty()) {
                    Node empty;
                    return compile_node(empty, out, err);
                }
                if (!compile_node(node.children[0], out, err)) return false;
                for (size_t i = 1; i < node.children.size(); ++i) {
                    Frag rhs;
                    if (!compile_node(node.children[i], rhs, err)) return false;
                    patch(out.outs, rhs.start);
                    out.outs = std::move(rhs.outs);
                }
                return true;
            }
            case NodeKind::Alt: {
                if (!compile_node(node.children[0], out, err)) return false;
                for (size_t i = 1; i < node.children.size(); ++i) {
                    Frag rhs;
                    if (!compile_node(node.children[i], rhs, err)) return false;
                    State sp{Kind::Split};
                    sp.out  = out.start;
                    sp.out2 = rhs.start;
                    int sid = add_nfa_state(sp, err);
                    if (sid < 0) return false;
                    out.outs.insert(out.outs.end(), rhs.outs.begin(), rhs.outs.end());
                    out.start = sid;
                }
                return true;
            }
            case NodeKind::Repeat: {
                if (node.min_rep == 1 && node.max_rep == -1) {
                    // Compact '+' compilation (1 copy of child).
                    Frag f;
                    if (!compile_node(*node.child, f, err)) return false;
                    State sp{Kind::Split};
                    sp.out = f.start;
                    int sid = add_nfa_state(sp, err);
                    if (sid < 0) return false;
                    patch(f.outs, sid);
                    out = {f.start, {{sid, true}}};
                    return true;
                }
                std::vector<Frag> seq;
                for (int i = 0; i < node.min_rep; ++i) {
                    Frag f;
                    if (!compile_node(*node.child, f, err)) return false;
                    seq.push_back(std::move(f));
                }
                if (node.max_rep == -1) {
                    Frag f;
                    if (!compile_node(*node.child, f, err)) return false;
                    State sp{Kind::Split};
                    sp.out = f.start;
                    int sid = add_nfa_state(sp, err);
                    if (sid < 0) return false;
                    patch(f.outs, sid);
                    seq.push_back(Frag{sid, {{sid, true}}});
                } else {
                    for (int i = node.min_rep; i < node.max_rep; ++i) {
                        Frag f;
                        if (!compile_node(*node.child, f, err)) return false;
                        State sp{Kind::Split};
                        sp.out = f.start;
                        int sid = add_nfa_state(sp, err);
                        if (sid < 0) return false;
                        f.outs.push_back({sid, true});
                        seq.push_back(Frag{sid, std::move(f.outs)});
                    }
                }
                if (seq.empty()) {
                    Node empty;
                    return compile_node(empty, out, err);
                }
                out = std::move(seq[0]);
                for (size_t i = 1; i < seq.size(); ++i) {
                    patch(out.outs, seq[i].start);
                    out.outs = std::move(seq[i].outs);
                }
                return true;
            }
        }
        return false;
    }

    void bump_gen() {
        if (gen_ == std::numeric_limits<int>::max()) {
            std::fill(visited_.begin(), visited_.end(), 0);
            gen_ = 1;
        } else {
            ++gen_;
        }
    }

    bool state_matches_byte(const State& st, unsigned char ch) const {
        switch (st.kind) {
            case Kind::Literal:
                return icase_
                    ? (static_cast<unsigned char>(std::tolower(ch)) == st.ch)
                    : (ch == st.ch);
            case Kind::Any:
                return ch != '\n';
            case Kind::CharClass:
                return test_bit(st.bits, ch);
            default:
                return false;
        }
    }

    void add_state(std::vector<int>& list,
                   int start_id,
                   std::string_view line,
                   size_t pos,
                   bool& matched) {
        stack_.clear();
        stack_.push_back(start_id);
        while (!stack_.empty()) {
            const int id = stack_.back();
            stack_.pop_back();
            if (id < 0 || visited_[id] == gen_) continue;
            visited_[id] = gen_;
            const State& st = states_[id];
            switch (st.kind) {
                case Kind::Match:
                    matched = true;
                    return;
                case Kind::Epsilon:
                    stack_.push_back(st.out);
                    break;
                case Kind::Split:
                    stack_.push_back(st.out2);
                    stack_.push_back(st.out);
                    break;
                case Kind::AnchorStart:
                    if (pos == 0) stack_.push_back(st.out);
                    break;
                case Kind::AnchorEnd:
                    if (pos == line.size()) stack_.push_back(st.out);
                    break;
                case Kind::WordBoundary:
                case Kind::NonWordBoundary: {
                    const bool left  = (pos > 0) && is_word_char(static_cast<unsigned char>(line[pos - 1]));
                    const bool right = (pos < line.size()) && is_word_char(static_cast<unsigned char>(line[pos]));
                    const bool is_b  = (left != right);
                    if ((st.kind == Kind::WordBoundary) ? is_b : !is_b) {
                        stack_.push_back(st.out);
                    }
                    break;
                }
                case Kind::Literal:
                case Kind::Any:
                case Kind::CharClass:
                    list.push_back(id);
                    break;
            }
        }
    }

    std::vector<State> states_;
    int start_ = -1;
    bool icase_ = false;
    std::vector<int> curr_;
    std::vector<int> next_;
    std::vector<int> stack_;
    std::vector<int> visited_;
    int gen_ = 0;
};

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

    auto read_checked = [&](std::string& out_content, std::string& out_err) -> bool {
        if (path_has_symlink_component(fs::path(root), rel_path)) {
            out_err = "ERR: refusing to edit through symlink: " + rel;
            return false;
        }
        std::error_code ec;
        const auto sym_st = fs::symlink_status(candidate, ec);
        if (ec || sym_st.type() == fs::file_type::not_found) {
            out_err = "ERR: file not found: " + rel;
            return false;
        }
        if (sym_st.type() == fs::file_type::symlink) {
            out_err = "ERR: refusing to edit through symlink: " + rel;
            return false;
        }
        if (sym_st.type() != fs::file_type::regular) {
            out_err = "ERR: edit target is not a regular file: " + rel;
            return false;
        }
        const auto file_size = fs::file_size(candidate, ec);
        if (ec) {
            out_err = "ERR: cannot stat file: " + rel;
            return false;
        }
        if (file_size > kMaxWriteBytes) {
            out_err = "ERR: file exceeds 10 MiB edit cap: " + rel;
            return false;
        }
        std::ifstream in(candidate, std::ios::binary);
        if (!in) {
            out_err = "ERR: cannot open file: " + rel;
            return false;
        }
        out_content.assign(static_cast<size_t>(file_size), '\0');
        if (file_size > 0) {
            in.read(out_content.data(), static_cast<std::streamsize>(file_size));
            out_content.resize(static_cast<size_t>(in.gcount()));
        }
        // Bounded read of any trailing bytes if the file grew concurrently during read.
        char chunk[8192];
        while (in) {
            const size_t remaining = kMaxWriteBytes - out_content.size();
            const size_t to_read = std::min(sizeof(chunk), remaining + 1);
            in.read(chunk, static_cast<std::streamsize>(to_read));
            const size_t got = static_cast<size_t>(in.gcount());
            if (got == 0) break;
            if (got > remaining) {
                out_err = "ERR: file exceeds 10 MiB edit cap: " + rel;
                return false;
            }
            out_content.append(chunk, got);
        }
        return true;
    };

    auto file_mu = edit_file_mutex_for(candidate.string());
    std::unique_lock<std::mutex> file_lock(*file_mu);

    std::string content;
    std::string read_err;
    if (!read_checked(content, read_err)) {
        return {false, read_err, {}};
    }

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

    // Check expanded output size with overflow-safe arithmetic before allocating.
    size_t expanded_size = content.size();
    if (new_str.size() > old_str.size()) {
        const size_t delta = new_str.size() - old_str.size();
        const size_t headroom = kMaxWriteBytes - content.size();
        if (count > headroom / delta) {
            return {false,
                    "ERR: edit_file result exceeds 10 MiB write cap: " + rel,
                    {}};
        }
        expanded_size = content.size() + count * delta;
    } else {
        expanded_size = content.size() - count * (old_str.size() - new_str.size());
    }

    std::string updated;
    updated.reserve(expanded_size);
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
        // Never hold the per-file lock across blocking user confirmation UI.
        file_lock.unlock();
        const bool approved = confirm(req);
        if (!approved) {
            return {false, "ERR: user declined edit to " + rel, {}};
        }
        file_lock.lock();
        std::string current_content;
        std::string reread_err;
        if (!read_checked(current_content, reread_err)) {
            return {false, reread_err, {}};
        }
        if (current_content != content) {
            return {false,
                    "ERR: file changed on disk during edit_file; re-read and retry: " + rel,
                    {}};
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

    LinearRegex re;
    if (!fixed_strings) {
        std::string re_err;
        if (!re.compile(pattern, case_insensitive, re_err)) {
            return {false, "ERR: invalid regex: " + re_err, {}};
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
        return re.search(line, ctx, cancelled);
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
            if (is_cancelled(ctx)) {
                cancelled = true;
                return false;
            }
            ++line_no;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const bool matched = line_matches(line);
            if (cancelled) return false;
            if (matched) {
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

std::string extract_playwright_page_url(const std::string& output) {
    std::istringstream ss(output);
    std::string line;
    while (std::getline(ss, line)) {
        size_t pos = 0;
        while (pos < line.size() &&
               (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '-' || line[pos] == '*')) {
            ++pos;
        }
        static constexpr std::string_view kPrefix = "Page URL:";
        if (line.size() - pos >= kPrefix.size() &&
            std::equal(kPrefix.begin(), kPrefix.end(), line.begin() + static_cast<std::ptrdiff_t>(pos),
                       [](char a, char b) {
                           return std::tolower(static_cast<unsigned char>(a)) ==
                                  std::tolower(static_cast<unsigned char>(b));
                       })) {
            std::string val = line.substr(pos + kPrefix.size());
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(0, 1);
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r')) {
                val.pop_back();
            }
            return val;
        }
    }
    return {};
}

bool verify_navigated_url_ssrf(const std::string& mcp_output, std::string& blocked_err) {
    const std::string page_url = extract_playwright_page_url(mcp_output);
    if (page_url.empty() || page_url == "about:blank") return true;
    if (auto reject = ssrf_preflight_url(page_url); !reject.empty()) {
        blocked_err = "ERR: refused — navigated page URL '" + page_url +
                      "' blocked: " + reject + " (SSRF guard)";
        return false;
    }
    return true;
}

struct BrowseLock {
    std::mutex mu;
    std::condition_variable cv;
    bool busy = false;
};

ToolResult handle_browse(const JsonValue& args,
                         const ToolContext& ctx,
                         const MCPInvoker& mcp,
                         BrowseLock& browse_lock) {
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

    if (is_cancelled(ctx)) return {false, "ERR: request cancelled", {}};

    // Serialize navigate + snapshot within this session's browser instance,
    // waking immediately on completion while polling cancellation every 10 ms.
    {
        std::unique_lock<std::mutex> lk(browse_lock.mu);
        while (browse_lock.busy) {
            if (is_cancelled(ctx)) return {false, "ERR: request cancelled", {}};
            browse_lock.cv.wait_for(lk, std::chrono::milliseconds(10),
                                    [&] { return !browse_lock.busy; });
        }
        if (is_cancelled(ctx)) return {false, "ERR: request cancelled", {}};
        browse_lock.busy = true;
    }
    struct BrowseUnlockGuard {
        BrowseLock& lock;
        ~BrowseUnlockGuard() {
            {
                std::lock_guard<std::mutex> lk(lock.mu);
                lock.busy = false;
            }
            lock.cv.notify_one();
        }
    } browse_guard{browse_lock};

    JsonValue nav_obj(JsonValue::Value{JsonObject{{"url", jstr(url)}}});
    const std::string nav_res =
        mcp("call", "playwright browser_navigate " + json_serialize(nav_obj));
    if (result_is_error(nav_res)) {
        return {false, nav_res, {}};
    }

    std::string blocked_err;
    if (!verify_navigated_url_ssrf(nav_res, blocked_err)) {
        mcp("call", R"json(playwright browser_navigate {"url":"about:blank"})json");
        return {false, blocked_err, {}};
    }

    const std::string snap = mcp("call", "playwright browser_snapshot");
    if (result_is_error(snap)) {
        return {false, snap, {}};
    }
    if (!verify_navigated_url_ssrf(snap, blocked_err)) {
        mcp("call", R"json(playwright browser_navigate {"url":"about:blank"})json");
        return {false, blocked_err, {}};
    }
    return {true, snap, {}};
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

        auto browse_lock = std::make_shared<BrowseLock>();
        registry.register_tool(
            ToolDefinition{
                "browse",
                "Render a JS-heavy HTTP(S) page via the configured Playwright MCP server and return its accessibility snapshot (SSRF-guarded).",
                R"json({"type":"object","properties":{"url":{"type":"string","description":"HTTP or HTTPS URL to browse"}},"required":["url"]})json",
            },
            [mcp = cfg.mcp_invoker, browse_lock](const JsonValue& args, const ToolContext& ctx) -> ToolResult {
                return handle_browse(args, ctx, mcp, *browse_lock);
            });
    }
}

} // namespace arbiter::core
