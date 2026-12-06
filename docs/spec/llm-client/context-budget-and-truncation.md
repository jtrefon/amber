## Spec: Context Budget & Response Truncation

- **Status:** proposal (awaiting sign-off)
- **Source:** `lib/compressor.cpp` (gate), `lib/llm.cpp` (`fit_completion_budget`,
  notices), `lib/http_transport.cpp` (`governed_token_cost`),
  `lib/dialect_openai.cpp` (stream + buffered parse), `include/agent/llm.h`
  (`Stats`, `Message`, `request_max_tokens`), `lib/agent.cpp` (`chat_once`)
- **Related:** `compression/compression-pipeline.md` (the gate),
  `llm-client/rate-governor.md` (the existing reservation),
  `llm-client/agent-loop-reliability.md` (the n_ctx fallback)

### Purpose

The harness budgets a request against the model's **whole** context window and
never reserves room for the response, and it never reads the provider's
`finish_reason`. On an endpoint that advertises only a context window — llama.cpp
publishes `meta.n_ctx` and no output ceiling — the compression gate will happily
let the prompt grow to its threshold while the model still needs tokens to answer,
and a response that is cut off mid-thought (`finish_reason: "length"`) is accepted
as if it were complete. The result is the observed failure: long sessions hit a
token cap mid-reasoning, the turn ends truncated, and nothing in the harness knows
or says so.

This spec closes the gap in three layers, each independently valuable:

1. **Reserve the completion** so the gate fires early enough that the response
   always has room (the core fix).
2. **Read `finish_reason`** so a truncated response is a known, observable event
   instead of a silent one.
3. **Surface truncation** to the model and the user, and give the loop a chance to
   recover, rather than sealing a half-answer as the turn.

### The mismatch, measured

Verified against the live endpoint (`llama-vanilla`, Qwen4-35B-A3B, `:8081`) and
the harness source on 2026-12-06:

- `/v1/models` advertises `meta.n_ctx: 262144` and `meta.n_ctx_train: 1048576`,
  and **no** output field. The harness's `kMaxOutput` catalogue
  (`lib/catalogue_fields.cpp`) has no llama.cpp spelling, so `model_max_output`
  stays `0` — "not advertised" (`request_max_tokens`, `include/agent/llm.h:90`).
- The probe adopts `n_ctx` as `context_size`/`context_limit`
  (`merge_server_info`, `lib/model_probe.cpp:364`).
- The compression gate budgets against the **full** window with no completion
  reservation: `budget = context_size`, fires at `0.70` (`threshold_exceeded`,
  `lib/compressor.cpp:94`). On a 262144 window that is a 183k prompt ceiling while
  the model still needs up to `max_tokens` (16384) to answer.
- The rate governor **does** reserve the completion
  (`governed_token_cost = prompt + request_max_tokens`,
  `lib/http_transport.cpp:146`) — but only for 429 pacing. The gate and the
  governor disagree about what the request costs.
- The harness **never reads `finish_reason`**: the string appears nowhere in
  `lib/`, `include/`, `tui/`, `src/`, `tools/`. A `finish_reason: "length"`
  response is indistinguishable from a complete one.
- llama.cpp rejects only when the **prompt alone** exceeds the window, with a
  parseable 400 (`n_ctx: 262144`) — so the 400-overflow learner fires, but too
  late: the session is already saturated and the response is already being cut.
- Token estimation is `bytes/4` (`message_tokens`, `include/agent/context.h:22`),
  not the model's tokenizer, so the 70% mark drifts from the true token count.

### Ownership

- **Source files**: `lib/compressor.cpp`, `lib/llm.cpp`, `lib/http_transport.cpp`,
  `lib/dialect_openai.cpp`, `lib/dialect_anthropic.cpp`, `lib/dialect_gemini.cpp`,
  `include/agent/llm.h`, `include/agent/compressor.h`, `lib/agent.cpp`
- **Test files**: `tests/compressor_test.cpp`, `tests/agent_loop_test.cpp`,
  `tests/dialect_openai_test.cpp` (new finish_reason cases)

---

### Contract

| Dimension | Detail |
|-----------|--------|
| **Input** | A `Config` with `context_size`, `max_tokens`, `model_max_output`; a `Context`; a provider response carrying `finish_reason` |
| **Output** | A gate that fires with completion headroom reserved; a `Stats`/`Message` that carries the finish reason; a harness notice + recovery path on truncation |
| **Error states** | Truncated response → notice + optional continue; unknown window → gate unchanged (never guesses); provider without `finish_reason` → treated as complete (no false alarm) |
| **Invariants** | Below |
| **Thread safety** | Agent thread only (unchanged); notices stay mutex-guarded as today |

