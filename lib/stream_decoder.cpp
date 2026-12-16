
#include "agent/stream_decoder.h"
#include "agent/debug_log.h"

namespace agent {

StreamDecoder::StreamDecoder(Message& out, ChunkSink on_chunk, std::string debug_path)
    : out_(out), on_chunk_(std::move(on_chunk)), debug_path_(std::move(debug_path)) {}

std::size_t StreamDecoder::on_write(const char* data, std::size_t size, std::size_t nmemb) {
    const auto now = std::chrono::steady_clock::now();
    if (!progress_started_) {
        progress_started_ = true;
        last_progress_ = now;
    } else if (progress_timeout_ms_ > 0 &&
               now - last_progress_ > std::chrono::milliseconds(progress_timeout_ms_)) {
        // Bytes are arriving (at least keep-alive comments) but nothing the
        // stream can use. Aborting here makes the gateway's silence a
        // retryable transport failure instead of a long wait for a reply that
        // will never come. Returning 0 raises CURLE_WRITE_ERROR.
        progress_expired_ = true;
        return 0;
    }

    const std::string raw(data, size * nmemb);
    if (raw_body_.size() < kMaxRawBodyBytes)
        raw_body_.append(raw.substr(0, kMaxRawBodyBytes - raw_body_.size()));
    if (!debug_path_.empty())
        debug_log(debug_path_, "sse-raw", raw);
    buffer_.append(raw);

    const auto reject_oversized = [this]() {
        note_stream_error("SSE line exceeded " + std::to_string(kMaxSseLineBytes) + " bytes");
        return std::size_t{0};
    };
    std::size_t nl = 0;
    while ((nl = buffer_.find('\n')) != std::string::npos) {
        if (nl > kMaxSseLineBytes)
            return reject_oversized();
        std::string line = buffer_.substr(0, nl);
        buffer_.erase(0, nl + 1);
        handle_line(std::move(line), now);
    }
    if (buffer_.size() > kMaxSseLineBytes)
        return reject_oversized();
    return size * nmemb;
}

void StreamDecoder::handle_line(std::string line,
                                const std::chrono::steady_clock::time_point& now) {
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line.rfind("data:", 0) != 0)
        return;
    std::string payload = line.substr(5);
    const std::size_t p = payload.find_first_not_of(" \t");
    if (p == std::string::npos)
        return; // blank payload: nothing to do
    payload = payload.substr(p);
    if (payload == "[DONE]") {
        finalize();
        return;
    }
    saw_payload_ = true;
    last_progress_ = now;
    decode_payload(payload);
}

void StreamDecoder::note_stream_error(std::string message) {
    if (stream_error_.empty())
        stream_error_ = std::move(message);
}

void StreamDecoder::finalize() {
    if (finished_)
        return;
    finished_ = true;
    decode_end();
    if (on_chunk_) {
        StreamChunk end;
        end.done = true;
        on_chunk_(end);
    }
}

void StreamDecoder::emit(const StreamChunk& chunk) {
    if (!on_chunk_)
        return;
    if (chunk.delta.empty() && chunk.reasoning.empty() && chunk.tool_calls.is_null())
        return;
    on_chunk_(chunk);
}

} // namespace agent
