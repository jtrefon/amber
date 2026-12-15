
#ifndef BENCH_REPORT_H
#define BENCH_REPORT_H

// Report rendering: per-scenario KPI records aggregated into text/JSON output.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bench/kpi.h"
#include "bench/probe.h"
#include "bench/scenario.h"

namespace bench {

// One plugin as the run saw it. Recorded per run because plugin state decides
// which tools exist and what the prompt says: without it, a result produced
// with `search` switched off is indistinguishable from one without.
struct PluginRecord {
    std::string id;
    bool enabled = false;
    std::string tier; // "bundled" | "external"
};

// One measured attempt of a repeated scenario. The aggregate fields on
// ScenarioReport (score_median, repeat_*) stay the presentation summary; these
// records are the evidence. Every attempt is kept, including the ones the
// median does not represent, so a passing median cannot conceal a failed run.
// Only signals the runner actually observed are filled: an absent usage value
// is nullopt, never an inferred zero. No transcripts or credentials are stored.
struct AttemptRecord {
    int ordinal = 0; // stable 1-based position in the repeat order
    double score = 0.0;
    bool success = false;
    std::vector<std::string> failures;
    std::vector<std::string> failure_categories; // derived from observed KPI signals
    bool hard_stop = false;
    int compaction_failures = 0;
    int tool_calls = 0;
    int tool_failures = 0;
    int tool_denied = 0;
    int retries = 0;
    long wall_ms = 0;
    double ttft_ms = -1;               // -1 = the endpoint reported no first-token time
    std::optional<long> prompt_tokens; // complete total only; null when partial
    std::optional<long> completion_tokens;
    std::string prompt_coverage = "unknown"; // unknown | partial | complete
    std::string completion_coverage = "unknown";
    std::optional<long> prompt_tokens_subtotal; // observed sum when not complete
    std::optional<long> completion_tokens_subtotal;
    std::optional<long> baseline_rss_kb;
    std::optional<long> peak_rss_kb;
    std::optional<long> cpu_ms;
};

// What the binary can prove about itself at run time. `binary_sha256` is
// read from the running executable; `source_*` is the checkout state observed
// at run time, not a claim that the binary was built from that revision.
struct BuildProvenance {
    std::string engine_version;
    std::string build_date;
    std::string binary_path;
    std::string binary_sha256;
    std::string source_revision;
    bool source_dirty = false;
    bool source_observed = false;
    // The revision compiled into this binary. Empty when the build was dirty
    // or could not name a revision. It is not the checkout observed at run time.
    std::string compiled_revision;
    bool binary_matches_checkout = false;
    // "binary-digest" when the digest was read, "none" when the executable
    // could not be read. There is no stronger attestation without build-system
    // support, and this field must not be read as one.
    std::string attestation = "none";
};

BuildProvenance observe_build(const std::string& source_root);
// Records compiled_revision beside the observed checkout. A match requires a
// non-empty compiled revision, an observed clean checkout, and equal ids.
void bind_binary_provenance(BuildProvenance& provenance, std::string_view compiled_revision);
// An endpoint with a query, fragment, or userinfo is omitted. Those parts can
// carry a credential, and a qualification report does not keep them.
std::string public_endpoint(std::string_view url);

// The non-secret build block a report and a corpus manifest both carry.
agent::json build_provenance_json(const BuildProvenance& b);

struct RunMeta {
    // 0 for a fresh run (emitted as the current schema); set from a parsed
    // artifact so re-rendering a legacy report never upgrades its evidence.
    int schema_version = 0;
    std::string run_id;
    std::string mode; // "hermetic" | "live"
    std::string profile;
    std::string model;
    std::string reasoning; // "on" | "off" | "auto" (cfg.thinking)
    // What the run did with background work after each scenario: the join
    // deadline, so a score can be read next to its policy.
    std::string task_policy;
    std::string engine_version;
    std::string timestamp;
    std::vector<PluginRecord> plugins;
    // Effective, non-secret host configuration at run time. Provider/model/
    // profile/parameters are recorded; keys and URL credentials are not.
    std::string provider;
    std::string api_base;
    std::string temperature;          // canonical string, empty when default
    double temperature_number = -1.0; // observed numeric temperature; <0 falls back
    std::string reasoning_effort;     // observed cfg.reasoning_effort
    int thinking_budget = -1;         // observed soft cap; <= 0 means unset
    bool config_recorded = false;     // runtime observation flag, not serialized
    // Candidate build and the corpus manifest that selected the run. The
    // manifest is embedded so a stored report names exactly what it measured.
    BuildProvenance build;
    agent::json corpus = agent::json::object();
};

// The effective non-secret run configuration a schema-3 report and a manifest
// both carry: provider/model/profile plus the parameters the run observed.
agent::json effective_config_json(const RunMeta& meta);

struct ScenarioReport {
    // One user turn of a multi-turn scenario. The aggregate fields above stay
    // the score; these say where the tokens and calls went.
    struct Turn {
        int index = 0;
        std::string prompt;
        std::string final_text;
        long prompt_tokens = 0;
        long completion_tokens = 0;
        int tool_calls = 0;
        long wall_ms = 0;
        bool success = true;
        std::vector<std::string> failures;
    };