---

### Design

#### Layer 1 — Reserve the completion in the gate (the core fix)

The gate's budget is the window **minus the completion the model still needs**.
One helper owns the reservation so the gate, the governor and the request fitter
all agree on the same number:

```cpp
// include/agent/llm.h — the single reservation authority
// The tokens a request must leave free for its own response. The completion ask
// is capped by the advertised output ceiling when there is one; with none
// (llama.cpp) the configured ask stands, and the gate reserves exactly that.
inline long completion_reservation(const Config& cfg) noexcept {
    return static_cast<long>(request_max_tokens(cfg));
}
```

`threshold_exceeded` (`lib/compressor.cpp`) budgets against the reserved window:

```cpp
auto budget = static_cast<double>(agent_cfg.context_size)
            - static_cast<double>(completion_reservation(agent_cfg));
if (budget <= 0)
    return false; // the window cannot even hold the response; nothing to gate
```

Consequences, all intended:

- On the 262144 window with a 16384 ask, the gate fires at `0.70 × (262144 −
  16384) ≈ 172k` prompt tokens instead of 183k — the response keeps its 16k.
- `governed_token_cost` and `fit_completion_budget` keep using
  `request_max_tokens`; this change only makes the **gate** reserve the same
  amount it already sends. No wire behaviour changes.
- The reservation is the **full ask**, not a fraction: the harness knows exactly
  how many tokens it will request, and reserving that number is the honest
  ceiling. Reserving a fraction would be a guess dressed as a policy.
- An unknown window (`context_size <= 0`) still disables the gate — unchanged.
  The `agent-loop-reliability.md` n_ctx fallback (32k) keeps its own budget; the
  reservation applies on top of whatever budget the gate ends up with.

**Why not cap `max_tokens` instead?** Capping the ask (e.g. to 25% of the window)
would also keep the response in bounds, but it silently shortens every answer and
hides the real problem — the gate's budget. Reserving in the gate fixes the cause
(the budget was wrong) without touching what the model is allowed to say. The two
are not mutually exclusive, but the reservation is the minimal, cause-level fix;
a default output ceiling is a separate, optional policy (see Deferred).

#### Layer 2 — Read `finish_reason`

The provider already tells us how a response ended; the harness discards it.
Capture it on both paths and carry it on the turn.

- **`Stats`** gains `std::string finish_reason;` (empty when the protocol or the
  response carries none). `Message` gains the same field so a sealed turn records
  how it ended.
- **Buffered path** (`OpenAIDialect::parse_completion`, and the Anthropic/Gemini
  equivalents): read `choices[0].finish_reason` (OpenAI/llama.cpp),
  `stop_reason` (Anthropic), `finishReason` (Gemini) into the field. Each dialect
  maps its own spelling; the core never branches on a protocol.
- **Stream path** (`OpenAIStreamDecoder::decode_payload`): the terminal chunk
  carries `finish_reason`; capture it into the decoder and onto the assembled
  `Message`.
- **`record_stats`** (`lib/agent.cpp`) copies it onto the response and logs it
  (`log_.event("finish", {{"reason", ...}})`).

A provider that sends no `finish_reason` leaves it empty, and empty means
"complete" — no false alarm, no behaviour change for protocols that omit it.

#### Layer 3 — Surface and recover from truncation

When a turn ends with `finish_reason == "length"`, the response was cut off. The
harness must not seal a half-answer as the turn's close.

- **Notice.** `chat_once` injects a harness note (the existing `take_notices`
  seam, `lib/agent.cpp:603`): *"the response was cut off at the token limit
  (finish_reason=length); the turn may be incomplete."* The note rides the user
  channel and renders as a status line in the TUI (`tui_session.cpp:31`), so the
  user sees it and the model sees it on the next turn.
- **Recovery.** The loop treats a truncated turn as **continuable**, not final:
  after the notice, the next generation is asked to continue from where it
  stopped (the truncated text is already in the context as the assistant turn).
  This is bounded — at most one automatic continuation per user turn — so a
  model that keeps hitting the cap cannot loop. If the continuation is also
  truncated, the notice repeats and the turn ends; the user decides.
- **Why not auto-compress-and-retry?** Compression is the right tool for a
  *prompt* that is too large, but a `length` finish is a *response* that ran out
  of room. The honest first move is to let the model continue; if the session is
  genuinely saturated, the gate (now reserving) will have already compressed.
  Conflating the two would mask saturation behind a retry.

---

### Invariants

1. **The gate reserves the completion.** The budget the gate measures against is
   always `context_size − completion_reservation(cfg)`. The gate, the governor
   and the request fitter never disagree about the reservation.
