
#include "bench/kpi.h"

#include <algorithm>
#include <map>
#include <set>

namespace bench {

namespace {

// Classify a failed tool call by its most specific available signal.
std::string failure_reason(const EventStream& stream, const std::string& tool_name) {
    for (const auto& t : stream.tools) {
        if (t.name != tool_name || t.error.empty())
            continue;
        return t.timeout ? "timeout" : "error";
    }
    return "error";
}

void count_tool_outcomes(const EventStream& stream, Kpi& k) {
    for (const auto& c : stream.calls) {
        if (c.status == "error") {
            ++k.tool_failures;
            ++k.failure_taxonomy[failure_reason(stream, c.name)];
        } else if (c.status == "denied") {
            ++k.tool_denied;
        }
    }
}

int count_steers(const EventStream& stream) {
    int steers = 0;
    for (const auto& r : stream.recoveries)
        if (r.kind == "steer")
            ++steers;
    return steers;
}

// Mean tokens/sec across the stats that reported one; -1 when none did.
double average_tps(const EventStream& stream) {
    double sum = 0.0;
    int n = 0;
    for (const auto& s : stream.stats) {
        if (s.tps >= 0) {
            sum += s.tps;
            ++n;
        }
    }
    return n > 0 ? sum / n : -1.0;
}

int count_files_touched(const EventStream& stream) {
    std::set<std::string> touched;
    for (const auto& e : stream.tools)
        if (e.name == "write" && e.args.is_object() && e.args.contains("path") &&
            e.args["path"].is_string())
            touched.insert(e.args["path"].get<std::string>());
    return static_cast<int>(touched.size());
}

// A missing stats callback is observable through the retry status line: that
// request produced no telemetry, so no channel total can be called complete.
UsageCoverage usage_coverage(const EventStream& s, bool prompt) {
    const int reports = prompt ? s.prompt_reports : s.completion_reports;
    if (reports == 0)
        return UsageCoverage::Unknown;
    if (reports < s.stats_requests || !s.retries.empty())
        return UsageCoverage::Partial;
    return UsageCoverage::Complete;
}

void apply_usage(const EventStream& stream, Kpi& k) {
    k.prompt_tokens = stream.prompt_tokens;
    k.completion_tokens = stream.completion_tokens;
    k.prompt_tokens_observed = stream.prompt_tokens_observed;
    k.completion_tokens_observed = stream.completion_tokens_observed;
    k.prompt_coverage = usage_coverage(stream, true);
    k.completion_coverage = usage_coverage(stream, false);
}

// Resource samples belong together: measured() says whether the meter ran at
// all, so a finished report can tell a sample from a default zero.
void apply_resources(const ResourceMeter& meter, Kpi& k) {
    k.resources_observed = meter.measured();
    k.baseline_rss_kb = meter.baseline_rss_kb();
    k.peak_rss_kb = meter.peak_rss_kb();
    k.cpu_ms = meter.cpu_ms();
}

void apply_template_result(const TemplateResult& tmpl, Kpi& k) {
    if (tmpl.tests_total > 0) {
        k.artifact_score =
            static_cast<double>(tmpl.tests_passed) / static_cast<double>(tmpl.tests_total);
        k.compile_ok = tmpl.compile_ok;
        k.behavior_equivalent = tmpl.behavior_equivalent;
        k.structure_checks = tmpl.structure_checks;
        return;
    }
    k.artifact_score = 1.0;
    k.compile_ok = true;
    k.behavior_equivalent = true;
    k.structure_checks = 1.0;
}

} // namespace

namespace {

// Compaction accounting: the first successful input to the last successful
// output, so a re-compaction reports the whole run's reduction. Ratio is
// conversation-only (system prompt excluded) or it measures nothing.
void apply_compaction_kpi(const EventStream& stream, Kpi& k) {
    k.compressions = stream.compressions;
    for (const auto& c : stream.compactions) {
        if (!c.error.empty()) {
            ++k.compaction_failures;
            k.compaction_error = c.error;
            continue;
        }
        if (k.compaction_tokens_before == 0)
            k.compaction_tokens_before = static_cast<long>(c.payload_tokens_before);
        k.compaction_tokens_after = static_cast<long>(c.payload_tokens_after);
        k.compaction_archive_tokens = static_cast<long>(c.archive_tokens);
    }
    if (k.compaction_tokens_before > 0)
        k.compaction_ratio = static_cast<double>(k.compaction_tokens_after) /
                             static_cast<double>(k.compaction_tokens_before);
}

} // namespace

Kpi compute_kpi(const EventStream& stream, const OracleResult& oracle, const ResourceMeter& meter,
                const TemplateResult& tmpl, const Checks& prompt_checks,
                const std::string& final_text, long wall_ms, long bullseye_at_ms) {
    Kpi k;
    k.bullseye = oracle.bullseye;
    k.arg_precision = oracle.arg_precision;
    k.tool_call_accuracy = oracle.total_calls > 0 ? static_cast<double>(oracle.on_oracle_calls) /
                                                        static_cast<double>(oracle.total_calls)
                                                  : 1.0;
    k.steps = stream.iterations;
    apply_compaction_kpi(stream, k);
    k.bash_cd_prefix = stream.bash_cd_prefix;
    k.tool_calls = static_cast<int>(stream.calls.size());
    count_tool_outcomes(stream, k);
    k.wasted = oracle.wasted;
    k.redundant = oracle.redundant;
    k.retries = static_cast<int>(stream.retries.size());
    k.recoveries = static_cast<int>(stream.recoveries.size());
    k.steers = count_steers(stream);
    k.hard_stop = stream.hard_stop;
    k.wall_ms = wall_ms;
    k.bullseye_at_ms = bullseye_at_ms;
    k.ttft_ms = stream.ttft_ms;
    k.tps_avg = average_tps(stream);
    apply_usage(stream, k);
    apply_resources(meter, k);
    k.files_touched = count_files_touched(stream);
    apply_template_result(tmpl, k);
    k.prompt_adherence = adherence(prompt_checks, final_text);
    k.success = oracle.success && !stream.hard_stop && k.prompt_adherence == 1.0;
    return k;
}

bool kpi_success(const Kpi& k, const Scenario& s) noexcept {
    if (!k.success)
        return false;
    if (s.max_steps > 0 && k.steps > s.max_steps)
        return false;
    if (s.max_wall_ms > 0 && k.wall_ms > s.max_wall_ms)
        return false;
    if (s.min_compactions > 0 && k.compressions < s.min_compactions)
        return false;
    if (s.max_compaction_ratio > 0.0) {
        // A ratio was requested, so a successful compaction must have run:
        // "no compaction" is not a passing measurement.
        if (k.compaction_tokens_before <= 0)
            return false;
        if (k.compaction_ratio > s.max_compaction_ratio)
            return false;
    }
    return true;
}

namespace {

double clamp01(double v) noexcept {
    if (v < 0.0)
        return 0.0;
    if (v > 1.0)
        return 1.0;
    return v;
}

int expected_steps(const Scenario& s) noexcept {
    if (s.expected_steps > 0)
        return s.expected_steps;
    if (!s.oracle.empty())
        return static_cast<int>(s.oracle.size());
    return 5;
}

double correctness_templated(const Kpi& k) noexcept;
double correctness_plain(const Kpi& k, const Scenario& s, double checks_ratio) noexcept;

double correctness_score(const Kpi& k, const Scenario& s, double checks_ratio) noexcept {
    return s.template_dir.empty() ? correctness_plain(k, s, checks_ratio)
                                  : correctness_templated(k);
}

double correctness_templated(const Kpi& k) noexcept {
    return 100.0 * (0.5 * k.bullseye + 0.2 * k.arg_precision + 0.3 * k.artifact_score);
}

double correctness_plain(const Kpi& k, const Scenario& s, double checks_ratio) noexcept {
    // Argument fidelity joins bullseye; the checks_weight knob lets a
    // review scenario (no meaningful tool-step oracle) put its issue
    // checks at the center of correctness.
    const double cw = s.checks_weight;
    return 100.0 * ((1.0 - cw) * (0.75 * k.bullseye + 0.25 * k.arg_precision) + cw * checks_ratio);
}
double efficiency_score(const Kpi& k, const Scenario& s) noexcept {
    const int excess = std::max(0, k.steps - expected_steps(s));
    const double wasted_pen = s.template_dir.empty() ? 0.10 * k.wasted : 0.0;
    return 100.0 * clamp01(1.0 - (0.10 * excess) - wasted_pen - (0.20 * k.redundant));
}

} // namespace

double total_score(const Score& sc, double agentic_score) noexcept {
    return (0.40 * sc.correctness) + (0.25 * sc.efficiency) + (0.20 * agentic_score) +
           (0.10 * sc.robustness) + (0.05 * sc.adherence);
}

Score compute_score(const Kpi& k, const Scenario& s, double checks_ratio, int forbidden_calls,
                    double agentic_score) noexcept {
    Score sc;
    sc.correctness = correctness_score(k, s, checks_ratio);
    sc.efficiency = efficiency_score(k, s);

    sc.robustness = 100.0 * clamp01(1.0 - (0.30 * k.retries) - (0.50 * k.recoveries) -
                                    (k.hard_stop ? 1.0 : 0.0));

    sc.adherence = 100.0 * clamp01(k.prompt_adherence - (0.25 * forbidden_calls));

    sc.total = total_score(sc, agentic_score);
    // A failed scenario (oracle miss, failed checks, budget breach, hard
    // stop) keeps its honest partial credit capped at 60 — near-miss
    // failures still cost, but are never silently halved from an inflated
    // total (that made pass/fail counts and scores diverge).
    if (!k.success)
        sc.total = std::min(sc.total, 60.0);
    return sc;
}

namespace {
// Tool-count plan: the scenario's declared optimal_plan, or the oracle's
// tool mix when absent. Empty when neither provides a baseline.
std::map<std::string, int> tool_plan(const Scenario& s) {
    std::map<std::string, int> plan;
    if (s.optimal_plan.is_object() && !s.optimal_plan.empty()) {
        for (auto it = s.optimal_plan.begin(); it != s.optimal_plan.end(); ++it)
            if (it.value().is_number_integer())
                plan[it.key()] = it.value().get<int>();
    } else {
        for (const auto& step : s.oracle)
            ++plan[step.tool];
    }
    return plan;
}

// Per-tool absolute deviation: every missing planned tool, every excess call
// of a planned tool, and every call to an unplanned tool costs one unit.
// Doing nothing is not a perfect plan — it is a fully missed one.
int tool_deviation(const std::map<std::string, int>& plan,
                   const std::map<std::string, int>& actual) {
    int deviation = 0;
    for (const auto& [tool, want] : plan) {
        const auto it = actual.find(tool);
        deviation += std::abs(want - (it == actual.end() ? 0 : it->second));
    }
    for (const auto& [tool, got] : actual)
        if (!plan.count(tool))
            deviation += got;
    return deviation;
}

double agentic_score(int deviation, const Kpi& k) {
    double score = 100.0;
    score -= 10.0 * deviation;
    score -= 20.0 * k.redundant;
    score -= 25.0 * k.tool_failures;
    score -= 25.0 * k.tool_denied;
    score -= 30.0 * k.retries;
    if (k.hard_stop)
        score -= 50.0;
    return score < 0.0 ? 0.0 : score;
}
} // namespace

Agentic compute_agentic(const EventStream& stream, const Kpi& k, const Scenario& s) {
    Agentic a;
    std::map<std::string, int> plan = tool_plan(s);
    if (plan.empty())
        return a;
    a.has_plan = true;
    for (const auto& p : plan)
        a.plan_tools += p.second;

    std::map<std::string, int> actual;
    for (const auto& c : stream.calls)
        ++actual[c.name];
    const int actual_total = static_cast<int>(stream.calls.size());

    a.plan_by_tool = plan;
    a.actual_by_tool = actual;
    a.plan_deviation = tool_deviation(plan, actual);
    a.plan_ratio = actual_total > 0
                       ? static_cast<double>(a.plan_tools) / static_cast<double>(actual_total)
                       : 0.0;
    a.efficiency_pct = a.plan_ratio * 100.0;
    if (a.efficiency_pct > 100.0)
        a.efficiency_pct = 100.0;
    a.score = agentic_score(a.plan_deviation, k);
    return a;
}

} // namespace bench
