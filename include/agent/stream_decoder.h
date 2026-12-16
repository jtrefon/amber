
#ifndef AGENT_STREAM_DECODER_H
#define AGENT_STREAM_DECODER_H

#include "agent/llm.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace agent {

// A single response never carries more tool calls than this; a sparse index
// delta (malicious or buggy server) must not allocate unbounded slots.
inline constexpr int kMaxToolCallsPerMessage = 64;

// raw_body_ is diagnostics-only; cap it so a long stream cannot grow memory
// without bound.
inline constexpr std::size_t kMaxRawBodyBytes = std::size_t(64) * 1024;

// One SSE line is bounded so a malformed or hostile gateway cannot grow the
// partial-line buffer without limit.
inline constexpr std::size_t kMaxSseLineBytes = std::size_t(1024) * 1024;

// A gateway can hold an SSE stream open with keep-alive comments for minutes.
// The transport's low-speed watchdog counts those bytes as liveness, so the
// decoder measures progress itself: a stream that carries no real event for
// this long is dead, whatever comments it sends.
inline constexpr long kDefaultStreamProgressTimeoutMs = 300000;

// Port: incremental decoder for a streamed chat response. Subclasses own the
// wire-specific event state machine (decode_payload/decode_end); the base owns
// the shared framing: line splitting, raw-byte capture, debug logging, the
// terminal done chunk, and the usage counters.
class StreamDecoder {
public:
    using ChunkSink = std::function<void(const StreamChunk&)>;

    StreamDecoder(Message& out, ChunkSink on_chunk, std::string debug_path);
    virtual ~StreamDecoder() = default;

    // libcurl write callback entry point: feed raw bytes, parse whole lines.
    std::size_t on_write(const char* data, std::size_t size, std::size_t nmemb);

    // Drain any trailing partial line and emit the terminal chunk. Idempotent;
    // safe to call on [DONE] and again after transfer completes.
    void finalize();

    long prompt_tokens() const noexcept { return prompt_tokens_; }
    long completion_tokens() const noexcept { return completion_tokens_; }
    long cache_read_tokens() const noexcept { return cache_read_tokens_; }
    long cache_write_tokens() const noexcept { return cache_write_tokens_; }
    // Reasoning tokens billed inside completion_tokens, -1 when unreported.
    long reasoning_tokens() const noexcept { return reasoning_tokens_; }
    // The provider's response id, and its cache-miss reason when the prefix
    // diverged. Empty when the protocol or the response carries neither.
    const std::string& response_id() const noexcept { return response_id_; }
    const std::string& cache_miss_reason() const noexcept { return cache_miss_reason_; }

    // True once the stream carried a real SSE payload (`data:` with something
    // in it), as opposed to keep-alive comments and a bare [DONE]. A 2xx
    // response with no payload is a dead upstream, not a silent model.
    bool saw_payload() const noexcept { return saw_payload_; }

    // The provider's in-stream error (`data: {"error": ...}`), empty when the
    // stream carried none. Kept as the first one seen: a gateway can answer
    // 200 and only then report the upstream failure.
    const std::string& stream_error() const noexcept { return stream_error_; }

    // True when a write aborted the transfer because no SSE payload had
    // arrived inside the progress deadline.
    bool progress_expired() const noexcept { return progress_expired_; }

    // The progress deadline in milliseconds. Tests lower it to exercise the
    // watchdog without waiting minutes.
    long progress_timeout_ms() const noexcept { return progress_timeout_ms_; }
    void set_progress_timeout_ms(long ms) noexcept { progress_timeout_ms_ = ms; }

    // The bounded raw byte accumulation (error diagnostics).
    const std::string& raw_body() const noexcept { return raw_body_; }

protected:
    // Record a provider-reported stream failure for the transport to raise
    // after the transfer ends. The first message wins.
    void note_stream_error(std::string message);
    // Decode one `data:` payload (the text after "data:", leading blanks
    // trimmed). The terminal "[DONE]" marker is handled by the base.
    virtual void decode_payload(const std::string& payload) = 0;

    // Flush wire-specific pending state and compact the assembled message.
    virtual void decode_end() = 0;

    // Invoke the sink when the chunk carries anything.
    void emit(const StreamChunk& chunk);

    Message& out_;
    ChunkSink on_chunk_; // stored by value: an `auto` lambda binds through a
                         // temporary std::function, and a reference member
                         // would dangle on the first content delta.
    std::string debug_path_;
    long prompt_tokens_ = -1; // from the final usage event
    long completion_tokens_ = -1;
    long cache_read_tokens_ = -1;   // prompt-cache read counter, -1 when absent
    long cache_write_tokens_ = -1;  // prompt-cache write counter, -1 when absent
    long reasoning_tokens_ = -1;    // reasoning part of completion, -1 when absent
    std::string response_id_;       // provider response id (`msg_...`)
    std::string cache_miss_reason_; // provider's first-divergence reason

private:
    void handle_line(std::string line, const std::chrono::steady_clock::time_point& now);

    std::string buffer_;    // partial SSE line carried across writes
    std::string raw_body_;  // all bytes received; used for error diagnostics
    bool finished_ = false; // guards against double finalize

    // Progress accounting for the liveness watchdog. The clock starts at the
    // first received byte, not at construction: the provider governor may make
    // the client wait before the request is even sent.
    bool progress_started_ = false;
    bool saw_payload_ = false;
    bool progress_expired_ = false;
    long progress_timeout_ms_ = kDefaultStreamProgressTimeoutMs;
    std::chrono::steady_clock::time_point last_progress_{};
    std::string stream_error_;
};

} // namespace agent

#endif // AGENT_STREAM_DECODER_H
