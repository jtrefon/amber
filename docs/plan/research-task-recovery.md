# Task recovery for research (#766)

Both the headless host and the TUI restore their TaskService inventory before plugins bind. The host owns the store, admission port, restricted tool registries and executor. The executor enters the Background request class on its worker thread. The research coordinator polls snapshots and has no worker thread or completion callback. Research ships in the bundled runtime: the `research` plugin registers with the host and the contract below governs its recovery.

## Recovery contract

1. Reserve the attempt against the approved plan before submitting work. Keep the reservation when usage is unknown.
2. Carry the study, leg, attempt and charter revision in the correlation ID. The worker stores this value alongside the owner. If the attached store rejects the initial write, no worker starts. Hosts without a store are suitable for in-memory tests only.
3. Save the returned task ID in the attempt binding. A reservation without a verified binding becomes nonretryable Unknown on recovery. A possibly started task stays in the host inventory for inspection. Recovery never guesses a binding or resubmits that work.
4. Match the binding against the reservation and match task ID, owner and correlation against the restored snapshot. Older records without correlation cannot substantiate a research result. A running task in a crashed host restores as Unknown. A queued task restores as Cancelled under the TaskService restart rules.
5. Settle once from the terminal snapshot. Duplicated reconciliation leaves the settlement intact. TaskInbox delivery stays independent. Damaged attempt history blocks further host launches. Only successful legs from the current revision satisfy dependencies.

## Verification and limits

Run `./run_tests research_host` and `./run_tests research_plugin` after building the tests. The restart tests recreate the store and service, including a real worker using a scripted model. They simulate missing writes and lost completion notifications. They do not simulate a filesystem losing acknowledged writes during power failure.

## Budget enforcement

Entering execution writes a checksummed start time to `.wall` before saving the executing session. Pause and process downtime count. Admission checks the stored clock independently of caller timing and refuses an expired limit, a clock earlier than the recorded start, or a missing or invalid record. This assumes a trusted system clock and local store. Older executing studies without a clock require review. Recovery cannot infer their elapsed time.

Reservation checks run under a nonblocking advisory directory lock. Open or unknown usage retains the reservation. Measured prompt and completion tokens replace the estimate, with saturating arithmetic. On reconciliation the coordinator requests cancellation for a live worker at its reservation or on expiry. An already terminal result is recorded. Cancellation cannot preempt a provider request or enforce a dollar limit. Keep live execution disabled until the host can independently enforce the required limits.

Admission counts the study directory, including evidence and snapshots. The ledger checks space again before binding, publishing empirical evidence and settling. A write that cannot fit leaves the last durable state available for inspection. This is a single-writer check on study files, not a filesystem quota on external artifacts, temporary files or concurrent writers.

The empirical service uses the same durable coordinator and a fixed in-memory evaluator. A worker's generated summary cannot certify its scores. The CLI also routes observational reads through the coordinator. A fresh grant is required for acquisition. Recovery uses settled evidence without reconnecting.
