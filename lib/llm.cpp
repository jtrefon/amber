
#include "agent/llm.h"
#include "agent/debug_log.h"
#include "agent/dialect.h"
#include "http_transport.h"
#include "agent/model_probe.h"
#include "agent/context.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <utility>

namespace agent {

namespace {

// The transport teaches the runtime context window by mutating the Config it
// was handed on a 400 overflow rejection — and then throws. Capturing the
// change as the scope exits covers BOTH paths; capturing it after the call
// alone was unreachable, because the only code that mutates the window always
// throws. Without this the host's clamp (Agent::resolve_window) never fires.
class LearnedWindowCapture {
public:
    LearnedWindowCapture(const Config& cfg, int& learned, std::function<void(int)> on_learned = {})
        : cfg_(cfg), before_(cfg.context_size), learned_(learned),
          on_learned_(std::move(on_learned)) {}
    ~LearnedWindowCapture() {
        if (cfg_.context_size == before_)
            return;
        learned_ = cfg_.context_size;
        if (on_learned_)
            on_learned_(learned_);
    }
    LearnedWindowCapture(const LearnedWindowCapture&) = delete;
    LearnedWindowCapture& operator=(const LearnedWindowCapture&) = delete;
    LearnedWindowCapture(LearnedWindowCapture&&) = delete;
    LearnedWindowCapture& operator=(LearnedWindowCapture&&) = delete;

private:
    const Config& cfg_;
    const int before_;
    int& learned_;
    std::function<void(int)> on_learned_;
};

// The completion budget is counted against the SAME window as the prompt: a
// max_tokens carried over from a bigger endpoint pushes an otherwise-fitting
// request over a smaller provider's limit (llama.cpp's own overflow 400 says
// so). Fit the ask to the window the request is actually going to; with no
// known window the configured ask stands.
Config fit_completion_budget(const Config& cfg, const std::vector<Message>& messages) {
    Config fitted = cfg;
    // The model's advertised output ceiling first; the context room below can
    // only lower it further.
    fitted.max_tokens = request_max_tokens(cfg);
    if (cfg.context_size <= 0)
        return fitted;
    const long room =
        static_cast<long>(cfg.context_size) - static_cast<long>(estimate_tokens(messages));
    if (room < static_cast<long>(fitted.max_tokens))
        fitted.max_tokens = static_cast<size_t>(std::max(1L, room));
    return fitted;
}

// Resolve the wire protocol: an explicit dialect wins, otherwise the configured
// flavor picks one. A flavor whose provider plugin is switched off refuses here,
// loudly — the silent openai fallback is right for a typo in a provider file and
// wrong for this, where the endpoint and key are configured and the request
// would quietly speak the wrong protocol.
//
// This runs before the member is initialised, precisely so the check does not
// have to look at the constructor's parameter after it has been moved from.
std::unique_ptr<Dialect> resolve_dialect(const Config& cfg,
                                         std::unique_ptr<Dialect> explicit_dialect) {
    if (explicit_dialect)
        return explicit_dialect;
    const std::string reason = flavor_unavailable_reason(cfg.flavor);
    if (!reason.empty())
        throw std::runtime_error(reason);
    return make_dialect(cfg.flavor);
}

} // namespace

HttpLLMClient::HttpLLMClient(Config cfg) : HttpLLMClient(std::move(cfg), nullptr) {}

HttpLLMClient::HttpLLMClient(Config cfg, std::unique_ptr<Dialect> dialect)
    : cfg_(std::move(cfg)), dialect_(resolve_dialect(cfg_, std::move(dialect))) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

HttpLLMClient::~HttpLLMClient() = default;

void HttpLLMClient::add_notice(std::string text) {
    std::scoped_lock lk(notices_mtx_);
    notices_.push_back(std::move(text));
}

bool HttpLLMClient::degrade_cache_for(const ApiError& error) {
    if (error.status != 400)
        return false;
    const std::string text = error.what();
    // Narrowest first: a request naming `scope` may also name cache_control, and
    // dropping the whole cache to fix the scope field would be a regression.
    if (cfg_.cache_global_scope && text.find("scope") != std::string::npos) {
        cfg_.cache_global_scope = false;
        add_notice(
            "the provider rejected cache_control.scope; continuing without cross-identity caching");
        return true;
    }
    if (cfg_.cache_diagnostics && text.find("diagnostics") != std::string::npos) {
        cfg_.cache_diagnostics = false;
        add_notice("the provider rejected cache diagnostics; continuing without them");
        return true;
    }
    if (cfg_.prompt_cache_ttl != "off" && text.find("cache_control") != std::string::npos) {
        cfg_.prompt_cache_ttl = "off";
        add_notice(
            "the provider rejected the cache breakpoints; continuing without prompt caching");
        return true;
    }
    return false;
}

std::vector<std::string> HttpLLMClient::take_notices() {
    std::scoped_lock lk(notices_mtx_);
    return std::exchange(notices_, {});
}

ServerInfo HttpLLMClient::probe_server() const {
    return agent::probe_server(cfg_, *dialect_);
}

Message HttpLLMClient::chat(const std::vector<Message>& messages,
                            const std::vector<std::shared_ptr<Tool>>& tools, Stats* stats) {
    return chat_with_timeout(messages, tools, kDefaultRequestTimeoutSeconds, stats);
}

Message HttpLLMClient::chat_with_timeout(const std::vector<Message>& messages,
                                         const std::vector<std::shared_ptr<Tool>>& tools,
                                         long timeout_s, Stats* stats) {
    for (int attempt = 0;; ++attempt) {
        json body = dialect_->build_chat_body(fit_completion_budget(cfg_, messages), messages,
                                              tools, false);
        // Tool/model text can contain invalid UTF-8 (e.g. binary from grep);
        // nlohmann throws type_error.316 on dump() unless we replace bad bytes.
        std::string payload = body.dump(-1, ' ', false, json::error_handler_t::replace);
        debug_log(cfg_.debug_dump_path(), "request", payload);

        double ttfb = 0, total = 0;
        LearnedWindowCapture learned_window(cfg_, learned_, [this](int window) {
            add_notice("the server rejected the prompt size; the context window is now " +
                       std::to_string(window) + " tokens");
        });
        std::string response;
        try {
            response = post_completion(cfg_, *dialect_, payload, {false, timeout_s}, &ttfb, &total);
        } catch (const ApiError& error) {
            if (attempt == 0 && degrade_cache_for(error))
                continue;
            throw;
        }
        debug_log(cfg_.debug_dump_path(), "response", response);

        Message out = dialect_->parse_completion(response);
        const TokenUsage usage = dialect_->parse_usage(response);
        cfg_.previous_response_id = usage.response_id;
        if (stats) {
            fill_buffered_stats(*stats, usage, ttfb, total);
            stats->finish_reason = out.finish_reason;
        }
        return out;
    }
}

// Drop tool calls whose arguments are not JSON. Malformed calls in history
// poison every later request (the server rejects them), so the whole batch goes
// and the text stands — and the drop is reported, because a call the model
// believes it made silently vanishing is how it re-issues the same work.
bool drop_malformed_tool_calls(Message& out) {
    if (out.tool_calls.is_null() || !out.tool_calls.is_array())
        return false;
    for (const auto& tc : out.tool_calls) {
        auto fn = tc.value("function", json::object());
        std::string raw = fn.value("arguments", "");
        if (raw.empty())
            continue;
        auto parsed = json::parse(raw, nullptr, false);
        if (parsed.is_discarded()) {
            out.tool_calls = json::value_t::null;
            return true;
        }
    }
    return false;
}

Message HttpLLMClient::chat_stream(const std::vector<Message>& messages,
                                   const std::vector<std::shared_ptr<Tool>>& tools,
                                   const std::function<void(const StreamChunk&)>& on_chunk,
                                   Stats* stats) {
    for (int attempt = 0;; ++attempt) {
        json body =
            dialect_->build_chat_body(fit_completion_budget(cfg_, messages), messages, tools, true);
        std::string payload = body.dump(-1, ' ', false, json::error_handler_t::replace);
        debug_log(cfg_.debug_dump_path(), "request-stream", payload);

        Message out;
        out.role = "assistant";
        auto decoder = dialect_->make_decoder(out, on_chunk, cfg_.debug_dump_path());

        long status = 0;
        LearnedWindowCapture learned_window(cfg_, learned_, [this](int window) {
            add_notice("the server rejected the prompt size; the context window is now " +
                       std::to_string(window) + " tokens");
        });
        try {
            stream_completion(cfg_, *dialect_, payload, *decoder, stats, status);
        } catch (const ApiError& error) {
            if (attempt == 0 && degrade_cache_for(error))
                continue;
            throw;
        }
        debug_log(cfg_.debug_dump_path(), "response-stream",
                  "http=" + std::to_string(status) + " content=" + out.content +
                      "\n---reasoning---\n" + out.reasoning);

        if (drop_malformed_tool_calls(out)) {
            debug_log(cfg_.debug_dump_path(), "response-stream", "discarding malformed tool calls");
            add_notice("a tool call arrived with invalid arguments and was dropped for this "
                       "request; the reply's text is what stands");
        }

        // The decoder assembled finish_reason onto the message; carry it into
        // the telemetry so the caller can tell a finished turn from a truncated
        // one without re-parsing the wire.
        if (stats)
            stats->finish_reason = out.finish_reason;

        return out;
    }
}

} // namespace agent
