## Spec: HTTP Transport (libcurl)

### Purpose
Send JSON payloads to the LLM chat endpoint and return the response. Supports
both buffered (`POST`) and streaming (`SSE`) modes. Handles timeout,
cancellation, and HTTP-level errors. The endpoint URL, auth headers, request
body shape, response parsing, and error classification come from the resolved
**dialect** (see `llm-client/dialect.md`); this component owns the libcurl
mechanics that carry whatever the dialect produces.

### Ownership
- **Source files**: `lib/http_transport.cpp`, `lib/http_transport.h` (RAII wrappers); the wire format itself lives in `lib/dialect_openai.cpp` / `lib/dialect_anthropic.cpp`; `lib/llm.cpp` (`chat()`, `chat_stream()` — callers)
- **NB**: This file lives in `lib/` (core) but its header is NOT in `include/agent/` — a build-layer quirk. Transport internals are not exposed outside `lib/`.
- **Test files**: `tests/run_tests.cpp` — direct pins for auth headers, both 400 paths, buffered stats/degradation, cancellation, and client survival (`apply_auth_emits_bearer_only_with_key`, `overflow_400_*`, `buffered_chat_*`, `llm_cancel_*`, `client_serves_next_turn_after_overflow_rejection`).

---

### Contract

| Dimension | Detail |
|-----------|--------|
| **Input** | `Config` (api_base, api_key, model, timeout) + `Dialect` + JSON payload string + SSE mode flag |
| **Output** | Buffered: raw response `string`. Streaming: via `StreamDecoder` callbacks. Both: `Stats` populated with latency/tokens/TPS. |
| **Error states** | cURL init failure → throw. Connection/HTTP error → throw with diagnostic. Cancellation → throw `CURLE_ABORTED_BY_CALLBACK`. |
| **Invariants** | See below. |
| **Thread safety** | `curl_easy_perform()` blocks the calling thread. Cancellation via `cancel_check_cb` (curl progress callback) polls a shared `CancellationToken`. |

### Invariants

1. Every request carries exactly the auth headers the dialect produces (`Authorization: Bearer <key>` for openai when `cfg.api_key` is non-empty; `x-api-key` + `anthropic-version` for anthropic). No credential header is sent for an empty key.
2. A buffered chat request has a 300-second absolute timeout.
3. A streaming request has **no absolute deadline**. Liveness has two layers:
   curl aborts after 300 seconds with no bytes at all, and the decoder measures
   progress itself — keep-alive comments are bytes but not progress, so a stream
   with no `data:` payload for 300 seconds is aborted as a retryable stall. A
   live generation is not a hung request.
4. A 2xx stream is not proof of a reply. A 2xx that carries no `data:` payload
   (comments and a bare `[DONE]` only), or that carries an in-stream
   `{"error": ...}` event, throws a retryable `ApiError` (502 for a dead upstream,
   504 for a stalled stream). It is never presented to the agent as an empty
   assistant message.
5. Compression calls use a separate 1800-second buffered deadline, because a
   large-context prefill is not a chat turn.
6. The cancel-check callback is always registered for both streaming and buffered (`CURLOPT_NOPROGRESS = 0L`).
7. HTTP status outside 200–299 always throws with the response body excerpt.
8. The `CURL*` handle is owned by `unique_ptr` with `curl_easy_cleanup` — exception-safe.
9. The `curl_slist*` header list is owned by RAII `HeaderList` struct — exception-safe.
10. `model_probe.cpp` is the ONLY file that still uses raw `curl_easy_init/cleanup` (known gap).
11. JSON serialisation uses `error_handler_t::replace` to prevent UTF-8 exceptions.

---

### Scenarios

#### [HT-01] Successful buffered request

- **Given**: Valid config, reachable server
- **Input**: `post_completion(cfg, payload, accept_sse=false, &ttfb, &total)`
- **Expected**: Returns raw response body string. `ttfb` and `total` populated with seconds. No exception.
- **On failure**: Connection refused → `CURLE_COULDNT_CONNECT` → throw.

#### [HT-02] Successful streaming request

- **Given**: Valid config, reachable server
- **Input**: `stream_completion(cfg, dialect, payload, decoder, stats, status)`
- **Expected**: `decoder.on_write()` called for each SSE chunk. `decoder.finalize()` called after transfer. `stats` populated with tokens/latency/TPS. `status` set to HTTP code.
- **On failure**: Same as buffered.

#### [HT-03] HTTP 4xx error (bad request, auth failure)

