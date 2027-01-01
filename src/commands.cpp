// arbiter/src/commands.cpp — Host command primitives (fetch, exec, write, scratchpad memory)
#include "commands.h"
#include "ssrf_guard.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <curl/curl.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>

extern char** environ;

namespace fs = std::filesystem;

namespace arbiter {

namespace {

thread_local CancelPollFn tl_cancel_poll;

} // namespace

CommandCancelScope::CommandCancelScope(CancelPollFn fn) : prev_(tl_cancel_poll) {
    tl_cancel_poll = std::move(fn);
}
CommandCancelScope::~CommandCancelScope() {
    tl_cancel_poll = std::move(prev_);
}
bool command_dispatch_cancelled() {
    return static_cast<bool>(tl_cancel_poll) && tl_cancel_poll();
}

// ---------------------------------------------------------------------------
// html_to_text — strip tags and boilerplate, return readable text
// ---------------------------------------------------------------------------

static std::string html_to_text(const std::string& html) {
    std::string out;
    out.reserve(html.size() / 2);

    size_t i = 0;
    const size_t n = html.size();
    const char* const data = html.data();

    auto skip_block = [&](const char* close_tag) {
        size_t pos = html.find(close_tag, i);
        i = (pos == std::string::npos) ? n : pos + std::strlen(close_tag);
    };

    bool last_was_space = true;

    auto is_plain = [](unsigned char c) {
        return c > ' ' && c != '<' && c != '&' && c != 127;
    };

    while (i < n) {
        if (is_plain(static_cast<unsigned char>(data[i]))) {
            size_t j = i + 1;
            while (j < n && is_plain(static_cast<unsigned char>(data[j]))) ++j;
            out.append(data + i, j - i);
            last_was_space = false;
            i = j;
            continue;
        }

        if (html[i] == '<') {
            size_t j = i + 1;
            while (j < n && html[j] == ' ') ++j;
            auto tag_is = [&](const char* t) {
                size_t tl = std::strlen(t);
                return n - j >= tl &&
                       ::strncasecmp(html.c_str() + j, t, tl) == 0 &&
                       (j + tl >= n || html[j + tl] == '>' || html[j + tl] == ' ');
            };
            if (tag_is("script") || tag_is("style") || tag_is("noscript")) {
                size_t close = html.find('>', i);
                if (close != std::string::npos) i = close + 1;
                if (tag_is("script"))   { skip_block("</script>");   continue; }
                if (tag_is("style"))    { skip_block("</style>");    continue; }
                if (tag_is("noscript")) { skip_block("</noscript>"); continue; }
            }
            bool block = tag_is("p")  || tag_is("/p")  ||
                         tag_is("br") || tag_is("li")  ||
                         tag_is("h1") || tag_is("h2")  || tag_is("h3") ||
                         tag_is("h4") || tag_is("h5")  || tag_is("h6") ||
                         tag_is("div") || tag_is("/div") ||
                         tag_is("tr") || tag_is("td")  || tag_is("th");
            while (i < n && html[i] != '>') ++i;
            if (i < n) ++i;
            if (block && !out.empty() && out.back() != '\n') {
                out += '\n';
                last_was_space = true;
            }
        } else if (html[i] == '&') {
            if (n - i >= 4 && html.substr(i, 4) == "&lt;")       { out += '<'; i += 4; }
            else if (n - i >= 4 && html.substr(i, 4) == "&gt;")  { out += '>'; i += 4; }
            else if (n - i >= 5 && html.substr(i, 5) == "&amp;") { out += '&'; i += 5; }
            else if (n - i >= 6 && html.substr(i, 6) == "&nbsp;"){ out += ' '; i += 6; last_was_space = true; }
            else { out += html[i++]; last_was_space = false; }
        } else {
            char c = html[i++];
            if (c == '\r') continue;
            bool is_ws = (c == ' ' || c == '\t' || c == '\n');
            if (is_ws) {
                if (!last_was_space && !out.empty()) {
                    out += (c == '\n') ? '\n' : ' ';
                    last_was_space = true;
                }
            } else {
                out += c;
                last_was_space = false;
            }
        }
    }

    std::string compressed;
    compressed.reserve(out.size());
    int consecutive_newlines = 0;
    for (char c : out) {
        if (c == '\n') {
            ++consecutive_newlines;
            if (consecutive_newlines <= 2) compressed += c;
        } else {
            consecutive_newlines = 0;
            compressed += c;
        }
    }

    return compressed;
}

// ---------------------------------------------------------------------------
// cmd_fetch  (libcurl — no shell invocation)
// ---------------------------------------------------------------------------

namespace {
struct FetchBuffer {
    std::string data;
    size_t      max_size = 512 * 1024;
};

static size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* buf = static_cast<FetchBuffer*>(userdata);
    size_t bytes = size * nmemb;
    if (buf->data.size() + bytes > buf->max_size) return 0;
    buf->data.append(ptr, bytes);
    return bytes;
}

static curl_socket_t safe_opensocket_cb(void* clientp, curlsocktype purpose,
                                        struct curl_sockaddr* addr) {
    return ::arbiter::ssrf_safe_opensocket(clientp, purpose, addr);
}
static std::string preflight_ssrf_check(const std::string& url) {
    return ::arbiter::ssrf_preflight_url(url);
}
} // namespace

