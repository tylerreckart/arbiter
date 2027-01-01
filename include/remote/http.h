#pragma once
// include/remote/http.h — Tiny libcurl HTTP/SSE client used by `--connect`.
//
//   • rpc_call   — synchronous JSON POST.
//   • rpc_stream — streaming JSON POST (SSE response) with cancel support.
//   • http_get   — plain JSON GET.
//
// All functions block on the calling thread.  curl_global_init is the
// caller's responsibility.

#include "remote/sse_reader.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace arbiter::remote {

// Unary rpc_call / http_get body cap.  Matches kSseMaxEventBytes and the
// inbound HTTP API body limit so a remote cannot OOM the process by
// streaming without a Content-Length.
inline constexpr size_t kHttpMaxBodyBytes = 16 * 1024 * 1024;

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpResponse {
    long        status_code = 0;  // 0 ⇒ transport failure (see error)
    std::string body;             // empty or diagnostic raw on streaming calls
    std::string error;            // non-empty ⇒ error context
};

// Shared call options.  `ssrf_guard` defaults on; operator-chosen endpoints
// (TUI `--connect`) pass false so LAN / loopback servers work.
struct HttpCallOpts {
    long timeout_secs = 60;
    bool ssrf_guard   = true;
};

HttpResponse rpc_call(const std::string& url,
                       const std::vector<HttpHeader>& extra_headers,
                       const std::string& body,
                       long timeout_secs = 60,
                       bool ssrf_guard = true);

inline HttpResponse rpc_call(const std::string& url,
                              const std::vector<HttpHeader>& extra_headers,
                              const std::string& body,
                              HttpCallOpts opts) {
    return rpc_call(url, extra_headers, body, opts.timeout_secs, opts.ssrf_guard);
}

HttpResponse http_get(const std::string& url,
                       const std::vector<HttpHeader>& extra_headers,
                       long timeout_secs = 30,
                       bool ssrf_guard = true);

inline HttpResponse http_get(const std::string& url,
                              const std::vector<HttpHeader>& extra_headers,
                              HttpCallOpts opts) {
    return http_get(url, extra_headers, opts.timeout_secs, opts.ssrf_guard);
}

HttpResponse rpc_stream(const std::string& url,
                         const std::vector<HttpHeader>& extra_headers,
                         const std::string& body,
                         SseReader::EventCallback on_event,
                         std::atomic<bool>& cancel,
                         long timeout_secs = 600,
                         bool ssrf_guard = true);

inline HttpResponse rpc_stream(const std::string& url,
                                const std::vector<HttpHeader>& extra_headers,
                                const std::string& body,
                                SseReader::EventCallback on_event,
                                std::atomic<bool>& cancel,
                                HttpCallOpts opts) {
    return rpc_stream(url, extra_headers, body, std::move(on_event), cancel,
                      opts.timeout_secs, opts.ssrf_guard);
}

} // namespace arbiter::remote
