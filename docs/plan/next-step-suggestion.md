# Proposal: a next-step suggestion on the idle prompt

**Verified against:** `Agent::advance_turn` / `push_reply` in `lib/agent.cpp`
(the assistant message is sealed before `close_with`), the stream buffer in
`EventRouter::on_token`, the composer shadow in `CommandLine::recompute` and
`on_tab`, and the prefix contract in `docs/spec/llm-client/prompt-caching.md`.

Status: **accepted.** The strip-before-seal path is the contract.

## Why this exists

After a turn that leaves one obvious continuation, the user already knows
what they would type. Claude Code puts those words in the empty prompt as
ghost text: Tab accepts them, Enter sends them. The words come from the
model, for this conversation, and a turn with no single continuation
leaves the prompt empty.

The feature is worth shipping only while it stays inside the reply that
was already generated. A second request, or a suggestion stored in the
conversation, spends the session again for a sentence.

## Goal

When the foreground turn has finished and the prompt is empty, the
composer may show one short utterance in the user's voice. Tab copies it
into the line. Enter is still what sends it. Typing anything else
dismisses it.

Non-goals:

- A helper agent, a follow-up completion, or any request besides the
  turn the user already started.
- Sending the suggestion on Tab. Tab fills the line. The user sends it.
- A suggestion while tools are still running, or on a cancelled turn.
- Persisting the suggestion in the session, the log's assistant event,
  or the context stack.
- Hardcoded situations ("if the reply is a list, suggest item 1"). The
  model decides that a continuation exists. The harness only checks the
  shape.

## Where the line comes from

The model writes it at the end of the closing reply, as one final line:

```
[next] ok, go ahead with items 1, 2 and 3
```

The visible reply is unchanged in purpose. The closing line the system
prompt already asks for stays the words the user reads. `[next]` is the
words they would type, and only when one continuation is obvious. A
reply with several reasonable continuations, or with nothing to add,
ends on the visible text and has no such line.

The instruction is a short paragraph in `prompts/system.md`, descriptive
in the same voice as the rest of that file. It names the line, when it
is present, and that its absence is the ordinary ending. It does not
list situations.

Adding that paragraph changes the stable prefix once, the same as any
other edit to the system prompt. After that write, the paragraph sits in
tier 1 and is cached with the rest of the prompt.

## Cache

The provider caches the request it was sent. That request ends at the
user message (the Anthropic breakpoint is on the last user turn; other
protocols cache the same leading bytes). The suggestion is part of the
completion. Completions are not in the prefix.

The following request is the same system prompt and the same history
through that user message, then the stored reply, then whatever the user
actually submitted. Those leading bytes match whether the user accepted
the suggestion, typed their own message, or left the prompt alone. The
prefix hits. Declining the line does not refill the session.

The stored reply is the visible text. The `[next]` line is removed
before `context_.push`, so it is not an earlier turn and it is not a
harness block. Nothing is inserted in front of the history, and no
sealed message is rewritten. That is the whole cache invariant:

| Event | Prefix |
|---|---|
| Suggestion stripped, user types their own message | hit, then the stored reply and the new message |
| Suggestion stripped, user accepts it and sends | hit, then the stored reply and that sentence as the user message |
| Suggestion ignored, no new turn | no request |
| System prompt edited to add the paragraph | one refill, at the edit |
| Suggestion left on the assistant message | hit, but the line is re-sent on every later turn |
| Suggestion pushed as a system or harness block | miss, every turn |
| Second call that replays the conversation | a full read; cheap only when the prefix is already warm |

The last three rows are the designs this proposal refuses. A helper that
only reads a snapshot would not invalidate the prefix, and it would
still send the session again on a provider that is not caching. The line
belongs on the completion that is already being paid for. Its cost when
the model emits it is those completion tokens, once. When the model
omits it, the cost is zero.

## Strip, then seal

`advance_turn` copies `reply.content` and then `push_reply` moves the
message onto the stack. The strip happens on that content before the
push, and only on the closing reply: a message that carries tool calls
is a mid-turn step, and a harness notice is the harness speaking. Both
are stored as they are.

`close_with`, `on_assistant`, and the `assistant` log event all receive
the stripped text, so a replay of the log shows what was stored. The
suggestion itself is not an assistant event. The host learns it from the
value `finish_turn` already returns to the window, alongside the
visible reply.

A trailer inside a worker's closing reply is stripped the same way, so
the marker never enters that worker's context. It does not become the
parent's ghost text. The composer shows the suggestion from the
foreground window's own closing reply.

Compression, session save, and restore see the stored messages only.
There is no new meta key.

## What the stream shows

Tokens land in `stream_buf` as they arrive, and the painter shows that
buffer. A closing `[next]` line must not flash in the transcript.

The painter holds back the current trailing line once that line's prefix
is `[next]`. Earlier lines paint as they do today. When the turn closes,
a held line that parses becomes the suggestion and is dropped from the
buffer. A held line that does not parse is released into the transcript
and stored with the reply, so a model that mentions the marker in prose
is shown rather than silently eaten. A turn that ends another way
(tool call, cancel, truncation) releases anything it was holding.

## What the harness accepts

A pure function takes the closing text and returns the visible reply
plus an optional suggestion. It accepts the line only when all of these
hold:

- It is the final line, and the line begins with `[next] `.
- What follows is a single line of at most 160 characters, with no
  leading or trailing empty line required.
- It does not end with `?`.
- It is not the assistant speaking about itself. A line that begins with
  "I" is the model's voice, not the user's.

Anything else leaves the reply untouched, including the marker if the
model wrote one that failed the check. An empty prompt is the result of
omission, not of a rejected line the user should see.

## The composer

The shadow in `CommandLine` is the rest of a slash command, and
`recompute` clears it unless the line starts with `/` and the cursor is
at the end. The suggestion is a second source, used only while the input
is empty. The slash shadow wins as soon as the user types `/`. Any other
edit clears the suggestion.

Tab on an empty line with a suggestion inserts that text and does not
send it. Tab on a slash line keeps today's completion behaviour. The
suggestion is dropped when the window becomes busy, when the user
switches windows, and when the next closing reply replaces it. A window
that was not the one that finished the turn does not show it.

The ghost is dim, in the same place as the completion shadow. No new
status-bar cell.

## Tests

- The parser returns the visible reply and the utterance for a final
  `[next]` line, and returns the original text for a missing line, a
  mid-reply marker, a question, an "I ..." line, and a line over 160
  characters.
- A closing reply with a valid trailer is the visible text on the
  context stack. The stack gains no extra message. A tool-call reply
  that happens to contain the marker is stored whole.
- The request built for the following user message has the same prefix
  it has today: the suggestion is not a system block and not a harness
  tail. This is the same shape of assertion as
  `agent_placed_injected_blocks_after_the_system_prompt_keeps_the_prefix`.
- An empty composer shows the suggestion. Tab inserts it and does not
  submit. A character clears it. A line that starts with `/` still
  completes commands.

## Sign-off

Safe to implement as specified. The implementation waits on acceptance
of this document. A change that stores the line, or that asks a second
model to write it, is a different proposal.