FetchedResource cmd_fetch_bytes(const std::string& url, int64_t max_bytes) {
    FetchedResource r;

    if (max_bytes <= 0) {
        r.error = "max_bytes must be positive";
        return r;
    }

    const bool is_http  = url.size() >= 7 && url.compare(0, 7, "http://")  == 0;
    const bool is_https = url.size() >= 8 && url.compare(0, 8, "https://") == 0;
    if (!is_http && !is_https) {
        r.error = "URL must start with http:// or https://";
        return r;
    }

    if (auto reject = preflight_ssrf_check(url); !reject.empty()) {
        r.error = "refused — " + reject + " (SSRF guard)";
        return r;
    }

    CURL* curl = curl_easy_init();
    if (!curl) { r.error = "failed to initialize curl"; return r; }

    auto header_cb = +[](char* buf, size_t sz, size_t n, void* ud) -> size_t {
        size_t total = sz * n;
        auto* out = static_cast<std::string*>(ud);
        if (total >= 14 && (
                strncasecmp(buf, "Content-Type:", 13) == 0)) {
            const char* v = buf + 13;
            size_t vl = total - 13;
            while (vl > 0 && (*v == ' ' || *v == '\t')) { ++v; --vl; }
            size_t end = 0;
            while (end < vl && v[end] != ';' && v[end] != '\r' &&
                   v[end] != '\n') ++end;
            out->assign(v, end);
            for (auto& c : *out)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        return total;
    };

    FetchBuffer buf;
    buf.max_size = static_cast<size_t>(max_bytes);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &r.content_type);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                     static_cast<curl_off_t>(max_bytes));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, safe_opensocket_cb);
#if CURL_AT_LEAST_VERSION(7, 85, 0)
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res == CURLE_COULDNT_CONNECT) {
        r.error = "refused — target resolved to a private, loopback, or "
                  "link-local address (SSRF guard)";
        return r;
    }
    if (res == CURLE_FILESIZE_EXCEEDED) {
        r.error = "response exceeds size cap of " +
                  std::to_string(max_bytes) + " bytes";
        return r;
    }
    if (res != CURLE_OK) {
        r.error = curl_easy_strerror(res);
        return r;
    }
    if (http_code < 200 || http_code >= 300) {
        r.error = "HTTP " + std::to_string(http_code);
        return r;
    }

    r.ok         = true;
    r.body       = std::move(buf.data);
    r.byte_count = static_cast<int64_t>(r.body.size());
    return r;
}

std::string base64_encode(const std::string& bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    if (bytes.empty()) return out;
    out.reserve(((bytes.size() + 2) / 3) * 4);

    size_t i = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    const size_t n = bytes.size();

    while (i + 3 <= n) {
        uint32_t v = (uint32_t(p[i]) << 16) | (uint32_t(p[i + 1]) << 8) |
                     uint32_t(p[i + 2]);
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        out.push_back(kAlphabet[(v >> 6)  & 0x3F]);
        out.push_back(kAlphabet[ v        & 0x3F]);
        i += 3;
    }
    if (i < n) {
        uint32_t v = uint32_t(p[i]) << 16;
        if (i + 1 < n) v |= uint32_t(p[i + 1]) << 8;
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        if (i + 1 < n) {
            out.push_back(kAlphabet[(v >> 6) & 0x3F]);
            out.push_back('=');
        } else {
            out.push_back('=');
            out.push_back('=');
        }
    }
    return out;
}