    std::string name;
    std::string suite;
    // Stable corpus identity and input fingerprints copied from the selected
    // scenario. Empty for a report produced outside a selection (a probe).
    std::string id;
    std::string variant;
    std::string source_sha256;
    std::string inputs_sha256;
    Kpi kpi;
    Score score;
    Agentic agentic;
    int difficulty = 3;
    std::string reasoning;                                       // cfg.thinking at run time (live)
    std::string final_text;                                      // the agent's final answer
    std::vector<std::pair<std::string, std::string>> tool_calls; // name, args
    // Per-call telemetry (BENCH-11): the post-mortem story for every
    // executed call — status, error text, timeout/denied flags, duration.
    struct ToolDetail {
        std::string name;
        std::string args;
        std::string status; // ok | error | denied | timeout
        std::string error;
        bool denied = false;
        bool timeout = false;
        long duration_ms = 0;
    };
    std::vector<ToolDetail> tool_details;
    // Calls issued within a single step (one LLM turn): max + total.
    int max_calls_per_step = 0;
    int total_steps = 0;
    // Plan metrics (BENCH-09): adherence to the oracle in dependency order,
    // adaptation after a failure, and dependency-order violations.
    double plan_adherence_ratio = 0.0; // oracle steps matched in order / total
    bool replan_adapted = false;       // a different call followed a failure
    bool dependency_violation = false; // ordered oracle steps matched out of order
    // Loop-control metrics: how fast a loop broke, and whether steering worked.
    int breakout_latency = 0;     // steps until loop detection fired (0 = none)
    bool steer_effective = false; // received a steer AND completed
    // calls_per_step distribution: mean + p95 (max is max_calls_per_step).
    double calls_per_step_mean = 0.0;
    double calls_per_step_p95 = 0.0;
    bool templated = false; // static-template scenario
    std::vector<std::string> failures;
    std::vector<Turn> turns; // empty for a one-shot scenario

