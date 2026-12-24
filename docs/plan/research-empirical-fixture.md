# Empirical research fixture for #766

Run `make test` to build the suite, then `./run_tests research_empirical` to repeat the six cases. The fixture links only into the tests. Each case creates and removes its own temporary research store.

The trusted test driver uses ResearchService to submit and approve the exact charter, adopt the plan and enter execution. It calls ThresholdExperiment::step serially with cumulative elapsed seconds, once per stage. The driver owns the store and clock. Pause and cancellation take effect between calls. An unsettled reservation blocks replay after interruption.

The evaluator accepts two integer thresholds. It creates a fresh classifier per arm in memory. It owns the labels, sample generator and metric. No candidate code executes. This tests the evaluation protocol on synthetic data and provides no isolation for running external programs.

| Stage | Seeds | Correct per 100 at threshold 30 | Correct at threshold 50 |
| --- | --- | --- | --- |
| Tuning | 17, 29, 43 | 82, 80, 81 | 100, 100, 100 |
| Holdout | 101, 127, 149 | 76, 81, 80 | 100, 100, 100 |

The other candidate, 105, is outside 0–99 and remains in tuning evidence as invalid. Each arm uses the same samples as its baseline. Improvement requires a gain above one on every seed. Regression requires a loss above one on every seed. Other valid results are inconclusive. The observed range describes these seeds only.

The evaluator chooses the improving candidate with the largest total gain, breaking ties by input order. On restart it recomputes tuning and checks the stored evidence before reserving holdout. Without an eligible winner, it leaves the tuning evidence available and refuses holdout. The seeds are public and the two splits may share feature values. The one-shot rule applies within a trusted study store.

Read the diff and pairs in the excerpt of the tuning and holdout EvidenceLedger records. Human review remains manual. This fixture has no promotion action, host task integration, observational acquisition or CLI/TUI entry point.