std::string cmd_fetch(const std::string& url) {
    const bool is_http  = url.size() >= 7 && url.compare(0, 7, "http://")  == 0;
    const bool is_https = url.size() >= 8 && url.compare(0, 8, "https://") == 0;
    if (!is_http && !is_https)
        return "ERR: URL must start with http:// or https://";

    if (auto reject = preflight_ssrf_check(url); !reject.empty())
        return "ERR: refused — " + reject + " (SSRF guard)";

    CURL* curl = curl_easy_init();
    if (!curl) return "ERR: failed to initialize curl";

    FetchBuffer buf;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, static_cast<long>(512 * 1024));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, safe_opensocket_cb);
#if CURL_AT_LEAST_VERSION(7, 85, 0)
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    CURLcode res = curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    if (res == CURLE_COULDNT_CONNECT)
        return "ERR: refused — target resolved to a private, loopback, or "
               "link-local address (SSRF guard)";
    if (res != CURLE_OK)
        return std::string("ERR: ") + curl_easy_strerror(res);

    return html_to_text(buf.data);
}

// ---------------------------------------------------------------------------
// cmd_exec — argv by default; a shell only after confirmation
// ---------------------------------------------------------------------------

namespace {

std::string ascii_lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return s;
}

std::string exec_basename(const std::string& path) {
    const auto slash = path.find_last_of('/');
    return ascii_lower_copy(slash == std::string::npos ? path
                                                       : path.substr(slash + 1));
}

bool is_unquoted_shell_meta(char c) {
    switch (c) {
        case '|': case '&': case ';': case '<': case '>':
        case '`': case '$': case '(': case ')': case '\\':
        case '*': case '?': case '[': case '{':
        case '\n': case '\r':
            return true;
        default:
            return false;
    }
}

enum class ExecParse { Argv, NeedsShell };

ExecParse parse_exec_argv(const std::string& cmd, std::vector<std::string>& argv) {
    argv.clear();
    const size_t n = cmd.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && (cmd[i] == ' ' || cmd[i] == '\t')) ++i;
        if (i >= n) break;
        if (cmd[i] == '#' || cmd[i] == '~') return ExecParse::NeedsShell;

        std::string word;
        bool started = false;
        while (i < n && cmd[i] != ' ' && cmd[i] != '\t') {
            const char c = cmd[i];
            if (c == '\'') {
                started = true;
                ++i;
                bool closed = false;
                while (i < n) {
                    if (cmd[i] == '\'') { ++i; closed = true; break; }
                    word.push_back(cmd[i]);
                    ++i;
                }
                if (!closed) return ExecParse::NeedsShell;
                continue;
            }
            if (c == '"') {
                started = true;
                ++i;
                bool closed = false;
                while (i < n) {
                    if (cmd[i] == '"') { ++i; closed = true; break; }
                    const char d = cmd[i];
                    if (d == '$' || d == '`' || d == '\\' || d == '\n' || d == '\r')
                        return ExecParse::NeedsShell;
                    word.push_back(d);
                    ++i;
                }
                if (!closed) return ExecParse::NeedsShell;
                continue;
            }
            if (is_unquoted_shell_meta(c)) return ExecParse::NeedsShell;
            started = true;
            word.push_back(c);
            ++i;
        }
        if (started) argv.push_back(std::move(word));
    }
    return argv.empty() ? ExecParse::NeedsShell : ExecParse::Argv;
}

bool name_is(const std::string& base, const char* name) {
    const size_t n = std::strlen(name);
    if (base.size() < n || base.compare(0, n, name) != 0) return false;
    if (base.size() == n) return true;
    const char c = base[n];
    return (c >= '0' && c <= '9') || c == '.' || c == '-';
}

bool short_cluster_has(const std::string& arg, char bit) {
    if (arg.size() < 2 || arg[0] != '-' || arg[1] == '-') return false;
    return arg.find(bit) != std::string::npos;
}

bool is_shell_basename(const std::string& base) {
    return name_is(base, "sh") || name_is(base, "bash") || name_is(base, "dash") ||
           name_is(base, "zsh") || name_is(base, "ksh") || name_is(base, "mksh") ||
           name_is(base, "ash") || name_is(base, "csh") || name_is(base, "tcsh") ||
           name_is(base, "fish");
}

bool is_awk_basename(const std::string& base) {
    return base == "awk" || base == "gawk" || base == "nawk" || base == "mawk" ||
           name_is(base, "gawk") || name_is(base, "nawk") || name_is(base, "mawk");
}