2. **The reservation is the full ask.** No fraction, no guess: the harness
   reserves exactly the `max_tokens` it will send.
3. **An unknown window never guesses.** `context_size <= 0` disables the gate as
   today; the reservation only applies to a known budget.
4. **`finish_reason` is captured, never invented.** Empty means the provider did
   not report it, and empty is treated as complete. No dialect fabricates a
   reason.
5. **Truncation is observable.** A `length` finish always produces a harness
   notice; it is never silently sealed as a complete turn.
6. **Recovery is bounded.** At most one automatic continuation per user turn; a
   second truncation ends the turn and leaves the decision to the user.
7. **Context immutability holds.** No new `Context` mutation API; the notice and
   the continuation ride the existing `prompt_copy` / `take_notices` seams.
8. **No wire behaviour changes from Layer 1.** The reservation changes the gate's
   arithmetic, not the request the harness sends.

---

### Scenarios

#### [CB-01] The gate fires with headroom reserved

- **Given**: `context_size = 262144`, `max_tokens = 16384`, prompt at 175k tokens
- **Input**: the compression gate is consulted
- **Expected**: budget is `262144 − 16384 = 245760`; utilisation `175k/245760 ≈
  0.71 ≥ 0.70`, so the gate fires. The response keeps its 16k.
- **On failure**: if the reservation were absent the gate would fire at 183k and
  the response would be cut — the regression this spec prevents.

#### [CB-02] A truncated response is surfaced

- **Given**: a response ends `finish_reason: "length"`
- **Input**: `chat_once` records the turn
- **Expected**: a harness notice names the truncation; the TUI shows it as a
  status line; the turn is marked continuable.
- **On failure**: a silent half-answer is sealed as the turn (today's behaviour).

#### [CB-03] A truncated turn continues once

- **Given**: a truncated turn, the truncated text already in the context
- **Input**: the loop runs the next generation
- **Expected**: the model continues from where it stopped; if the continuation is
  complete, the turn closes normally.
- **On failure**: a second truncation ends the turn with a repeated notice; no
  loop.

#### [CB-04] A provider with no finish_reason is unaffected

- **Given**: a response with no `finish_reason` field
- **Input**: `chat_once` records the turn
- **Expected**: `finish_reason` is empty, treated as complete, no notice. No
  behaviour change for protocols that omit it.
- **On failure**: a false truncation alarm on every turn.

#### [CB-05] An unknown window still disables the gate

- **Given**: `context_size = 0` (probe failed)
- **Input**: the compression gate is consulted
- **Expected**: the gate returns false (no budget), as today. The reservation is
  not applied to a zero budget.
- **On failure**: the gate guesses a budget and compresses on a wrong window.

#### [CB-06] The reservation matches what is sent

- **Given**: any config
- **Input**: the gate, the governor and the request fitter each compute the
  reservation
- **Expected**: all three agree on `request_max_tokens(cfg)`. One helper owns the
  number; there is no second definition to drift.
- **On failure**: the gate reserves one amount while the harness sends another —
  the exact disagreement this spec removes.

---

### Deferred (explicitly out of scope)

- **A default output ceiling when none is advertised.** Capping `max_tokens` to a
  fraction of the window for endpoints with no `model_max_output`. With Layer 1
  the reservation already keeps the response in bounds, so this is a separate
  policy decision, not a fix. Revisit only if truncation persists after Layer 1.
- **Tokenizer-accurate token counting.** Replacing `bytes/4` with the model's
  real tokenizer would make the 70% mark exact. It is a larger change (a
  tokenizer dependency per model family) and orthogonal to the reservation; the
  reservation is correct in token-space regardless of how tokens are estimated.
- **Advertised-output-ceiling catalogue rows.** Adding llama.cpp's `n_ctx`-derived
  ceiling to `kMaxOutput`. llama.cpp publishes no output ceiling, so there is
  nothing to add; if a future server advertises one, the catalogue row is the
  place.

---

### Cross-references

- **Depends on**: `compression/compression-pipeline.md` (the gate),
  `llm-client/rate-governor.md` (the existing reservation),
  `llm-client/agent-loop-reliability.md` (the n_ctx fallback, context
  immutability)
- **Depended on by**: the compression gate spec (budget definition), the
  streaming spec (finish_reason capture)
- **Test coverage**: `tests/compressor_test.cpp` (CB-01, CB-05, CB-06),
  `tests/agent_loop_test.cpp` (CB-02, CB-03), `tests/dialect_openai_test.cpp`
  (CB-04)

---

### Revision history

| Date | Reason |
|------|--------|
| 2026-12-06 | Initial proposal: reserve the completion in the gate, read `finish_reason`, surface and recover from truncation. |