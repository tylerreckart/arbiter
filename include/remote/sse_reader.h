#pragma once
// include/remote/sse_reader.h — Streaming Server-Sent Events parser.
//
// Feeds raw bytes (e.g. from a libcurl write callback) and dispatches
// fully-formed events to a sink.  Stateful across feed() calls — the
// caller can hand it data in arbitrary chunks; events are buffered
// internally until the terminating blank line arrives.
//
// Subset implemented:
//   • event: <name>     sets the event type for the in-progress event
//   • data: <text>      appends; multiple `data:` lines are joined by '\n'
//   • blank line        dispatches and resets
//   • : <comment>       ignored
//   • id, retry         accepted and ignored
//
// Events with no `event:` line default to "message" per the spec.
// Empty data is allowed (yields data="").

#include <cstddef>
#include <functional>
#include <string>

namespace arbiter::remote {

// Caps so a remote that never sends a newline (or concatenates huge
// `data:` fields) cannot grow the parser buffers without bound.
inline constexpr size_t kSseMaxLineBytes      = 2 * 1024 * 1024;
inline constexpr size_t kSseMaxEventBytes     = 16 * 1024 * 1024;
inline constexpr size_t kSseMaxEventNameBytes = 256;

class SseReader {
public:
    using EventCallback = std::function<void(const std::string& event_name,
                                              const std::string& data)>;

    explicit SseReader(EventCallback cb);

    // Feed `n` bytes of raw response body.  Returns false once a size cap
    // is exceeded; further feeds stay false and no additional events fire.
    bool feed(const char* data, size_t n);

    bool overflowed() const { return overflowed_; }

    // Flush any in-progress event with its current data.  Default behavior
    // discards an unterminated event; set `force_dispatch=true` to surface.
    void flush(bool force_dispatch = false);

private:
    bool process_line(const std::string& line);
    void dispatch();

    EventCallback cb_;
    std::string   buf_;          // unread bytes pending newline
    std::string   event_name_;   // current event's name (default "message")
    std::string   data_;         // accumulated data lines, '\n' joined
    bool          have_event_  = false;
    bool          overflowed_  = false;
};

} // namespace arbiter::remote
