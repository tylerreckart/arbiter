// src/remote/http.cpp — libcurl HTTP/SSE wrapper for remote API clients.

#include "remote/http.h"
#include "ssrf_guard.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstring>

namespace arbiter::remote {

namespace {

struct BodyBuf {
    std::string* body     = nullptr;
    bool         overflow = false;
};

size_t write_to_string(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* buf = static_cast<BodyBuf*>(userdata);
    const size_t n = size * nmemb;
    if (!buf || !buf->body || buf->overflow) return 0;
    if (n > kHttpMaxBodyBytes || buf->body->size() > kHttpMaxBodyBytes - n) {
        buf->overflow = true;
        return 0;
    }
    buf->body->append(ptr, n);
    return n;
}

void apply_unary_size_cap(CURL* curl) {
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                     static_cast<curl_off_t>(kHttpMaxBodyBytes));
}

void finish_unary(HttpResponse& out, CURLcode rc, const BodyBuf& buf) {
    if (buf.overflow || rc == CURLE_FILESIZE_EXCEEDED) {
        out.error = "response exceeded size limit";
        out.body.clear();
        return;
    }
    if (rc != CURLE_OK) {
        out.error = curl_easy_strerror(rc);
    }
}

struct curl_slist* build_headers(const std::vector<HttpHeader>& extra,
                                  bool add_json_content_type,
                                  bool add_accept_sse) {
    struct curl_slist* h = nullptr;
    if (add_json_content_type) {
        h = curl_slist_append(h, "Content-Type: application/json");
    }
    if (add_accept_sse) {
        h = curl_slist_append(h, "Accept: text/event-stream, application/json");
    }
    for (auto& kv : extra) {
        std::string line = kv.name + ": " + kv.value;
        h = curl_slist_append(h, line.c_str());
    }
    return h;
}

void apply_common_opts(CURL* curl, long timeout_secs, bool ssrf_guard) {
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL,       1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,        timeout_secs);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, std::min<long>(timeout_secs, 15L));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS,      10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,      "arbiter/2.0");
    if (ssrf_guard) curl_apply_ssrf_guard(curl);
}

struct StreamCtx {
    SseReader*         reader;
    std::atomic<bool>* cancel;
    std::string*       raw_body;
    bool               aborted  = false;
    bool               overflow = false;
};

size_t write_to_sse(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<StreamCtx*>(userdata);
    const size_t n = size * nmemb;

    constexpr size_t kRawCap = 1 * 1024 * 1024;
    if (ctx->raw_body && ctx->raw_body->size() < kRawCap) {
        const size_t remaining = kRawCap - ctx->raw_body->size();
        ctx->raw_body->append(ptr, std::min(n, remaining));
    }

    if (ctx->cancel && ctx->cancel->load(std::memory_order_acquire)) {
        ctx->aborted = true;
        return 0;
    }

    if (ctx->reader) {
        if (!ctx->reader->feed(ptr, n) || ctx->reader->overflowed()) {
            ctx->aborted = true;
            ctx->overflow = true;
            return 0;
        }
    }
    return n;
}

} // namespace

HttpResponse rpc_call(const std::string& url,
                       const std::vector<HttpHeader>& extra_headers,
                       const std::string& body,
                       long timeout_secs,
                       bool ssrf_guard) {
    HttpResponse out;
    CURL* curl = curl_easy_init();
    if (!curl) {
        out.error = "curl_easy_init failed";
        return out;
    }

    struct curl_slist* headers = build_headers(extra_headers,
                                                /*json_content=*/true,
                                                /*accept_sse=*/false);

    curl_easy_setopt(curl, CURLOPT_URL,           url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER,    headers);
    curl_easy_setopt(curl, CURLOPT_POST,          1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS,    body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    BodyBuf buf{&out.body, false};
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,     &buf);
    apply_common_opts(curl, timeout_secs, ssrf_guard);
    apply_unary_size_cap(curl);

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    finish_unary(out, rc, buf);
    return out;
}

HttpResponse http_get(const std::string& url,
                       const std::vector<HttpHeader>& extra_headers,
                       long timeout_secs,
                       bool ssrf_guard) {
    HttpResponse out;
    CURL* curl = curl_easy_init();
    if (!curl) {
        out.error = "curl_easy_init failed";
        return out;
    }

    struct curl_slist* headers = build_headers(extra_headers,
                                                /*json_content=*/false,
                                                /*accept_sse=*/false);
    headers = curl_slist_append(headers, "Accept: application/json");

    BodyBuf buf{&out.body, false};
    curl_easy_setopt(curl, CURLOPT_URL,           url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER,    headers);
    curl_easy_setopt(curl, CURLOPT_HTTPGET,       1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,     &buf);
    apply_common_opts(curl, timeout_secs, ssrf_guard);
    apply_unary_size_cap(curl);

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    finish_unary(out, rc, buf);
    return out;
}

HttpResponse rpc_stream(const std::string& url,
                         const std::vector<HttpHeader>& extra_headers,
                         const std::string& body,
                         SseReader::EventCallback on_event,
                         std::atomic<bool>& cancel,
                         long timeout_secs,
                         bool ssrf_guard) {
    HttpResponse out;
    CURL* curl = curl_easy_init();
    if (!curl) {
        out.error = "curl_easy_init failed";
        return out;
    }

    SseReader reader(std::move(on_event));
    StreamCtx ctx{&reader, &cancel, &out.body, false, false};

    struct curl_slist* headers = build_headers(extra_headers,
                                                /*json_content=*/true,
                                                /*accept_sse=*/true);

    curl_easy_setopt(curl, CURLOPT_URL,           url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER,    headers);
    curl_easy_setopt(curl, CURLOPT_POST,          1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS,    body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_sse);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,     &ctx);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY,   1L);
    apply_common_opts(curl, timeout_secs, ssrf_guard);

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status_code);

    reader.flush(/*force_dispatch=*/true);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc == CURLE_ABORTED_BY_CALLBACK && ctx.aborted) {
        if (ctx.overflow) {
            out.error = "sse event exceeded size limit";
        } else {
            out.error = "canceled";
        }
    } else if (rc != CURLE_OK) {
        out.error = curl_easy_strerror(rc);
    }
    return out;
}

} // namespace arbiter::remote
