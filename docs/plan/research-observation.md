# Observational research for #766

The observational strategy is available to [the CLI](../spec/cli/research.md) through ResearchService.
It compares two predeclared statements against named text sources. It makes no
model calls. It does not interpret prose, rank publishers or search the
internet. Activation is the host's: the CLI runs the service directly and the
bundled `research` plugin serves the TUI Work board.

## Run a study

1. Build an ObservationStudy with a question, one supporting line, one contrary
   line and up to 16 ordered sources. Each source has a kind, locator and
   publisher ID. An MCP resource also names the connected server.
2. Submit the charter returned by `study.charter(id)` for human approval. Its
   digest covers the workspace identity, statements and full source list. Adopt
   `study.plan()` and start execution after approval.
3. Call `service.advance_observation(id, access)` once per source. The host
   supplies fresh, exact grants for free reads it has authorized. Keep the
   transport and server manager alive during the call. Reads are synchronous.
   The host must enforce its own connection, network and cost policies.
4. Read `service.observation_report(id)` to see the evidence IDs on each side,
   unresolved and unavailable sources, and byte-identical copies. Look up an ID
   in EvidenceLedger for its locator, matching line numbers, publisher,
   retrieval time in Unix milliseconds and SHA-256 digest. The final step
   enters human review, including when the evidence is incomplete.

## Sources and interpretation

| Kind | Accepted input | Behaviour |
| --- | --- | --- |
| Local | Relative workspace file | Apply workspace confinement and open each component without following symlinks. Reject hidden components and special files. |
| Web | Exact HTTPS URL | Use an authorized WebTransport with redirect following disabled. Require HTTP 200. No discovery, HTML interpretation or link traversal. |
| MCP | Named server and resource URI | Use the existing read-only read_resource tool. The CLI connects only the authorized global server after reservation. No delegated tool calls. The digest covers the text returned by the tool. |

Use credential-free locators. Query strings, fragments and embedded user info
are rejected. Text must be nonempty UTF-8 of at most 64 KiB with no NUL bytes.
Only exact whole-line matches are retained as quotations. CRLF and LF both
work. Other source text never becomes instructions, further URLs or tool
arguments. Unavailable reads get a failure record with a locator-based digest
instead of a document hash. Provider errors and response bodies are not copied
into failures.

Each unique document contributes at most once per side. Two declared publisher
IDs with different documents are needed for a supported or contradicted result.
A publisher ID is an attribution supplied by the approved study. It does not
prove editorial independence. Paraphrases and changed copies require human
review. A single document matching both lines is itself a conflict. Missing or
unmatched evidence, conflicts and unfinished studies stay incomplete.

## Recovery and verification

The coordinator reserves before reading. An attempt settlement contains a
digest of the evidence record. Restart validates the ordered prefix before
selecting the next source. An unsettled reservation, orphaned evidence or
damaged record stops progression for inspection. Reopening a completed study
does not fetch again. Pause and cancellation apply between reads. A late
response cannot contribute a finding.

Run `make test` and then `./run_tests research_observation`. Tests use scratch
files, controlled web responses and the local MCP echo fixture. Live provider
qualification and the TUI remain separate integration work.