bool is_interpreter_basename(const std::string& base) {
    if (is_shell_basename(base) || is_awk_basename(base)) return true;
    if (name_is(base, "python") || name_is(base, "pypy") ||
        name_is(base, "perl") || name_is(base, "ruby") ||
        name_is(base, "node") || base == "nodejs" ||
        name_is(base, "php") || name_is(base, "lua") || name_is(base, "luajit") ||
        name_is(base, "deno") || name_is(base, "bun") ||
        base == "osascript" ||
        name_is(base, "tclsh") || base == "wish" ||
        base == "rscript" || name_is(base, "julia") ||
        base == "elixir" || base == "erl" || base == "escript" ||
        base == "guile" || base == "racket" || base == "scheme" ||
        base == "pwsh" || base == "powershell" ||
        base == "groovy" || name_is(base, "dart"))
        return true;
    return false;
}

bool is_version_query(const std::string& base, const std::vector<std::string>& argv) {
    if (argv.size() < 2) return false;
    const bool v_is_version = !is_shell_basename(base) && !is_awk_basename(base) &&
                              !name_is(base, "python") && !name_is(base, "pypy");
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string a = ascii_lower_copy(argv[i]);
        if (a == "--version" || a == "--help" || a == "--usage" || a == "-V")
            continue;
        if (a == "-v" && v_is_version) continue;
        return false;
    }
    return true;
}

bool is_eval_payload_flag(const std::string& a) {
    if (a == "-c" || a == "-e" || a == "-r" || a == "-m") return true;
    if (a.rfind("--eval", 0) == 0 || a.rfind("--command", 0) == 0 ||
        a.rfind("--source", 0) == 0 || a.rfind("--module", 0) == 0 ||
        a.rfind("--execute", 0) == 0)
        return true;
    if (a.size() > 2 && a[0] == '-' && a[1] != '-' &&
        (a[1] == 'c' || a[1] == 'e' || a[1] == 'r') && a[2] != '-')
        return true;
    return false;
}

bool interpreter_runs_program(const std::vector<std::string>& argv) {
    if (argv.empty()) return true;
    const std::string base = exec_basename(argv[0]);
    if (!is_interpreter_basename(base)) return false;
    if (is_version_query(base, argv)) return false;

    if (is_awk_basename(base)) return true;
    if (is_shell_basename(base)) return argv.size() > 1;

    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string a = ascii_lower_copy(argv[i]);
        if (a.empty()) continue;
        if (is_eval_payload_flag(a)) return true;
        if (a == "-" || a[0] != '-') return true;
    }
    return false;
}

bool is_env_assignment(const std::string& a) {
    if (a.empty() || a[0] == '-' || a[0] == '=') return false;
    return a.find('=') != std::string::npos;
}

bool unwrap_env(const std::vector<std::string>& argv, std::vector<std::string>& out) {
    size_t i = 1;
    while (i < argv.size()) {
        const std::string& raw = argv[i];
        const std::string a = ascii_lower_copy(raw);
        if (a == "--") { ++i; break; }
        if (a == "-s" || a == "--split-string" || a.rfind("--split-string=", 0) == 0)
            return false;
        if (a == "-i" || a == "--ignore-environment" || a == "-" ||
            a == "-0" || a == "--null" ||
            a == "-v" || a == "--debug" ||
            a == "--help" || a == "--version") {
            ++i;
            continue;
        }
        if (a == "-u" || a == "--unset" || a == "-C" || a == "--chdir" ||
            a == "--argv0" || a == "-P" || a == "--default-signal" ||
            a == "--ignore-signal" || a == "--block-signal") {
            if (i + 1 >= argv.size()) return false;
            i += 2;
            continue;
        }
        if (a.rfind("--unset=", 0) == 0 || a.rfind("--chdir=", 0) == 0 ||
            a.rfind("--argv0=", 0) == 0 || a.rfind("--default-signal=", 0) == 0 ||
            a.rfind("--ignore-signal=", 0) == 0 || a.rfind("--block-signal=", 0) == 0) {
            ++i;
            continue;
        }
        if (a.size() > 2 && a[0] == '-' && a[1] != '-' &&
            (a[1] == 'u' || a[1] == 'C' || a[1] == 'P')) {
            ++i;
            continue;
        }
        if (a.size() > 2 && a[0] == '-' && a[1] == 'S') return false;
        if (!a.empty() && a[0] == '-') return false;
        if (is_env_assignment(raw)) { ++i; continue; }
        break;
    }
    if (i >= argv.size()) return false;
    out.clear();
    for (; i < argv.size(); ++i) out.push_back(argv[i]);
    return !out.empty() && !out[0].empty();
}

