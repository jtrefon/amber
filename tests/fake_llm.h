
#ifndef AGENT_FAKE_LLM_H
#define AGENT_FAKE_LLM_H

// In-memory LLMClient for hermetic agent-loop tests (docs/spec/llm-client/
// agent-loop-reliability.md). Serves scripted replies in order and records
// every request for assertions. Never touches the network.

#include <atomic>
#include <deque>
#include <string>
#include <vector>

#include "agent/llm.h"

namespace agent_test {

// One scripted response (or failure) served by FakeLLMClient.
struct FakeReply {
    std::string content;                           // assistant text (may be empty)
    agent::json tool_calls = agent::json::array(); // assistant tool_calls
    std::string error;                             // non-empty -> throw instead of replying
    bool retryable = true;                         // ApiError.retryable when throwing
    long status = 0;                               // ApiError.status; 0 = 503/401 by retryable
    long retry_after_ms = 0;                       // ApiError.retry_after_ms
    long prompt_tokens = 0;                        // stats.prompt_tokens for this reply
    long completion_tokens = 0;
    long cache_read_tokens = -1;   // stats.cache_read_tokens
    long cache_write_tokens = -1;  // stats.cache_write_tokens
    std::string cache_miss_reason; // stats.cache_miss_reason
    std::string finish_reason;     // stats.finish_reason and the reply's finish_reason
};

class FakeLLMClient : public agent::LLMClient {
public:
    std::deque<FakeReply> script;
    std::vector<std::vector<agent::Message>> requests;
    std::vector<size_t> tool_counts;
    int chat_calls = 0;
    // A TSan-safe signal that a chat call has started, for tests that cancel
    // during the backoff without racing the plain chat_calls counter.
    std::atomic<unsigned> calls_started{0};
    std::string session_id;
    long last_timeout_s = 0; // the last chat_with_timeout deadline

    void set_session_id(const std::string& id) override { session_id = id; }

    agent::ServerInfo probe_server() const override {
        agent::ServerInfo info;
        info.ok = true;
        info.model = "fake";
        info.context_size = 0;
        return info;
    }

    agent::Message chat(const std::vector<agent::Message>& messages,
                        const std::vector<std::shared_ptr<agent::Tool>>& tools,
                        agent::Stats* stats = nullptr) override {
        ++chat_calls;
        calls_started.store(static_cast<unsigned>(chat_calls), std::memory_order_release);
        requests.push_back(messages);
        tool_counts.push_back(tools.size());
        FakeReply r;
        if (!script.empty()) {
            r = std::move(script.front());
            script.pop_front();
        }
        if (stats) {
            stats->prompt_tokens = r.prompt_tokens;
            stats->completion_tokens = r.completion_tokens;
            stats->cache_read_tokens = r.cache_read_tokens;
            stats->cache_write_tokens = r.cache_write_tokens;
            stats->cache_miss_reason = r.cache_miss_reason;
            stats->finish_reason = r.finish_reason;
            stats->valid = true;
        }
        if (!r.error.empty())
            throw agent::ApiError(r.status != 0 ? r.status : (r.retryable ? 503 : 401), r.retryable,
                                  r.error, r.retry_after_ms);
        agent::Message m;
        m.role = "assistant";
        m.content = r.content;
        m.tool_calls = r.tool_calls;
        m.finish_reason = r.finish_reason;
        return m;
    }

    agent::Message chat_with_timeout(const std::vector<agent::Message>& messages,
                                     const std::vector<std::shared_ptr<agent::Tool>>& tools,
                                     long timeout_s, agent::Stats* stats = nullptr) override {
        last_timeout_s = timeout_s;
        return chat(messages, tools, stats);
    }

    agent::Message chat_stream(const std::vector<agent::Message>& messages,
                               const std::vector<std::shared_ptr<agent::Tool>>& tools,
                               const std::function<void(const agent::StreamChunk&)>& on_chunk,
                               agent::Stats* stats = nullptr) override {
        (void)on_chunk;
        return chat(messages, tools, stats);
    }
};

// Build an assistant message carrying one tool call.
inline agent::Message tool_call_msg(const std::string& fn, const agent::json& args,
                                    const std::string& id = "call_1") {
    agent::Message m;
    m.role = "assistant";
    m.tool_calls = agent::json::array({{{"id", id},
                                        {"type", "function"},
                                        {"function", {{"name", fn}, {"arguments", args.dump()}}}}});
    return m;
}

} // namespace agent_test

#endif // AGENT_FAKE_LLM_H
