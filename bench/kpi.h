
#ifndef BENCH_KPI_H
#define BENCH_KPI_H

// KPI aggregation: fold the recorder's event stream, the oracle result, the
// resource sample and the template result into one scenario KPI record.

#include <map>
#include <string>

#include "bench/oracle.h"
#include "bench/recorder.h"
#include "bench/resources.h"
#include "bench/template.h"

namespace bench {

// A channel total is complete only when every observed request reported it and
// no request is known to be missing. A partial total is an observed subtotal,
// never a full measurement: the attempt record keeps it separately.
enum class UsageCoverage : int { Unknown = 0, Partial = 1, Complete = 2 };

struct Kpi {
    bool success = false;
    double bullseye = 0.0;
    double tool_call_accuracy = 0.0;
    double arg_precision = 0.0;
    int steps = 0;
    int compressions = 0; // context compactions that ran
    // Compaction accounting (zero when none ran). before = the first attempt's
    // input; after = the last SUCCESSFUL attempt's output, so a re-compaction
    // reports the whole run's reduction. ratio = after/before.
    long compaction_tokens_before = 0;
    long compaction_tokens_after = 0;
    double compaction_ratio = 1.0;
    long compaction_archive_tokens = 0;
    int compaction_failures = 0;
    std::string compaction_error; // last failed attempt's reason
    int bash_cd_prefix = 0;       // bash calls prefixed with `cd <workspace> &&` (redundant)
    int tool_calls = 0;           // executed tool calls (all statuses)
    int tool_failures = 0;        // calls that returned an error
    int tool_denied = 0;          // calls denied by the approval gate
    // Failure taxonomy (BENCH-11): tool_failures split by reason.
    std::map<std::string, int> failure_taxonomy;
    int wasted = 0;
    int redundant = 0;
    int retries = 0;
    int recoveries = 0;
    int steers = 0;
    bool hard_stop = false;
    long wall_ms = 0;
    long bullseye_at_ms = 0;
    double ttft_ms = -1;
    double tps_avg = -1;
    long prompt_tokens = 0;
    long completion_tokens = 0;
    // Whether the endpoint actually reported usage. A zero with no observation
    // is not a measured zero: the attempt record leaves the value unknown.
    bool prompt_tokens_observed = false;
    bool completion_tokens_observed = false;
    UsageCoverage prompt_coverage = UsageCoverage::Unknown;
    UsageCoverage completion_coverage = UsageCoverage::Unknown;
    bool resources_observed = false; // the resource meter was started for this run
    long baseline_rss_kb = 0;
    long peak_rss_kb = 0;
    long cpu_ms = 0;
    int files_touched = 0;
    double artifact_score = 0.0;      // hidden tests passed / total (no template -> 1.0)
    bool compile_ok = false;          // no template -> true
    bool behavior_equivalent = false; // no template -> true
    double structure_checks = 0.0;    // no template -> 1.0
    double prompt_adherence = 0.0;
};

// Compute the KPI record. `final_text` is the run's final assistant reply.
// `bullseye_at_ms` is the wall time until the oracle was fully matched.
Kpi compute_kpi(const EventStream& stream, const OracleResult& oracle, const ResourceMeter& meter,
                const TemplateResult& tmpl, const Checks& prompt_checks,
                const std::string& final_text, long wall_ms, long bullseye_at_ms);

// Compose the success flag from the KPI record + budget enforcement.
bool kpi_success(const Kpi& k, const Scenario& s) noexcept;

// Continuous scoring (0..100 per sub-score and total). Unlike the binary
// success flag, every component earns partial credit, so the score
// discriminates between weak and strong models. Sub-scores:
//   correctness = 0.6*bullseye + 0.4*artifact  (template scenarios)
//              or 0.7*bullseye + 0.3*checks     (otherwise)
//   efficiency = 100 * clamp(1 - 0.10*excess_steps - 0.10*wasted
//                            - 0.20*redundant, 0, 1)       (non-template)
//              = 100 * clamp(1 - 0.10*excess_steps - 0.20*redundant, 0, 1)
//                                                          (template)
//   robustness = 100 * clamp(1 - 0.30*retries - 0.50*recoveries
//                            - 1.00*hard_stop, 0, 1)
//   adherence  = 100 * clamp(prompt_adherence - 0.25*forbidden_calls, 0, 1)
//   total      = 0.50*correctness + 0.20*efficiency + 0.15*robustness
//              + 0.15*adherence
struct Score {
    double correctness = 0.0;
    double efficiency = 0.0;
    double robustness = 0.0;
    double adherence = 0.0;
    double total = 0.0;
};

// Sub-scores: correctness (bullseye + arg_precision, checks_weight knob for
// review scenarios), efficiency (excess steps vs expected, wasted/redundant
// calls), robustness (retries/recoveries/hard stop), adherence (prompt
// checks, forbidden-call penalty). Total =
// 0.40*c + 0.25*e + 0.20*agentic + 0.10*r + 0.05*a. A failed scenario keeps
// its partial credit capped at 60. agentic_score is the tool-economy score
// (compute_agentic); callers pass 100.0 when the scenario has no plan.
Score compute_score(const Kpi& k, const Scenario& s, double checks_ratio, int forbidden_calls,
                    double agentic_score = 100.0) noexcept;

// Agentic performance: distance from the scenario's optimal tool plan.
// The plan is the scenario's declared `optimal_plan` (tool -> count), or the
// oracle's tool mix when absent. plan_deviation is the sum of absolute
// per-tool differences — every missing planned tool, every excess call of a
// planned tool, and every call to an unplanned tool counts one unit (doing
// nothing is a fully missed plan, not a perfect one). plan_ratio is
// plan/actual (1.0 = perfect). The score (0..100) is a strict plan-adherence
// lens — separate from the model-performance Score:
//   100 - 10*deviation - 20*redundant - 25*failures - 25*denied
//        - 30*retries - 50*hard_stop, clamped >= 0
// Scenarios without a plan (empty oracle and no explicit plan) have
// has_plan=false and are excluded from agentic aggregation.
struct Agentic {
    bool has_plan = false;
    int plan_tools = 0;          // optimal tool calls
    int plan_deviation = 0;      // actual - plan (extra calls, signed)
    double plan_ratio = 0.0;     // plan / actual
    double efficiency_pct = 0.0; // plan/actual * 100, capped at 100 (0-100 axis)
    double score = 0.0;          // 0..100 plan-adherence
    std::map<std::string, int> plan_by_tool;
    std::map<std::string, int> actual_by_tool;
};

Agentic compute_agentic(const EventStream& stream, const Kpi& k, const Scenario& s);

} // namespace bench

#endif // BENCH_KPI_H
