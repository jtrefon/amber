# Persistent research in amber-cli

This development CLI runs the synthetic threshold experiment and observations
from local files, HTTPS pages and MCP resources without an inference endpoint. It stores each study under the
workspace's Amber state directory. Use the same project and state location on
each invocation. No background process runs between commands. Inspect saved studies in the
[TUI Work board](../tui/work-surfaces.md#research-in-the-development-build).
Press `v` in the study to [review and confirm decisions](../tui/work-surfaces.md#review-a-research-decision).
These development features are absent from the published 0.9.0 binary.

## Run a study

Start with a short, unique lowercase ID. These examples use `jq` to read JSON.
Review the charter before approving it, including its scope and limits.

```sh
printf '%s\n' '{"strategy":"empirical","thresholds":[50,105]}' > trial.json
study() { amber-cli --research "$@" --research-id trial --json-out -; }
study start --study trial.json
study inspect
```

If the charter matches your intent, approve exactly the revision and digest
you inspected. In these examples replace the placeholders with returned values.

```sh
study approve --revision 1 --digest '<charter_digest>'
study plan --study trial.json
study run
study review | jq .review
study step --token '<review.token>'
study evidence --evidence-id tuning
study review | jq .review
```

`run` starts the clock. Each `step` executes at most one stage. The first
measures candidates on paired tuning seeds. An invalid threshold such as 105
is recorded as a failure. Only an eligible winner proceeds to holdout. When
review recommends another step, supply the new token and inspect the result.

```sh
study step --token '<new review.token>'
study evidence --evidence-id holdout
study review
study conclude --token '<conclusion token>'
study status
```

The evidence response includes the measurement, candidate diff, seeds,
environment, baseline revision and configuration digest. A conclusion records
a human decision. It does not apply or publish a candidate.

## Observe local evidence

Use a new ID and a study document like the following.

```json
{
  "strategy": "observational",
  "question": "Is the route open?",
  "support": "Open",
  "contradict": "Closed",
  "sources": [
    {"path": "city.txt", "publisher": "city"},
    {"path": "county.txt", "publisher": "county"}
  ]
}
```

Use the same start, inspect, approve, plan and run sequence. Each step needs
both the current token and a fresh grant for exactly `review.next_local`.
For example, the first source above requires the following command.

```sh
amber-cli --research step --research-id roads --token '<token>' --allow-local city.txt --json-out -
```

A missing or mismatched grant leaves the attempt unused. A granted file that
cannot be read is recorded as unavailable. Matching uses complete lines.
Identical content adds no independent support. Inspect individual citations
with `evidence --evidence-id source-1`. You can mix local and remote sources.

## Authorize a remote read

Use one of these source entries in the study's `sources` array.

```json
[
  {"url":"https://example.org/report","publisher":"city"},
  {"server":"archive","uri":"doc://roads","publisher":"archive"}
]
```

Check the publisher, destination and cost before each read. Grant only free
reads. Amber cannot verify a remote provider's billing. The charter records
the source, but each read also requires the current review token and the
exact value of `review.next_web` or both fields of `review.next_mcp`.

```sh
amber-cli --research step --research-id roads --token '<token>' --allow-web https://example.org/report --json-out -
amber-cli --research review --research-id roads --json-out -
amber-cli --research step --research-id roads --token '<new-token>' --allow-mcp archive --resource doc://roads --json-out -
```

The host checks plugin switches and workspace policy denials for `web_fetch`
and `read_resource`. The built-in web provider reads a single HTTPS page
without following redirects. Use plain URLs without credentials, queries or
fragments. Remote locators appear in durable evidence, so omit secrets.

MCP requires an enabled, trusted global server in Amber's user configuration
under `mcp/<server>.conf`. Use an absolute stdio command or an HTTPS endpoint.
A same-name project configuration blocks the read. `AMBER_MCP_SERVERS` can
restrict the server list. Only the selected server connects, after the
attempt is reserved. The host reads a resource and grants no MCP tool calls.
Failed reads count as attempts and leave unavailable evidence. A new review
is required before the next step.

## Decisions and recovery

- `review.action` names the permitted action. Use `step`, `conclude` or
  `stop` with that review's token. An expired or missing clock can recommend
  stopping. Stopping cancels the study with a recorded explanation.
- For `pivot` or `replan`, use `followup --study revised.json --token TOKEN`.
  The follow-up must be observational. A replan keeps the question.
  Inspect `proposal` and use `decide --revision N --accept --reason TEXT`
  or `--reject`. Acceptance requires fresh charter approval, planning and
  execution. Rejection invalidates the previous review token.
- `pause` and `resume` operate between steps. Downtime counts toward the
  wall limit. `cancel --reason TEXT` ends a study. `export --to DIR` writes
  status and bibliography to an existing directory without replacing files.
- On restart, use `status` and `review`. If settlement was saved before the
  transition to review, one more confirmed step recovers that transition
  without repeating the measurement or source read. Unsettled reservations
  and damaged evidence block automatic replay. Inspect the leg and unreadable
  counts before deciding whether to cancel.
- Advanced callers can supply a domain charter, plan or proposal with
  `start --charter FILE`, `plan --plan FILE` or `propose --proposal FILE`.
  Only the two supported protocols above have an executable CLI workflow.

## Automation

Append `--json-out -` for one JSON response with `verb`, `ok`, `exit_code`
and an `error` on failure. `--json-out FILE` reserves a fresh owner-only file
before execution. If output fails, check status before retrying. Exit codes
are 0 for success, 2 for invalid input, 3 for refusal, 4 for stale revision
or token, 5 for missing session or evidence, and 6 for unavailable storage,
lock or output. The CLI serializes commands within each workspace.