    // Repeat aggregation (BENCH-01): when a scenario ran N times, the report
    // is the median run and these carry the population statistics. The raw
    // per-run totals stay in repeat_scores for audit.
    int repeat_n = 1;
    double score_median = 0.0;
    double score_stddev = 0.0;
    std::vector<double> repeat_scores;
    // Per-run token totals, so a repeated scenario reports what the answer cost
    // as a distribution rather than one representative number. The score says
    // whether the model got there; these say what it spent on the way.
    std::vector<long> repeat_prompt_tokens;
    std::vector<long> repeat_completion_tokens;
    // Runs in the population that produced no usage at all (a throttled or
    // refused request): their outcome still counts in the score, but a zero is
    // not a sample of what the answer cost, so it stays out of the token spread
    // and is reported by count instead.
    int repeat_unmeasured = 0;
    // Every attempt, in run order. Empty when rehydrating a legacy report:
    // missing or malformed records are not reconstructed from the legacy
    // aggregates, which only describe the representative run.
    std::vector<AttemptRecord> attempts;
};

// Difficulty-weighted aggregate of per-scenario totals: 0..100 (×10 = /1000).
// With repeats, pass the aggregated (median) reports — see aggregate_repeats.
double run_score(const std::vector<ScenarioReport>& reports) noexcept;

// BENCH-02 — discrimination-weighted aggregation (the resolution engine).
// Participation trophies must not move the score: each scenario's weight is
// the standard deviation of its totals across the model population, so a
// scenario everyone solves contributes ~0 and a separator dominates the
// deltas between near-identical models.
// Population = the per-model runs fed to a comparison (vector of runs, each
// a vector of ScenarioReport). Weights are KEYED BY SCENARIO NAME — a
// reordered or incomplete run still aligns correctly.
std::map<std::string, double>
discrimination_weights(const std::vector<std::vector<ScenarioReport>>& population);

// Difficulty x discrimination weighted score. A scenario missing from the
// weight map contributes nothing (weight 0). An empty map falls back to the
// plain difficulty-weighted score (single-file runs have no population).
double run_score_discriminative(const std::vector<ScenarioReport>& reports,
                                const std::map<std::string, double>& weights) noexcept;

// 95% CI for the median-of-medians model score under the given weights
// (bootstrap of the weighted score). With an empty weight map this is the
// plain difficulty-weighted CI; with discrimination weights it matches
// run_score_discriminative. Returns -1.0 when any scenario lacks repeat data.
double model_score_ci(const std::vector<ScenarioReport>& reports,
                      const std::map<std::string, double>& weights = {});

// Median of a sample.
double median(std::vector<double> values) noexcept;

// Sample standard deviation (0 when n < 2).
double stddev(const std::vector<double>& values) noexcept;

// The prompt/completion token spread across a repeated scenario, empty for a
// single run: a one-run baseline must not claim a distribution it never saw.
std::string token_spread_suffix(const ScenarioReport& r);

// Collapse N runs of one scenario into a single median report carrying the
// population statistics. Single-run input still initializes the metadata
// (repeat_n = 1, score_median = score, repeat_scores = {score}).
ScenarioReport aggregate_repeats(const std::vector<ScenarioReport>& runs);

// 95% confidence interval for a model score built from per-scenario medians
// (difficulty-weighted pooled variance): 1.96 * sqrt(sum(w^2 * s_i^2)) / sum(w).

// The resolution rule: two models differ meaningfully only when their score
// gap exceeds the combined confidence interval.
bool resolvable(double ci_a, double score_a, double ci_b, double score_b) noexcept;

// BENCH-03 — reference-anchored calibration (the headroom contract).
// The reference model (index into the population) must land at the anchor
// (target = 50 on the 0-100 scale, i.e. 500/1000): the ladder de-weights what
// the reference solves well and weights what it fails, leaving the top of the
// chart open for larger models. Reporting + guidance only — difficulties are
// tuned by the maintainer from the suggestions.

// The reference's plain difficulty-weighted score.
double reference_score(const std::vector<std::vector<ScenarioReport>>& population,
                       size_t reference) noexcept;

// Continuous per-scenario weights centering the reference exactly at the
// anchor for a balanced population (w = target / |score - target|, clamped).
std::vector<double> anchor_weights(const std::vector<std::vector<ScenarioReport>>& population,
                                   size_t reference, double target = 50.0);

// Integer difficulty suggestions in [1, 6], monotonic in the reference score;
// applying them never worsens the anchor deviation.
std::vector<int> suggest_difficulties(const std::vector<std::vector<ScenarioReport>>& population,
                                      size_t reference, double target = 50.0);

// |reference_score - target|.
double reference_anchor_deviation(const std::vector<std::vector<ScenarioReport>>& population,
                                  size_t reference, double target = 50.0) noexcept;

// 100 - best model score in the population: the chart must have a top.
double headroom(const std::vector<std::vector<ScenarioReport>>& population) noexcept;

std::string render_text(const std::vector<ScenarioReport>& reports, const RunMeta& meta);

std::string render_json(const std::vector<ScenarioReport>& reports, const RunMeta& meta);

// The harness scorecard as JSON. `with_probes` adds the per-probe detail; the
// combined report keeps the summary only.
agent::json harness_json(const HarnessScorecard& sc, const std::vector<ProbeResult>& probes,
                         bool with_probes);

// Rehydrate a stored JSON report (render_json output) into reports + meta.
// Legacy files without the repeat fields default score_median to score.
bool parse_report_json(const agent::json& j, RunMeta& meta, std::vector<ScenarioReport>& reports);

// Markdown report: score table + failure details (for BENCHMARK.md).
std::string render_markdown(const std::vector<ScenarioReport>& reports, const RunMeta& meta);

// Markdown comparison of multiple model runs: scenario × model score matrix
// followed by per-model detail sections.
std::string render_markdown_comparison(
    const std::vector<std::pair<RunMeta, std::vector<ScenarioReport>>>& runs);

// Full diagnostic scorecard: dimension-by-dimension KPI aggregates with
// verdicts, per-suite matrix, per-failed-scenario diagnosis, and run-wide
// signals — the "where is the harness failing, and how" view.
std::string render_scorecard(const std::vector<ScenarioReport>& reports, const RunMeta& meta);

} // namespace bench

#endif // BENCH_REPORT_H