bool go_run_executes(const std::vector<std::string>& argv) {
    if (argv.empty() || exec_basename(argv[0]) != "go") return false;
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (a == "-C") {
            ++i;
            continue;
        }
        if (a.rfind("-C=", 0) == 0) continue;
        if (!a.empty() && a[0] == '-') continue;
        return a == "run";
    }
    return false;
}

bool argv_is_destructive(const std::vector<std::string>& argv) {
    if (argv.empty()) return true;

    std::vector<std::string> cur = argv;
    for (int depth = 0; depth < 4; ++depth) {
        if (exec_basename(cur[0]) != "env") break;
        std::vector<std::string> next;
        if (!unwrap_env(cur, next)) return true;
        cur = std::move(next);
    }
    if (exec_basename(cur[0]) == "env") return true;

    const std::string base = exec_basename(cur[0]);

    static const char* kAlways[] = {
        "rm", "rmdir", "unlink", "shred", "truncate", "dd",
        "sudo", "doas", "su", "chmod", "chown", "chgrp",
        "wipefs", "fdisk", "parted", "tee",
        "xargs", "nice", "nohup", "stdbuf", "ionice", "busybox",
    };
    for (const char* name : kAlways) {
        if (base == name) return true;
    }
    if (base.rfind("mkfs", 0) == 0) return true;

    if (interpreter_runs_program(cur)) return true;
    if (go_run_executes(cur)) return true;

    if (base == "curl" || base == "wget") {
        for (size_t i = 1; i < cur.size(); ++i) {
            const std::string a = ascii_lower_copy(cur[i]);
            if (a == "-o" || a == "-O" || a == "--output" ||
                a.rfind("--output=", 0) == 0 ||
                (a.size() > 2 && a[0] == '-' && (a[1] == 'o' || a[1] == 'O') && a[2] != '-'))
                return true;
        }
    }

    if (base == "find") {
        for (size_t i = 1; i < cur.size(); ++i) {
            const std::string a = ascii_lower_copy(cur[i]);
            if (a == "-delete" || a == "-exec" || a == "-execdir" ||
                a == "-ok" || a == "-okdir" || a == "-fprint" ||
                a == "-fls" || a == "-fprintf")
                return true;
        }
    }

    if (base == "git") {
        size_t i = 1;
        while (i < cur.size()) {
            const std::string a = ascii_lower_copy(cur[i]);
            if (a == "-c" || a == "-C" || a == "--git-dir" || a == "--work-tree") {
                i += 2;
                continue;
            }
            if (a.rfind("-c", 0) == 0 || a.rfind("--git-dir=", 0) == 0 ||
                a.rfind("--work-tree=", 0) == 0) {
                ++i;
                continue;
            }
            if (!a.empty() && a[0] == '-') { ++i; continue; }
            break;
        }
        if (i >= cur.size()) return false;
        const std::string sub = ascii_lower_copy(cur[i]);
        for (size_t j = i + 1; j < cur.size(); ++j) {
            const std::string a = ascii_lower_copy(cur[j]);
            if (sub == "reset" && a == "--hard") return true;
            if (sub == "clean" &&
                (a == "--force" || a.rfind("--force", 0) == 0 || short_cluster_has(a, 'f')))
                return true;
            if (sub == "push" &&
                (a == "-f" || a == "--force" || a.rfind("--force", 0) == 0 ||
                 short_cluster_has(a, 'f')))
                return true;
            if (sub == "branch" && (a == "-d" || a == "-D" || a == "--delete"))
                return true;
            if (sub == "checkout" && a == "--") return true;
            if (sub == "restore" && a == ".") return true;
        }
    }
    return false;
}