- **Given**: Wrong API key or malformed request
- **Input**: Server returns HTTP 401 or 400
- **Expected**: Buffered: `post_completion()` throws with `"HTTP 401 from LLM server: <first 200 bytes>"`. Streaming: `stream_completion()` throws with `"HTTP 400 from LLM server: <first 400 bytes>"`.
- **Recovery**: Error caught by `chat_with_retry()` in `agent_helpers`, reported to the model as a `[harness]` notice. No retry at transport layer.

#### [HT-04] HTTP 5xx error (server error)

- **Given**: Server overloaded or crashing
- **Input**: HTTP 502 or 503
- **Expected**: Same as [HT-03]. 300s timeout also applies if server hangs.
- **Recovery**: Agent loop retries once (not transport layer).

#### [HT-05] Buffered timeout (300s)

- **Given**: A buffered request does not complete within 300 seconds
- **Input**: `CURLOPT_TIMEOUT = 300L`
- **Expected**: `CURLE_OPERATION_TIMEDOUT` → throw.
- **On failure**: Connection hangs indefinitely.

Compression override: 1800 seconds, because classifying a large context is a
prefill-bound request, not a chat turn.

#### [HT-06] Low-speed timeout (streaming only)

- **Given**: Server sends initial headers then stops sending data
- **Input**: `<1 byte/sec for 300 seconds`
- **Expected**: `CURLE_OPERATION_TIMEDOUT` → throw. There is no absolute
  deadline: bytes reset this watchdog, so a live generation continues.
- **On failure**: A live stream dies at a fixed total deadline.

#### [HT-06b] Stalled stream with keep-alives

- **Given**: A gateway answers 200, then sends SSE comments (`: KILO PROCESSING`)
  and no `data:` payload
- **Input**: `kDefaultStreamProgressTimeoutMs` without a real event
- **Expected**: The decoder aborts the write (no bytes at all are not needed;
  comments do not reset the progress clock) and the transport throws a retryable
  `ApiError` 504 naming the stall. The retry policy gets the turn instead of the
  agent reporting a silent model.
- **On failure**: Keep-alives hold the request open until the user cancels, and
  the turn ends as `empty_reply`.

#### [HT-06c] Empty 2xx stream

- **Given**: A gateway answers 200 with comments and a bare `[DONE]`, or with
  `data: {"error": ...}`, and no content/reasoning/tool-call event
- **Input**: `stream_completion()`
- **Expected**: A retryable `ApiError` 502. The in-stream error message is
  carried in the exception text; the first error event wins.
- **On failure**: The empty message reaches the agent and reads as the model
  saying nothing.
- **Regression guards**: `llm_streaming_keepalive_only_has_no_payload`,
  `llm_streaming_error_event_is_reported`,
  `gateway_empty_stream_is_a_retryable_failure`,
  `agent_fault_matrix_endpoint` (empty/in-stream error cases retry and succeed).

#### [HT-07] Cancel during transfer

- **Given**: `cfg.cancel_token.request()` called during transfer
- **Input**: `CURLOPT_XFERINFOFUNCTION` = `cancel_check_cb`
- **Expected**: `cancel_check_cb` returns 1 on next poll. `CURLE_ABORTED_BY_CALLBACK` → throw.
- **On failure**: Transfer completes uninterrupted.

#### [HT-08] Empty API key — no auth header

- **Given**: `cfg.api_key` is empty
- **Input**: Any request
- **Expected**: No `Authorization` header sent. Connection proceeds without auth.
- **Regression guard**: Tests for proxy/local endpoints.

#### [HT-09] Trailing slash in api_base

- **Given**: `cfg.api_base = "http://host:8080/v1/"` (trailing slash)
- **Input**: `dialect.chat_url(cfg)` = `api_base + "/chat/completions"` (openai dialect)
- **Expected**: Config validation REJECTS trailing slashes. If bypassed programmatically, URL becomes `http://host:8080/v1//chat/completions` (double slash).
- **Regression guard**: `config_validate_flags_problems` test.

#### [HT-10] Request body with invalid UTF-8

- **Given**: Conversation history contains invalid UTF-8 bytes
- **Input**: `body.dump(-1, ' ', false, json::error_handler_t::replace)`
- **Expected**: Invalid sequences replaced with U+FFFD. `json::type_error.316` is never thrown.
- **Regression guard**: `request_body_survives_invalid_utf8` test.

#### [HT-11] Request body with empty assistant content but tool calls

