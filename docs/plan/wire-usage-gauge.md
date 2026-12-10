# Proposal: the token meter reports the wire, split by cache

**Verified against:** the session ledger in `tui/usage_ledger.h`, the
per-response counters in `docs/spec/llm-client/prompt-caching.md`, and the
status segment `render_tokens` in `lib/core_segments.cpp`.

Status: **accepted.** The meter and the Responses cache field follow this
contract.

When accepted, this replaces one sentence of
`docs/spec/tui/usage-ledger.md`: "`↑` is the sum of per-request prompt
tokens". The ledger, the sources, and persistence stay. The context fill
is unchanged.

## Why this exists

The `↑` figure adds every call's full prompt. A later call's prompt
already contains the earlier transcript, so the same tokens are added
again. On a recorded OpenCode Go session the ledger held upstream
6,806,746 and downstream 49,676, while the last request (`ctx_used`) was
123,886 and `cache_read` was 2,731,392. The fill bar was the session
length. The arrow was a sum of resends, with no split between the delta
billed in full and the prefix billed at the cache discount.

The fill bar already answers how full the window is and how close
compaction is. The token meter should not repeat it. Cache is a property
of the prompt the provider just received. Generated tokens are never a
cache read.

## Goal

The meter answers, for this session: how much upstream was billed at full
price, how much upstream was a cache read, and how much was generated.

Non-goals:

- Querying a provider for a session total. Go `/usage` is the plan
  allowance (the h/w/m meter). No protocol here exposes "tokens for this
  amber session".
- Deriving the discount from context size plus what compaction removed.
  That sum is how big the transcript has been. Only the usage object on
  each response knows what the provider reused.
- Changing compaction, tool pagination, or the fill bar.

## The numbers

Each completed call already arrives as `UsageSample` and is summed into
`UsageTotals`. After the dialect normalizes a response, `prompt_tokens`
is the whole upstream count and `cache_read_tokens` is the discounted
subset of it. `completion_tokens` is downstream and is not split.

For one source, and for `tree()`:

| Shown | Formula | When |
|---|---|---|
| Full price | `prompt − cache_read − cache_write` | `measured_cache` |
| Discounted | `cache_read` | `measured_cache` |
| Upstream | `prompt` | cache not reported |
| Downstream | `completion` | always, once `measured` |

`cache_write` is included in the Anthropic prompt (a cache creation, not
a discount) and is `-1` on OpenAI-compatible and Gemini, where `add()`
does not record it. Subtract it only when it was reported, so a write is
not shown as full-price delta or as a discount. `/usage` keeps the write
on its own, which is what makes the three upstream pieces add back to
`prompt`.

If `cache_read` (or `cache_write`, when reported) is greater than
`prompt`, the provider did not mean a subset. The meter shows the
upstream total and no split, the same as an unreported cache. A negative
full-price figure is that case.

`-1` stays "not reported". It is never treated as zero. A reported `0`
is a real miss and counts as full price.

## What each protocol already reports

The dialect is the only place that knows whether the raw field is a
subset or a disjoint piece. The meter consumes the normalized totals and
does not branch on provider.

| Protocol | Upstream total (`prompt`) | Discount (`cache_read`) | Write |
|---|---|---|---|
| OpenAI chat | `prompt_tokens`, which includes `cached_tokens` | `prompt_tokens_details.cached_tokens` | not reported |
| OpenAI Responses | `input_tokens`, which includes `cached_tokens` | `input_tokens_details.cached_tokens` | not reported |
| Anthropic | `input + cache_read + cache_creation` (summed in the dialect today) | `cache_read_input_tokens` | `cache_creation_input_tokens` |
| Gemini | `promptTokenCount`, which includes the cache | `cachedContentTokenCount` | not reported |

The Responses row is the hole. `note_responses_done` records
`input_tokens` and `output_tokens` and does not read
`input_tokens_details.cached_tokens`. A Responses-only model (SubQ
Savant on OpenCode Go) can then show an upstream total with the cache
half missing. Reading that field, and the streamed equivalent, is part
of this change. The same function records `output_tokens` as downstream
and does not look for a cache field there.

## The bar

The fill bar is untouched. It remains the last request's prompt over the
window.

The token segment, when cache was reported:

```
↑4.1m ↺2.7m ↓50k
```

`4.1m` is full price. `↺2.7m` is the discount: the mark sits in front of
the count, because a letter after the unit (`2.7mc`) reads as part of
the unit. ASCII terminals draw `@` instead of `↺`. `↓50k` is generated.
When cache was not reported, the segment stays the upstream total:

```
↑6.8m ↓50k
```

A non-zero cache write is not given a third count on the bar. `/usage`
prints it, so the bar stays two upstream numbers plus downstream.

The existing cache segment (`cache N%`, last few calls inside the TTL)
stays. It answers whether the cache is warm now. It is not this
session's discounted total.

## Persistence

No new meta keys. `session_usage_*_prompt_tokens`,
`session_usage_*_cache_read_tokens`, and
`session_usage_*_completion_tokens` are already the sums. A reload
displays the split from those fields. A session saved before cache was
measured has `measured_cache` false and renders the unsplit upstream
total.

`/usage reset`, fork `inherited`, and the source split (main,
sub-agents, compression, watch) are unchanged. The split is applied to
whatever `tree()` already summed.

## Tests

- A fixture with OpenAI `prompt_tokens` 100 and `cached_tokens` 80
  renders `↑20 · 80 cached ↓…`, and the same totals round-trip through
  session meta.
- An Anthropic fixture whose prompt is the sum of input, cache read, and
  cache creation subtracts both read and write from the full-price
  figure. `/usage` still shows the write.
- A usage object with no cache field renders the unsplit upstream total
  and does not show `cached`.
- `cached_tokens` greater than the prompt renders the unsplit total.
- A Responses `response.completed` usage with
  `input_tokens_details.cached_tokens` sets `cache_read` on the decoder,
  streamed and buffered.
- The context fill is still the last request over the window, not the
  session sum.