std::string capture_spawn(const std::vector<std::string>& argv) {
    static constexpr size_t kMaxOutput = 32768;
    if (argv.empty() || argv[0].empty()) return "ERR: empty command";

    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0)
        return std::string("ERR: pipe failed: ") + std::strerror(errno);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0 ||
        posix_spawnattr_init(&attr) != 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return "ERR: posix_spawn init failed";
    }
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& arg : argv)
        cargv.push_back(const_cast<char*>(arg.c_str()));
    cargv.push_back(nullptr);

    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, cargv[0], &actions, &attr,
                                  cargv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        return std::string("ERR: exec failed: ") + std::strerror(rc);
    }

    std::string output;
    output.reserve(4096);
    char buf[4096];
    bool truncated = false;
    bool cancelled = false;
    for (;;) {
        if (command_dispatch_cancelled()) {
            ::kill(-pid, SIGKILL);
            cancelled = true;
            break;
        }
        struct pollfd pfd{};
        pfd.fd = fds[0];
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        const ssize_t n = ::read(fds[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        output.append(buf, static_cast<size_t>(n));
        if (output.size() > kMaxOutput) {
            output.resize(kMaxOutput);
            output += "\n... [truncated at 32 KB]";
            truncated = true;
            ::kill(-pid, SIGKILL);
            break;
        }
    }
    ::close(fds[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    while (!output.empty() && output.back() == '\n')
        output.pop_back();
    if (cancelled) {
        if (output.empty()) output = "ERR: request cancelled";
        else output += "\nERR: request cancelled";
        return output;
    }
    if (output.empty()) output = "(no output)";
    if (!truncated) {
        if (WIFEXITED(status)) {
            const int code = WEXITSTATUS(status);
            if (code != 0)
                output += "\n[exit " + std::to_string(code) + "]";
        } else if (WIFSIGNALED(status)) {
            output += "\n[exit signal " + std::to_string(WTERMSIG(status)) + "]";
        }
    }
    return output;
}

}  // namespace

std::string cmd_exec(const std::string& command, bool confirmed) {
    if (command.empty() ||
        command.find_first_not_of(" \t") == std::string::npos)
        return "ERR: empty command";

    std::vector<std::string> argv;
    const bool needs_shell = parse_exec_argv(command, argv) == ExecParse::NeedsShell;
    const bool destructive = needs_shell || argv_is_destructive(argv);
    if (!confirmed && destructive)
        return "ERR: destructive command blocked — requires confirmation";

    if (needs_shell) {
        return capture_spawn({"/bin/sh", "-c", command + " 2>&1"});
    }
    return capture_spawn(argv);
}

bool is_destructive_exec(const std::string& cmd) {
    if (cmd.empty()) return false;
    std::vector<std::string> argv;
    if (parse_exec_argv(cmd, argv) == ExecParse::NeedsShell) return true;
    return argv_is_destructive(argv);
}

// ---------------------------------------------------------------------------
// cmd_write
// ---------------------------------------------------------------------------

std::string cmd_write(const std::string& path, const std::string& content,
                      std::string_view workspace_root) {
    if (path.empty()) return "ERR: empty path";
    if (path.size() > 1024) return "ERR: path too long";
    if (path.find('\0') != std::string::npos) return "ERR: null byte in path";
    if (path.find('\\') != std::string::npos) return "ERR: backslash in path";
    for (unsigned char c : path) {
        if (c < 0x20) return "ERR: control byte in path";
    }
    if (content.size() > kMaxWriteBytes)
        return "ERR: write exceeds 10 MiB cap";

    std::string root_err;
    const std::string root_str =
        canonical_workspace_root(workspace_root, &root_err);
    if (root_str.empty()) {
        return "ERR: " + (root_err.empty() ? "conversation workspace unavailable"
                                           : root_err);
    }
    fs::path cwd(root_str);

    std::error_code path_ec;
    fs::path target(path);
    fs::path abs_target = target.is_absolute() ? target : (cwd / target);
    fs::path existing = abs_target;
    fs::path tail;
    while (!existing.empty()) {
        std::error_code ec;
        if (fs::exists(existing, ec)) break;
        if (tail.empty()) tail = existing.filename();
        else              tail = existing.filename() / tail;
        if (!existing.has_parent_path() || existing.parent_path() == existing) {
            existing.clear();
            break;
        }
        existing = existing.parent_path();
    }
    fs::path resolved;
    if (!existing.empty()) {
        std::error_code ec;
        fs::path canon = fs::canonical(existing, ec);
        if (ec) return "ERR: invalid path: " + ec.message();
        resolved = tail.empty() ? canon : (canon / tail);
    } else {
        resolved = fs::weakly_canonical(abs_target, path_ec);
        if (path_ec) return "ERR: invalid path: " + path_ec.message();
    }
    resolved = resolved.lexically_normal();

    auto resolved_str = resolved.string();
    auto cwd_str = cwd.string();
    if (!path_within_canonical_root(cwd_str, resolved_str))
        return "ERR: path escapes project directory";

    if (resolved.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(resolved.parent_path(), ec);
        if (ec) return "ERR: cannot create directories: " + ec.message();
    }

    {
        std::error_code lec;
        if (fs::symlink_status(resolved, lec).type() == fs::file_type::symlink)
            return "ERR: refusing to write through symlink: " + path;
    }

    bool overwrite = false;
    std::string bak_note;
    struct stat src_st{};
    if (::lstat(resolved.c_str(), &src_st) == 0) {
        if (!S_ISREG(src_st.st_mode))
            return "ERR: write target is not a regular file: " + path;
        overwrite = true;
        fs::path bak = resolved;
        bak += ".bak";
        struct stat bak_st{};
        if (::lstat(bak.c_str(), &bak_st) == 0 && !S_ISREG(bak_st.st_mode)) {
            // Skip backup — dest is a symlink, fifo, or other special.
        } else {
            std::error_code ec;
            fs::copy_file(resolved, bak, fs::copy_options::overwrite_existing, ec);
            if (!ec) bak_note = " (previous saved to " + bak.string() + ")";
        }
    }

    const int fd = ::open(resolved.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK,
                          0644);
    if (fd < 0) {
        if (errno == ELOOP)
            return "ERR: refusing to write through symlink: " + path;
        if (errno == ENXIO)
            return "ERR: write target is not a regular file: " + path;
        int err = errno;
        return std::string("ERR: cannot open for writing: ") + path
             + " (" + std::strerror(err) + ")";
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int e = errno;
        ::close(fd);
        return std::string("ERR: fstat ") + path + ": " + std::strerror(e);
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        return "ERR: write target is not a regular file: " + path;
    }

    auto write_all = [&](const char* data, size_t n) -> std::string {
        size_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(fd, data + off, n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                const int err = errno;
                std::string why = std::strerror(err);
                if (err == ENOSPC) why = "disk full (ENOSPC)";
                else if (err == EDQUOT) why = "disk quota exceeded (EDQUOT)";
                else if (err == EACCES) why = "permission denied (EACCES)";
                return "ERR: write failed: " + path + " — " + why;
            }
            off += static_cast<size_t>(w);
        }
        return {};
    };
    if (auto err = write_all(content.data(), content.size()); !err.empty()) {
        ::close(fd);
        return err;
    }
    if (!content.empty() && content.back() != '\n') {
        if (auto err = write_all("\n", 1); !err.empty()) {
            ::close(fd);
            return err;
        }
    }
    ::close(fd);

    size_t expected = content.size();
    if (!content.empty() && content.back() != '\n') ++expected;

    std::ifstream v(resolved, std::ios::binary | std::ios::ate);
    if (!v.is_open())
        return "ERR: wrote " + std::to_string(content.size())
             + " bytes to " + path + " but cannot re-open to verify";

    size_t on_disk = static_cast<size_t>(v.tellg());
    v.close();

    if (on_disk != expected)
        return "ERR: write verification failed for " + path
             + " (expected " + std::to_string(expected)
             + " bytes, found " + std::to_string(on_disk) + ")";

    std::string action = overwrite ? "overwrote" : "wrote";
    return "OK: " + action + " " + std::to_string(content.size())
           + " bytes to " + path + bak_note + " (verified)";
}

// ---------------------------------------------------------------------------
// Memory helpers
// ---------------------------------------------------------------------------

namespace {

static std::string resolve_memory_dir(const std::string& memory_dir,
                                      std::string* err_out) {
    auto fail = [&](std::string msg) {
        if (err_out) *err_out = std::move(msg);
        return std::string();
    };
    if (memory_dir.empty()) return fail("ERR: empty memory_dir");

    std::error_code ec;
    fs::create_directories(memory_dir, ec);
    if (ec) return fail("ERR: cannot create memory dir " + memory_dir
                        + ": " + ec.message());

    fs::path canon = fs::canonical(memory_dir, ec);
    if (ec) return fail("ERR: cannot resolve memory dir: " + ec.message());

    struct stat st{};
    if (::lstat(canon.c_str(), &st) != 0)
        return fail(std::string("ERR: lstat memory dir: ") + std::strerror(errno));
    if (!S_ISDIR(st.st_mode))
        return fail("ERR: memory dir is not a directory: " + canon.string());
    if (st.st_uid != ::geteuid())
        return fail("ERR: memory dir not owned by current user: " + canon.string());

    return canon.string();
}

static std::string mem_agent_path(const std::string& dir,
                                  const std::string& agent_id,
                                  std::string* err_out = nullptr) {
    if (!agent_id_is_safe(agent_id)) {
        if (err_out) *err_out = "ERR: invalid agent_id";
        return {};
    }
    const std::string path = dir + "/" + agent_id + ".md";
    if (!path_within_canonical_root(dir, path)) {
        if (err_out) *err_out = "ERR: agent memory path escapes memory directory";
        return {};
    }
    return path;
}

static std::string verify_mem_target(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return "";
        return std::string("ERR: lstat ") + path + ": " + std::strerror(errno);
    }
    if (S_ISLNK(st.st_mode))
        return "ERR: refusing to write through symlink: " + path;
    if (!S_ISREG(st.st_mode))
        return "ERR: memory target is not a regular file: " + path;
    if (st.st_uid != ::geteuid())
        return "ERR: memory file not owned by current user: " + path;
    return "";
}

constexpr std::streamoff kMemReadMaxBytes = 4 * 1024 * 1024;

static std::string mem_append_verified(const std::string& path,
                                       const std::string& text) {
    const int fd = ::open(path.c_str(),
                          O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (errno == ELOOP)
            return "ERR: refusing to write through symlink: " + path;
        return std::string("ERR: cannot open ") + path + " for writing ("
             + std::strerror(errno) + ")";
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int e = errno;
        ::close(fd);
        return std::string("ERR: fstat ") + path + ": " + std::strerror(e);
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        return "ERR: memory target is not a regular file: " + path;
    }
    if (st.st_uid != ::geteuid()) {
        ::close(fd);
        return "ERR: memory file not owned by current user: " + path;
    }

    std::ostringstream payload;
    std::time_t now = std::time(nullptr);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    payload << "\n<!-- " << ts << " -->\n" << text << "\n";
    const std::string body = payload.str();

    std::size_t off = 0;
    while (off < body.size()) {
        const ssize_t n = ::write(fd, body.data() + off, body.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            ::close(fd);
            std::string why = std::strerror(e);
            if (e == ENOSPC) why = "disk full (ENOSPC)";
            return "ERR: write failed for " + path + " — " + why;
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return {};
}

} // namespace

std::string cmd_mem_read(const std::string& agent_id, const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return "";

    const std::string path = mem_agent_path(dir, agent_id);
    if (path.empty()) return "";
    if (!verify_mem_target(path).empty()) return "";
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    f.seekg(0, std::ios::end);
    auto size = f.tellg();
    if (size < 0) return "";
    if (size > kMemReadMaxBytes) size = kMemReadMaxBytes;
    f.seekg(0);
    std::string out(static_cast<size_t>(size), '\0');
    f.read(out.data(), size);
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

std::string cmd_mem_write(const std::string& agent_id, const std::string& text,
                          const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return err;

    std::string path = mem_agent_path(dir, agent_id, &err);
    if (path.empty()) return err;

    std::string verr = verify_mem_target(path);
    if (!verr.empty()) return verr;

    if (std::string write_err = mem_append_verified(path, text); !write_err.empty())
        return write_err;
    ::chmod(path.c_str(), 0600);
    return "OK: memory written to " + path;
}

void cmd_mem_clear(const std::string& agent_id, const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return;
    const std::string path = mem_agent_path(dir, agent_id);
    if (path.empty()) return;
    if (verify_mem_target(path).empty()) fs::remove(path);
}

// ---------------------------------------------------------------------------
// Shared scratchpad — pipeline-scoped, visible to all agents
// ---------------------------------------------------------------------------

std::string cmd_mem_shared_read(const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return "";
    std::string path = dir + "/shared.md";
    if (!verify_mem_target(path).empty()) return "";
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    f.seekg(0, std::ios::end);
    auto size = f.tellg();
    if (size < 0) return "";
    if (size > kMemReadMaxBytes) size = kMemReadMaxBytes;
    f.seekg(0);
    std::string out(static_cast<size_t>(size), '\0');
    f.read(out.data(), size);
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

std::string cmd_mem_shared_write(const std::string& text, const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return err;
    std::string path = dir + "/shared.md";
    std::string verr = verify_mem_target(path);
    if (!verr.empty()) return verr;
    if (std::string write_err = mem_append_verified(path, text); !write_err.empty())
        return write_err;
    ::chmod(path.c_str(), 0600);
    return "OK";
}

std::string cmd_mem_shared_clear(const std::string& memory_dir) {
    std::string err;
    std::string dir = resolve_memory_dir(memory_dir, &err);
    if (dir.empty()) return err;
    std::string path = dir + "/shared.md";
    if (!verify_mem_target(path).empty()) return "OK";
    std::error_code ec;
    fs::remove(path, ec);
    if (ec) return "ERR: cannot clear shared scratchpad: " + ec.message();
    return "OK";
}

} // namespace arbiter