- **Given**: Assistant message has `tool_calls` but empty `content`
- **Input**: `Dialect::build_chat_body()` serialises the message
- **Expected**: `"content": ""` is explicitly emitted even when empty. Prevents HTTP 400 from servers that require the `content` field.
- **Regression guard**: `request_builder_assistant_message_always_has_content` test.

#### [HT-12] cURL init failure

- **Given**: `curl_easy_init()` returns NULL (extreme resource exhaustion)
- **Input**: Any request
- **Expected**: `throw std::runtime_error("curl_easy_init failed")`.
- **On failure**: Null dereference.

#### [HT-13] Non-JSON response (server returns HTML)

- **Given**: Misconfigured server or proxy returns HTML error page
- **Input**: `Dialect::parse_completion(html_string)`
- **Expected**: `json::parse` returns discarded. `out.content = "[error: malformed LLM response, raw body follows]\n<html>..."`. Message returned to agent for self-recovery.
- **On failure**: `json::parse` throws uncaught exception.

#### [HT-14] Tool call arguments validation (buffered path)

- **Given**: Server returns tool calls with non-JSON arguments
- **Input**: `Dialect::parse_completion()` parsing response
- **Expected**: Same validation as streaming path: if ANY call has non-JSON `arguments`, ALL tool calls discarded. Message proceeds as text-only.
- **DRY violation**: This validation is duplicated in `chat_stream()` (`lib/llm.cpp`) and `parse_completion()` (`lib/dialect_openai.cpp`).

#### [HT-15] Streaming with large tool call arguments

- **Given**: A tool call with many arguments spread across many SSE fragments
- **Input**: Stream with 10+ fragments, each containing partial arguments
- **Expected**: All fragments concatenated correctly via `accumulate_arguments()`. Final arguments string is valid JSON. No partial state leaks between SSE events.

#### [HT-16] Buffered response with usage stats

- **Given**: Server returns `usage` in the response JSON
- **Input**: `Dialect::parse_completion()` + `fill_buffered_stats(stats, dialect, …)`
- **Expected**: `stats.prompt_tokens`, `stats.completion_tokens`, `stats.latency_ms` populated. `stats.tps = completion_tokens / (total - ttfb)`.
- **On failure**: Stats not populated, or division by zero if `total == ttfb`.

---

### Cross-references

- **Depends on**: `llm-client/dialect.md` (URL/auth/body/parse/classification), `llm-client/streaming.md` (decoder consumed by streaming path), `workspace/security-model.md` (no dependency — auth is API key based)
- **Depended on by**: `agent-loop/core-loop.md` (LLM calls), `llm-client/model-probe.md` (separate transport, shares no code)
- **Test coverage**: `tests/run_tests.cpp` — `apply_auth_emits_bearer_only_with_key`, `config_models_url_derivation`, `buffered_chat_fills_stats_from_usage`, `buffered_chat_malformed_body_degrades_to_recovery_message`, `overflow_400_streaming_throws_non_retryable_api_error`, `overflow_400_buffered_throws_non_retryable_api_error`, `client_serves_next_turn_after_overflow_rejection`, `llm_cancel_pre_requested_aborts_with_cancelled_error`, `llm_cancel_mid_stream_aborts_with_cancelled_error` (FIX-027 wire pins), plus `request_body_survives_invalid_utf8`, `request_builder_assistant_message_always_has_content`, `config_validate_flags_problems`, `cancel_token_*`

### Known gaps

1. ~~No direct tests for `http_transport.cpp`~~ — closed by the FIX-027 wire pins (auth headers, both 400 paths, buffered stats/degradation, cancellation, post-rejection client survival).
2. **`model_probe.cpp` leaks `CURL*` on exception** — Uses raw `curl_easy_init()/cleanup()` without RAII. The `http_transport.*` RAII fix was NOT applied to model probe.
3. **DRY violation: tool call validation duplicated** — Same non-JSON argument check in `parse_completion()` (buffered, `lib/dialect_openai.cpp`) and `chat_stream()` (`lib/llm.cpp`).
4. ~~300s timeout is identical for buffered and streaming~~ — fixed: streaming
   has no total deadline, compression has 1800s, buffered chat keeps 300s.
5. **`CURLOPT_POST` not explicitly set** — libcurl infers POST from `CURLOPT_POSTFIELDS`, but the behaviour is not documented as guaranteed by curl.
6. **`raw_body_` diagnostics truncated** — Error messages use only the first ~200 bytes of the body even though the decoder captures up to 64 KiB for diagnostics.
