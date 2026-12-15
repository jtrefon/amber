
#ifndef BENCH_RUNNER_H
#define BENCH_RUNNER_H

// Scenario runner: per-scenario temp workspace, Agent construction (mirrors
// src/main.cpp), recorder + resource meter wiring, execution, scoring.
// Hermetic mode uses FakeClient; live mode uses the engine's default
// HttpLLMClient factory. A fresh Agent per scenario (isolation).

#include <string>
#include <vector>

#include "bench/kpi.h"
#include "bench/report.h"
#include "bench/scenario.h"

namespace agent {
struct Config;
}

namespace bench {

struct RunOptions {
    bool live = false;
    std::string profile; // profiles.json key ("" = none)
    int repeat = 1;
    // Milliseconds between repeats. A live endpoint that throttles a burst (the
    // free tiers do) turns a repeat set into "unmeasured" runs otherwise, and a
    // distribution of failures is not a distribution of the model.
    int repeat_gap_ms = 0;
    std::string model;           // explicit model override (live)
    bool matrix = false;         // run every declared variant cell
    std::string variant;         // select one key=value cell
    double temperature = -1;     // <0 = leave default
    std::string thinking;        // "" = leave default; "on"/"off"/"auto"
    int thinking_budget = -1;    // <0 = leave default
    std::string debug_dir;       // per-scenario wire + conversation logs
    agent::json policy_override; // --policy FILE; null = use the scenario's policy
    std::string policy_name;     // --policy NAME; a named policy-zoo member
    bool policy_matrix = false;  // --policy-matrix; run every named member
    // Recorded provider exchanges replayed through the real HttpLLMClient
    // against a loopback endpoint. Empty = no trace.
    std::string trace_path;            // --trace FILE
    std::string trace_mode = "strict"; // --trace-mode strict|shape
    // Record a live run through the loopback recorder. Manual only: CI never
    // sets this, and a hermetic run is refused.
    std::string trace_out;      // --trace-out FILE
    std::string trace_source;   // --trace-source NOTE
    std::string trace_provider; // --trace-provider NAME
    std::string trace_dialect;  // --trace-dialect openai|anthropic|gemini
    // Force-join the scenario's background tasks before scoring. A task still
    // running at this cap fails the scenario by name instead of changing the
    // score with timing. AMBER_BENCH_JOIN_MS overrides it.
    int task_join_ms = 30000;
    // Plugins this run switches off, applied without persisting. A run that
    // disables nothing measures the shipped configuration.
    std::vector<std::string> disable_plugins;
};

// Whether the scenario can run under these options: a hermetic script (or a
// trace/policy) must exist for a non-live run, the platform must be supported,
// and the effective policy must be structurally valid. Shared by the corpus
// selection and the runner so the manifest describes exactly what runs.
bool scenario_runnable(const Scenario& s, const RunOptions& opts, std::string& reason);

// Resolve the live run configuration (global config, project defaults, env,
// and CLI/profile overrides) without probing the endpoint. The run path adds
// server auto-detection afterwards; the manifest path records this resolution
// so a manifest cannot trigger network I/O.
agent::Config resolve_live_config(const RunOptions& opts);

// Record the observed, non-secret effective configuration on the run meta.
// URL credentials are stripped when stored; keys are never copied.
void record_effective_config(RunMeta& meta, const agent::Config& cfg);

// Run one scenario to completion; returns a full report. `err` carries the
// failure description when the scenario could not be executed at all.
//
// `meta` comes back with `plugins` filled in the first time it is empty: the
// plugin set follows from the run options, so every scenario in a run has the
// same one, and recording it once is enough to make two runs comparable.
ScenarioReport run_one_scenario(const Scenario& s, const RunOptions& opts, RunMeta& meta,
                                std::string& err);

// Run a batch of scenarios serially (resource KPIs need isolation).
std::vector<ScenarioReport> run_scenarios(const std::vector<Scenario>& scenarios,
                                          const RunOptions& opts, RunMeta& meta);

} // namespace bench

#endif // BENCH_RUNNER_H
