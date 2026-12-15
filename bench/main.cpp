
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "agent.h"
#include "agent/data_path.h"
#include "agent/version.h"
#include "agent/workspace.h"
#include "bench/binary_driver.h"
#include "bench/policy.h"
#include "bench/policy_zoo.h"
#include "bench/trace_store.h"
#include "bench/probe.h"
#include "bench/data_root.h"
#include "bench/report.h"
#include "bench/runner.h"
#include "bench/scenario.h"
#include "bench/shape_replay.h"
#include "bench/state_reaper.h"

namespace fs = std::filesystem;

namespace {

void print_command_help() {
    std::cerr
        << "Commands:\n"
        << "  list                        list available scenarios\n"
        << "  manifest                    selection + input digests (no inference)\n"
        << "  run                         run scenarios (hermetic fake LLM by default)\n"
        << "  validate-template <scenario> prove a coding template's hidden tests pass\n"
        << "  record [options]            record one live scenario's exchanges into --trace-out\n"
        << "  report <results.json>...     re-render stored JSON report(s);\n"
        << "                               multiple files render a model comparison\n"
        << "  delta <a.json> <b.json>      win/lose/stagnate per-scenario KPI delta\n"
        << "  scorecard <results.json>     full diagnostic: dimensions, per-suite,\n"
        << "                               failed-scenario diagnosis, signals\n"
        << "  calibrate <results.json>...  reference-anchored calibration: headroom, anchor\n"
        << "                               deviation, suggested difficulties\n"
        << "  reap-state                   remove old bench scenario state; dry run by default\n"
        << "  shape-replay <log.jsonl>...  replay recorded sessions through a context shaper;\n"
        << "                               reports tokens saved and how often a dropped span\n"
        << "                               is referenced later\n\n";
}

void print_option_help() {
    std::cerr << "Options:\n"
              << "  --suite NAME     filter by suite\n"
              << "  --scenario NAME  run a single scenario\n"
              << "  --matrix         run every declared variant cell\n"
              << "  --variant K=V    run one variant cell\n"
              << "  --live           use the real model (amber.conf / env / flags)\n"
              << "  --profile NAME   model profile from bench/profiles.json\n"
              << "  --model NAME     model override (live)\n"
              << "  --driver KIND    inproc (default) or binary (amber-cli e2e)\n"
              << "  --policy VALUE   policy FILE or named zoo member (hermetic)\n"
              << "  --policy-matrix  run every named policy-zoo member\n"
              << "  --trace FILE     replay recorded provider exchanges through the real client\n"
              << "  --trace-mode M   strict (default) or shape\n"
              << "  --trace-out FILE record a live run's exchanges (manual; needs --live and one\n"
              << "                   --scenario)\n"
              << "  --trace-source S note written into a recorded trace (where it came from)\n"
              << "  --trace-provider NAME  provider label for a recorded trace\n"
              << "  --trace-dialect D      openai (default) | anthropic | gemini\n"
              << "  --keep-failures   keep a failed binary journey's workspace + request log\n"
              << "  --temperature T  temperature override (live)\n"
              << "  --repeat N       run each scenario N times\n"
              << "  --repeat-gap-ms N  pause between repeats (live endpoints that throttle)\n"
              << "  --cat NAME       category: model | harness | both (default)\n"
              << "  --out FILE       write JSON report to FILE\n"
              << "  --format FMT     report output: text (default), markdown, json\n"
              << "  --older-than-days N  reap-state age floor (default 7, minimum 1)\n"
              << "  --apply          reap-state: actually remove (default: dry run)\n"
              << "  -h, --help       show this help\n";
}

void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog << " <command> [options]\n\n";
    print_command_help();
    print_option_help();
}

// Where the scenario corpus and the profiles live. An installed package puts
// them beside the data tree; a source checkout has ./bench. There is no
// environment override: this path reaches the compiler command the harness
// builds, and the install directory, the executable's own prefix and the
// checkout cover every case.
fs::path bench_root() {
    return bench::resolve_bench_root(
        agent::kBenchDataDir, agent::exe_path(), fs::current_path().string(),
        [](const std::string& path) { return fs::is_directory(path); });
}

std::vector<bench::Scenario> discover_scenarios(const std::string& suite, const std::string& name) {
    std::vector<bench::Scenario> out;
    const fs::path root = bench_root() / "scenarios";
    if (!fs::is_directory(root)) {
        std::cerr << "error: no scenarios directory at " << root.string()
                  << " (run from the checkout, or reinstall the bench package)\n";
        return out;
    }
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(root))
        if (e.is_regular_file() && e.path().extension() == ".json") {
            // Scenarios live at bench/scenarios/<suite>/<name>.json; template
            // metadata (checks.json) sits deeper and is not a scenario.
            const fs::path rel = fs::relative(e.path(), root);
            if (std::distance(rel.begin(), rel.end()) == 2)
                files.push_back(e.path());
        }
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        std::string err;
        auto s = bench::load_scenario(f.string(), err);
        if (!s) {
            std::cerr << "warning: " << f.string() << ": " << err << "\n";
            continue;
        }
        if (!suite.empty() && s->suite != suite)
            continue;
        if (!name.empty() && s->name != name)
            continue;
        out.push_back(std::move(*s));
    }
    return out;
}

// Optional typed reads from a JSON object: take the value only when the key is present
// and holds the expected type. These three spell one rule that every profile field and
// most settings fields repeat.
bool take_string(const agent::json& obj, const char* key, std::string& out) {
    if (!obj.contains(key) || !obj[key].is_string())
        return false;
    out = obj[key].get<std::string>();
    return true;
}

template <typename T> bool take_number(const agent::json& obj, const char* key, T& out) {
    if (!obj.contains(key) || !obj[key].is_number())
        return false;
    out = obj[key].get<T>();
    return true;
}

bool take_int(const agent::json& obj, const char* key, int& out) {
    if (!obj.contains(key) || !obj[key].is_number_integer())
        return false;
    out = obj[key].get<int>();
    return true;
}

void apply_profile(bench::RunOptions& opts, const std::string& profile) {
    if (profile.empty())
        return;
    const fs::path path = bench_root() / "profiles.json";
    std::ifstream f(path);
    if (!f) {
        std::cerr << "error: " << path.string() << " not found\n";
        return;
    }
    agent::json j;
    try {
        j = agent::json::parse(f);
    } catch (...) {
        std::cerr << "error: " << path.string() << " is not valid JSON\n";
        return;
    }
    if (!j.contains(profile) || !j[profile].is_object()) {
        std::cerr << "error: unknown profile \"" << profile << "\"\n";
        return;
    }
    const agent::json& p = j[profile];
    // Every field here is "take it if the profile has it and it is the right type". Spelt
    // out per field that is eight branches to say one thing, and the profile file is ours
    // to control, so a wrong-typed field is ignored rather than rejected.
    //
    // thinking_budget keeps its own is_number_integer() check on purpose: sharing a
    // general is_number() helper would start accepting 1.5 and truncating it.
    take_string(p, "model", opts.model);
    take_number(p, "temperature", opts.temperature);
    take_string(p, "thinking", opts.thinking);
    take_int(p, "thinking_budget", opts.thinking_budget);
}

std::string run_id() {
    std::string id = "run-";
    id += std::to_string(
        static_cast<long long>(std::chrono::system_clock::now().time_since_epoch().count()));
    return id;
}

// The whole command line: the options every subcommand reads, plus the trailing
// arguments none of them claimed.
struct CliOptions {
    bool live = false;
    std::string suite;
    std::string name;
    std::string profile;
    std::string model;
    std::string driver = "inproc";
    bool matrix = false;
    std::string variant;
    double temperature = -1;
    int repeat = 1;
    int repeat_gap_ms = 0;
    std::string out_file;
    std::string debug_dir;
    agent::json policy;
    std::string policy_name;
    bool policy_matrix = false;
    std::string trace;
    std::string trace_mode = "strict";
    std::string trace_out;
    std::string trace_source;
    std::string trace_provider;
    std::string trace_dialect;
    bool keep_failures = false;
    std::string category;
    std::string disable;
    std::string format = "text";
    int older_than_days = 7;
    std::size_t window = 262144;
    bool reap_apply = false;
    std::vector<std::string> rest;
};

using NextArg = std::function<std::string(const char*)>;

bool parse_positive_int(const std::string& text, int& out) {
    if (text.empty())
        return false;
    const char* first = text.data();
    const char* last = first + text.size();
    int value = 0;
    const auto [end, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || end != last || value < 1)
        return false;
    out = value;
    return true;
}

// Flags that consume the next argument.
// The flags that shape one live run: which scenarios, against which model, how
// many times, and how far apart.
bool apply_run_flag(const std::string& a, const NextArg& next, CliOptions& o) {
    if (a == "--suite")
        o.suite = next("");
    else if (a == "--scenario")
        o.name = next("");
    else if (a == "--profile")
        o.profile = next("");
    else if (a == "--model")
        o.model = next("");
    else if (a == "--driver")
        o.driver = next("");
    else if (a == "--matrix")
        o.matrix = true;
    else if (a == "--variant")
        o.variant = next("");
    else if (a == "--temperature")
        o.temperature = std::atof(next("0").c_str());
    else if (a == "--repeat")
        o.repeat = std::atoi(next("1").c_str());
    else if (a == "--repeat-gap-ms")
        o.repeat_gap_ms = std::atoi(next("0").c_str());
    else
        return false;
    return true;
}

// The flags that shape the report and the run's diagnostics.
bool apply_output_flag(const std::string& a, const NextArg& next, CliOptions& o) {
    if (a == "--debug")
        o.debug_dir = next("");
    else if (a == "--disable")
        o.disable = next("");
    else if (a == "--out")
        o.out_file = next("");
    else if (a == "--format")
        o.format = next("text");
    else if (a == "--cat" || a == "--category")
        o.category = next("both");
    else if (a == "--window")
        o.window = static_cast<std::size_t>(std::max(1, std::atoi(next("262144").c_str())));
    else
        return false;
    return true;
}

bool apply_value_flag(const std::string& a, const NextArg& next, CliOptions& o) {
    return apply_run_flag(a, next, o) || apply_output_flag(a, next, o);
}

bool apply_policy_file(const std::string& path, agent::json& policy) {
    std::ifstream in(path);
    if (path.empty() || !in) {
        std::cerr << "error: --policy needs a readable JSON file\n";
        return false;
    }
    policy = agent::json::parse(in, nullptr, false);
    std::string policy_err;
    if (policy.is_discarded() || !bench::validate_state_machine(policy, policy_err)) {
        std::cerr << "error: --policy " << path << ": "
                  << (policy_err.empty() ? "invalid JSON" : policy_err) << "\n";
        return false;
    }
    return true;
}

bool apply_policy_value(const std::string& value, CliOptions& o) {
    if (bench::is_policy_zoo_name(value)) {
        o.policy_name = value;
        o.policy = agent::json();
        return true;
    }
    return apply_policy_file(value, o.policy);
}

// 0 = not handled, 1 = handled, 2 = bad value.
// The trace flags are one family: replay selects an input, record selects an
// output, and the rest label the output. Keeping them together is also what
// keeps the generic flag parser under the size cap.
int parse_trace_flag(const std::string& a, const NextArg& next, CliOptions& o) {
    if (a == "--trace") {
        o.trace = next("");
        return 1;
    }
    if (a == "--trace-mode") {
        o.trace_mode = next("");
        return 1;
    }
    if (a == "--trace-out") {
        o.trace_out = next("");
        return 1;
    }
    if (a == "--trace-source") {
        o.trace_source = next("");
        return 1;
    }
    if (a == "--trace-provider") {
        o.trace_provider = next("");
        return 1;
    }
    if (a == "--trace-dialect") {
        o.trace_dialect = next("");
        return 1;
    }
    return 0;
}

int parse_simple_flag(const std::string& a, const NextArg& next, CliOptions& o) {
    if (const int handled = parse_trace_flag(a, next, o); handled != 0)
        return handled;
    if (a == "--live") {
        o.live = true;
        return 1;
    }
    if (a == "--policy")
        return apply_policy_value(next(""), o) ? 1 : 2;
    if (a == "--policy-matrix") {
        o.policy_matrix = true;
        return 1;
    }
    if (a == "--keep-failures") {
        o.keep_failures = true;
        return 1;
    }
    if (a == "--apply") {
        o.reap_apply = true;
        return 1;
    }
    if (a == "--older-than-days") {
        if (!parse_positive_int(next(""), o.older_than_days)) {
            std::cerr << "error: --older-than-days needs an integer >= 1\n";
            return 2;
        }
        return 1;
    }
    return 0;
}

// Parse the command line after the subcommand. Returns 0 when a flag asked to
// stop (-h/--help), otherwise nullopt.
std::optional<int> parse_cli(int argc, char** argv, CliOptions& o) {
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* def) -> std::string {
            if (i + 1 < argc)
                return argv[++i];
            return def;
        };
        if (a == "-h" || a == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        const int handled = parse_simple_flag(a, next, o);
        if (handled == 2)
            return 2;
        if (handled == 0 && !apply_value_flag(a, next, o))
            o.rest.push_back(a);
    }
    return std::nullopt;
}

// The plugins named by --disable, comma separated.
std::vector<std::string> parse_disable_list(const std::string& disable) {
    std::vector<std::string> out;
    std::stringstream ids(disable);
    std::string id;
    while (std::getline(ids, id, ','))
        if (!id.empty())
            out.push_back(id);
    return out;
}

bench::RunOptions build_run_options(const CliOptions& args) {
    bench::RunOptions opts;
    opts.disable_plugins = parse_disable_list(args.disable);
    opts.live = args.live;
    opts.repeat = args.repeat;
    opts.repeat_gap_ms = args.repeat_gap_ms;
    opts.model = args.model;
    opts.matrix = args.matrix;
    opts.variant = args.variant;
    opts.temperature = args.temperature;
    opts.debug_dir = args.debug_dir;
    opts.policy_override = args.policy;
    opts.policy_name = args.policy_name;
    opts.policy_matrix = args.policy_matrix;
    opts.trace_path = args.trace;
    opts.trace_mode = args.trace_mode;
    opts.trace_out = args.trace_out;
    opts.trace_source = args.trace_source;
    opts.trace_provider = args.trace_provider;
    opts.trace_dialect = args.trace_dialect;
    if (const char* join = std::getenv("AMBER_BENCH_JOIN_MS")) {
        const int ms = std::atoi(join);
        if (ms >= 0)
            opts.task_join_ms = ms;
    }
    apply_profile(opts, args.profile);
    return opts;
}

// Expand every discovered scenario into its selected cells. An empty matrix
// and no --variant keeps the base scenarios, so a plain run is unchanged.
std::vector<bench::Scenario> discover_expanded(const CliOptions& args,
                                               const bench::RunOptions& opts, std::string& err) {
    std::vector<bench::Scenario> out;
    for (const auto& s : discover_scenarios(args.suite, args.name)) {
        std::string e;
        std::vector<bench::Scenario> cells =
            bench::expand_variants(s, opts.matrix, opts.variant, e);
        if (!e.empty()) {
            err = s.name + ": " + e;
            return {};
        }
        for (auto& cell : cells)
            out.push_back(std::move(cell));
    }
    return out;
}

bench::CorpusOptions corpus_options(const CliOptions& args, const bench::RunOptions& opts,
                                    bool model_axis) {
    bench::CorpusOptions co;
    co.suite = args.suite;
    co.name = args.name;
    co.matrix = opts.matrix;
    co.variant = opts.variant;
    co.live = opts.live;
    co.profile = args.profile;
    co.model_axis = model_axis;
    co.policy_override = opts.policy_override;
    co.policy_name = opts.policy_name;
    co.policy_matrix = opts.policy_matrix;
    return co;
}

std::optional<bench::CorpusSelection>
select_release_corpus(const CliOptions& args, const bench::RunOptions& opts, bool model_axis) {
    auto selection = bench::select_corpus((bench_root() / "scenarios").string(),
                                          corpus_options(args, opts, model_axis));
    if (!selection.ok()) {
        for (const auto& error : selection.errors)
            std::cerr << "error: " << error << "\n";
        return std::nullopt;
    }
    return selection;
}

std::vector<bench::Scenario> scenarios_of(const bench::CorpusSelection& selection) {
    std::vector<bench::Scenario> out;
    out.reserve(selection.entries.size());
    for (const auto& entry : selection.entries)
        out.push_back(entry.scenario);
    return out;
}

bench::RunMeta build_run_meta(const CliOptions& args, const bench::RunOptions& opts) {
    bench::RunMeta meta;
    meta.build = bench::observe_build(bench_root().parent_path().string());
    meta.run_id = run_id();
    meta.mode = args.live ? "live" : "hermetic";
    meta.profile = args.profile;
    meta.model = opts.model;
    if (meta.model.empty())
        meta.model = args.live ? "config" : "fake";
    meta.engine_version = agent::kVersion;
    meta.timestamp = std::to_string(
        static_cast<long long>(std::chrono::system_clock::now().time_since_epoch().count()));
    meta.reasoning = opts.thinking.empty() ? "auto" : opts.thinking;
    meta.task_policy = "join " + std::to_string(opts.task_join_ms) + "ms";
    return meta;
}

// The probe scorecard. `leading_blank` separates it from a model axis printed
// before it.
void print_harness_scorecard(const std::vector<bench::ProbeResult>& probes,
                             const bench::HarnessScorecard& sc, bool leading_blank) {
    if (leading_blank)
        std::cout << "\n";
    std::cout << "## Harness scorecard\n\n";
    for (const auto& fam : bench::required_probe_families()) {
        std::cout << "  " << fam << " " << sc.families.at(fam).first << "/"
                  << sc.families.at(fam).second << "\n";
    }
    std::cout << "\n  integrity " << sc.integrity << " (" << sc.passed << "/" << sc.total
              << ")\n\n";
    for (const auto& p : probes) {
        std::cout << (p.passed ? "[ PASS ] " : "[ FAIL ] ") << p.family << "/" << p.name << "\n";
        if (!p.passed)
            std::cout << "          expected=" << p.expected << " detail=" << p.detail << "\n";
    }
}

// The harness JSON sidecar. `with_probes` is true on the harness-only path,
// where the per-probe detail is the only output and the file is newline
// terminated; the combined run writes the model axis separately.
void write_harness_json(const std::string& out_file, const std::vector<bench::ProbeResult>& probes,
                        const bench::HarnessScorecard& sc, bool with_probes) {
    if (out_file.empty())
        return;
    const agent::json out = bench::harness_json(sc, probes, with_probes);
    std::ofstream fout(out_file);
    fout << out.dump(2);
    if (with_probes)
        fout << "\n";
}

// Harness-only: the deterministic engine-health scorecard.
int run_harness_axis(const std::string& out_file) {
    const auto probes = bench::run_all_probes();
    const bench::HarnessScorecard sc = bench::aggregate_probes(probes);
    print_harness_scorecard(probes, sc, /*leading_blank=*/false);
    write_harness_json(out_file, probes, sc, /*with_probes=*/true);
    return sc.passed == sc.total ? 0 : 1;
}

// The model axis: run the selected scenarios and print the text report, with
// the JSON sidecar when asked for. Selection is the shared corpus path, so the
// report names exactly the manifest's entries.
int run_model_axis(const CliOptions& args) {
    const bench::RunOptions opts = build_run_options(args);
    auto selection = select_release_corpus(args, opts, true);
    if (!selection)
        return 1;
    auto scenarios = scenarios_of(*selection);
    if (scenarios.empty()) {
        std::cerr << "error: no scenarios match\n";
        return 1;
    }
    if (!opts.trace_out.empty() && scenarios.size() != 1) {
        std::cerr << "error: --trace-out writes one scenario's exchanges; select exactly one "
                     "with --scenario\n";
        return 1;
    }
    bench::RunMeta meta = build_run_meta(args, opts);
    meta.corpus = bench::corpus_manifest(*selection, agent::kVersion, meta.build.binary_sha256);
    const std::vector<bench::ScenarioReport> reports = bench::run_scenarios(scenarios, opts, meta);
    std::cout << bench::render_text(reports, meta);
    if (!args.out_file.empty()) {
        std::ofstream out(args.out_file);
        out << bench::render_json(reports, meta);
    }
    return 0;
}

// Both: the model axis first, then the harness axis. A run with no matching
// scenarios still reports the harness rather than failing.
int run_both_axes(const CliOptions& args) {
    const bench::RunOptions opts = build_run_options(args);
    auto selection = select_release_corpus(args, opts, true);
    if (!selection)
        return 1;
    auto scenarios = scenarios_of(*selection);
    bench::RunMeta meta = build_run_meta(args, opts);
    meta.corpus = bench::corpus_manifest(*selection, agent::kVersion, meta.build.binary_sha256);
    std::vector<bench::ScenarioReport> reports;
    if (scenarios.empty()) {
        std::cerr << "warning: no scenarios match; harness axis only\n";
    } else {
        reports = bench::run_scenarios(scenarios, opts, meta);
        std::cout << bench::render_text(reports, meta);
    }

    const auto probes = bench::run_all_probes();
    const bench::HarnessScorecard sc = bench::aggregate_probes(probes);
    print_harness_scorecard(probes, sc, /*leading_blank=*/true);
    if (!args.out_file.empty()) {
        agent::json out = agent::json::parse(bench::render_json(reports, meta));
        out["corpus"] = {{"scenarios", reports.size()}, {"suites", out["suite_summary"].size()}};
        agent::json h = bench::harness_json(sc, probes, /*with_probes=*/false);
        for (auto it = h.begin(); it != h.end(); ++it)
            out[it.key()] = it.value();
        std::ofstream fout(args.out_file);
        fout << out.dump(2) << "\n";
    }
    return sc.passed == sc.total ? 0 : 1;
}

bench::PolicyMatrixRow matrix_row(const std::string& policy, const bench::ScenarioReport& report) {
    bench::PolicyMatrixRow row;
    row.scenario = report.name;
    row.policy = policy;
    row.success = report.kpi.success;
    row.score = report.score.total;
    row.recoveries = report.kpi.recoveries;
    row.tool_failures = report.kpi.tool_failures;
    row.failures = report.failures;
    return row;
}

void print_matrix_row(const bench::PolicyMatrixRow& row) {
    std::cout << "policy=" << row.policy << " scenario=" << row.scenario
              << " success=" << (row.success ? 1 : 0) << " score=" << row.score;
    if (!row.failures.empty())
        std::cout << " failures=" << row.failures.front();
    std::cout << "\n";
}

std::vector<bench::PolicyMatrixRow> run_policy_matrix(const std::vector<bench::Scenario>& scenarios,
                                                      const bench::RunOptions& base,
                                                      bench::RunMeta& meta) {
    std::vector<bench::PolicyMatrixRow> matrix;
    for (const std::string& name : bench::policy_zoo_names()) {
        bench::RunOptions opts = base;
        opts.policy_name = name;
        opts.policy_matrix = false;
        for (const bench::ScenarioReport& report : bench::run_scenarios(scenarios, opts, meta)) {
            bench::PolicyMatrixRow row = matrix_row(name, report);
            print_matrix_row(row);
            matrix.push_back(std::move(row));
        }
    }
    return matrix;
}

void write_policy_matrix(const std::string& path,
                         const std::vector<bench::PolicyMatrixRow>& matrix) {
    if (path.empty())
        return;
    agent::json rows = agent::json::array();
    for (const bench::PolicyMatrixRow& row : matrix) {
        rows.push_back({{"scenario", row.scenario},
                        {"policy", row.policy},
                        {"success", row.success},
                        {"score", row.score},
                        {"recoveries", row.recoveries},
                        {"tool_failures", row.tool_failures},
                        {"failures", row.failures}});
    }
    std::ofstream out(path);
    out << agent::json{{"mode", "policy-matrix"}, {"rows", std::move(rows)}}.dump(2) << "\n";
}

bool check_policy_matrix(const std::vector<bench::PolicyMatrixRow>& matrix) {
    const std::string expectations = (bench_root() / "policies" / "expectations.json").string();
    if (!fs::exists(expectations))
        return true;
    std::string err;
    if (bench::check_policy_expectations(expectations, matrix, err))
        return true;
    std::cerr << "policy matrix: " << err << "\n";
    return false;
}

int run_policy_matrix_axis(const CliOptions& args) {
    const bench::RunOptions base = build_run_options(args);
    std::string err;
    auto scenarios = discover_expanded(args, base, err);
    if (!err.empty()) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    if (scenarios.empty()) {
        std::cerr << "error: no scenarios match\n";
        return 1;
    }
    bench::RunMeta meta = build_run_meta(args, base);
    const std::vector<bench::PolicyMatrixRow> matrix = run_policy_matrix(scenarios, base, meta);
    write_policy_matrix(args.out_file, matrix);
    return check_policy_matrix(matrix) ? 0 : 1;
}

// The CLI is the sibling the build produced, never a path from the
// environment (see resolve_cli_path).
bool find_cli(std::string& cli) {
    cli = bench::resolve_cli_path(agent::exe_path(), std::filesystem::current_path().string());
    if (!cli.empty())
        return true;
    std::cerr << "error: amber-cli not found beside " << agent::exe_path()
              << " or in the working directory\n";
    return false;
}

// The installed-tree tier: run each scenario through amber-cli against a
// scripted endpoint and compare the tool sequence with the in-process run.
bool print_binary_results(const std::vector<bench::BinaryE2eResult>& results) {
    bool ok = true;
    for (const auto& result : results) {
        std::cout << (result.ok ? "PASS " : "FAIL ") << result.name;
        if (!result.error.empty())
            std::cout << "  (" << result.error << ")";
        if (!result.ok) {
            std::cout << "  expected=";
            for (const auto& tool : result.expected_tools)
                std::cout << tool << ",";
            std::cout << " actual=";
            for (const auto& tool : result.actual_tools)
                std::cout << tool << ",";
            if (!result.workspace.empty())
                std::cout << "  artifacts=" << result.workspace;
        }
        std::cout << "\n";
        ok = ok && result.ok;
    }
    return ok;
}

void write_binary_report(const std::string& path,
                         const std::vector<bench::BinaryE2eResult>& results) {
    if (path.empty())
        return;
    agent::json rows = agent::json::array();
    for (const bench::BinaryE2eResult& result : results) {
        rows.push_back({{"name", result.name},
                        {"ok", result.ok},
                        {"exit_code", result.exit_code},
                        {"final_text", result.final_text},
                        {"prompt_tokens", result.prompt_tokens},
                        {"completion_tokens", result.completion_tokens},
                        {"wall_ms", result.wall_ms},
                        {"tool_calls", result.actual_tools},
                        {"failures", result.failures}});
    }
    std::ofstream out(path);
    out << agent::json{{"mode", "agent-e2e"}, {"rows", std::move(rows)}}.dump(2) << "\n";
}

int run_binary_axis(const CliOptions& args) {
    const bench::RunOptions opts = build_run_options(args);
    std::string err;
    auto scenarios = discover_expanded(args, opts, err);
    if (!err.empty()) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    if (scenarios.empty()) {
        std::cerr << "error: no scenarios match\n";
        return 1;
    }
    std::string cli;
    if (!find_cli(cli))
        return 2;
    bench::BinaryE2eOptions binary_options;
    binary_options.trace_path = args.trace;
    binary_options.trace_mode = args.trace_mode;
    binary_options.keep_failures = args.keep_failures;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios(scenarios, cli, binary_options, err);
    if (!err.empty()) {
        std::cerr << "error: " << err << "\n";
        return 2;
    }
    write_binary_report(args.out_file, results);
    return print_binary_results(results) ? 0 : 1;
}

bool valid_category(const std::string& category) {
    return category.empty() || category == "model" || category == "harness" || category == "both";
}

bool validate_trace_replay_options(const CliOptions& args) {
    if (args.trace.empty())
        return true;
    bench::TraceMode trace_mode = bench::TraceMode::Strict;
    if (!bench::parse_trace_mode(args.trace_mode, trace_mode)) {
        std::cerr << "error: unknown trace mode \"" << args.trace_mode
                  << "\" (expected strict | shape)\n";
        return false;
    }
    if (args.live) {
        std::cerr << "error: --trace replays a recording and cannot run live\n";
        return false;
    }
    if (args.policy_matrix) {
        std::cerr << "error: --trace and --policy-matrix are separate axes\n";
        return false;
    }
    return true;
}

bool validate_recording_options(const CliOptions& args) {
    if (args.trace_out.empty())
        return true;
    const bool known_dialect = args.trace_dialect.empty() || args.trace_dialect == "openai" ||
                               args.trace_dialect == "anthropic" || args.trace_dialect == "gemini";
    if (!args.live) {
        std::cerr << "error: --trace-out records a live run; add --live\n";
        return false;
    }
    if (!args.trace.empty()) {
        std::cerr << "error: --trace-out records, --trace replays; pick one\n";
        return false;
    }
    if (args.driver != "inproc") {
        std::cerr << "error: the recorder runs in-process; --driver binary cannot record\n";
        return false;
    }
    if (!known_dialect) {
        std::cerr << "error: unknown --trace-dialect \"" << args.trace_dialect
                  << "\" (expected openai | anthropic | gemini)\n";
        return false;
    }
    return true;
}

bool validate_run_options(const CliOptions& args) {
    if (args.driver != "inproc" && args.driver != "binary") {
        std::cerr << "error: unknown driver \"" << args.driver << "\" (expected inproc | binary)\n";
        return false;
    }
    if (!validate_trace_replay_options(args) || !validate_recording_options(args))
        return false;
    if (!valid_category(args.category)) {
        std::cerr << "error: unknown category \"" << args.category
                  << "\" (expected model | harness | both)\n";
        return false;
    }
    if (args.driver == "binary" && args.category == "harness") {
        std::cerr << "error: --driver binary does not run the harness axis\n";
        return false;
    }
    if (args.driver == "binary" && args.policy_matrix) {
        std::cerr << "error: --policy-matrix is in-process only\n";
        return false;
    }
    return true;
}

int dispatch_run_axis(const CliOptions& args) {
    if (args.policy_matrix)
        return run_policy_matrix_axis(args);
    if (args.driver == "binary")
        return run_binary_axis(args);
    if (args.category == "harness")
        return run_harness_axis(args.out_file);
    if (args.category == "both")
        return run_both_axes(args);
    return run_model_axis(args); // "" or "model"
}

int cmd_run(const CliOptions& args) {
    if (!validate_run_options(args))
        return 1;
    return dispatch_run_axis(args);
}

int cmd_record(const CliOptions& args) {
    if (!args.live) {
        std::cerr << "error: record is a live action; add --live\n";
        return 1;
    }
    if (args.trace_out.empty()) {
        std::cerr << "error: record needs --trace-out FILE\n";
        return 1;
    }
    return cmd_run(args);
}

// No-inference selection manifest: exactly what the model axis would run,
// with per-scenario identity and input digests. A release gate compares the
// candidate artifact against this independently generated file.
int cmd_manifest(const CliOptions& args) {
    if (!validate_run_options(args))
        return 1;
    const bench::RunOptions opts = build_run_options(args);
    auto selection = select_release_corpus(args, opts, args.category != "harness");
    if (!selection)
        return 1;
    if (selection->entries.empty()) {
        std::cerr << "error: no scenarios match\n";
        return 1;
    }
    bench::RunMeta meta = build_run_meta(args, opts);
    agent::Config cfg;
    if (opts.live) {
        cfg = bench::resolve_live_config(opts);
    } else {
        cfg.model = opts.model.empty() ? "fake" : opts.model;
        if (opts.temperature >= 0)
            cfg.temperature = opts.temperature;
        if (!opts.thinking.empty())
            cfg.thinking = opts.thinking;
        if (opts.thinking_budget >= 0)
            cfg.thinking_budget = opts.thinking_budget;
    }
    bench::record_effective_config(meta, cfg);
    agent::json manifest =
        bench::corpus_manifest(*selection, agent::kVersion, meta.build.binary_sha256);
    manifest["build"] = bench::build_provenance_json(meta.build);
    manifest["effective_config"] = bench::effective_config_json(meta);
    if (!args.out_file.empty()) {
        std::ofstream out(args.out_file);
        out << manifest.dump(2) << "\n";
        std::cout << "manifest: " << selection->entries.size() << " scenario(s) -> "
                  << args.out_file << "\n";
    } else {
        std::cout << manifest.dump(2) << "\n";
    }
    return 0;
}

int cmd_list(const std::string& suite) {
    auto scenarios = discover_scenarios(suite, "");
    for (const auto& s : scenarios) {
        std::cout << s.suite << "/" << s.name << (s.hermetic_only ? " [hermetic]" : "")
                  << (s.template_dir.empty() ? "" : " [template]") << "\n";
        if (!s.description.empty())
            std::cout << "    " << s.description << "\n";
    }
    return 0;
}

int cmd_validate(const std::string& name) {
    auto scenarios = discover_scenarios("", name);
    if (scenarios.size() != 1) {
        std::cerr << "error: scenario not found (or ambiguous): " << name << "\n";
        return 1;
    }
    const bench::Scenario& s = scenarios[0];
    if (s.template_dir.empty()) {
        std::cerr << "error: scenario has no template: " << name << "\n";
        return 1;
    }
    const fs::path tpl = bench_root() / "scenarios" / s.template_dir;
    std::string err;
    bench::TemplateResult r =
        bench::run_template(tpl.string(), (tpl / "reference").string(), "g++", err);
    std::cout << "template " << s.name << ": " << r.tests_passed << "/" << r.tests_total
              << " hidden tests pass" << (r.compile_ok ? "" : " (compile failed)") << "\n";
    if (!err.empty())
        std::cerr << "error: " << err << "\n";
    return (r.compile_ok && r.tests_passed == r.tests_total) ? 0 : 1;
}

namespace {
// Load and decode one stored report file; nullopt with a message on failure.
std::optional<agent::json> load_report_json(const std::string& file, std::string& err) {
    std::ifstream f(file);
    if (!f) {
        err = "cannot open " + file;
        return std::nullopt;
    }
    try {
        return agent::json::parse(f);
    } catch (const std::exception& e) {
        err = file + ": " + e.what();
        return std::nullopt;
    }
}
} // namespace

bool parse_report_file(const std::string& file, bench::RunMeta& meta,
                       std::vector<bench::ScenarioReport>& reports) {
    std::string err;
    auto j = load_report_json(file, err);
    if (!j) {
        std::cerr << "error: " << err << "\n";
        return false;
    }
    try {
        if (!bench::parse_report_json(*j, meta, reports)) {
            std::cerr << "error: " << file << " is not an amber-bench report\n";
            return false;
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << file << ": " << e.what() << "\n";
        return false;
    }
    return true;
}

int cmd_report(const std::vector<std::string>& files, const std::string& format) {
    if (files.empty()) {
        std::cerr << "error: report needs at least one results file\n";
        return 1;
    }
    std::vector<std::pair<bench::RunMeta, std::vector<bench::ScenarioReport>>> runs;
    for (const auto& f : files) {
        bench::RunMeta meta;
        std::vector<bench::ScenarioReport> reports;
        if (!parse_report_file(f, meta, reports))
            return 1;
        runs.emplace_back(std::move(meta), std::move(reports));
    }
    if (format == "markdown") {
        if (runs.size() == 1)
            std::cout << bench::render_markdown(runs[0].second, runs[0].first);
        else
            std::cout << bench::render_markdown_comparison(runs);
    } else if (format == "json") {
        std::cout << bench::render_json(runs[0].second, runs[0].first);
    } else {
        for (const auto& run : runs)
            std::cout << bench::render_text(run.second, run.first) << "\n";
    }
    return 0;
}

enum class DeltaVerdict { Win, Lose, Same };

DeltaVerdict delta_verdict(double dscore) {
    if (dscore > 1.0)
        return DeltaVerdict::Win;
    if (dscore < -1.0)
        return DeltaVerdict::Lose;
    return DeltaVerdict::Same;
}

const char* delta_verdict_name(DeltaVerdict v) {
    switch (v) {
    case DeltaVerdict::Win:
        return "WIN";
    case DeltaVerdict::Lose:
        return "LOSE";
    case DeltaVerdict::Same:
        break;
    }
    return "same";
}

// Running totals for the delta footer.
struct DeltaTotals {
    double a = 0.0;
    double b = 0.0;
    int win = 0;
    int lose = 0;
    int same = 0;
};

void print_delta_header() {
    std::cout << std::string(78, '-') << "\n";
    std::cout << "scenario                      old     new   dScore "
                 "dWasted dRedund dFail  dSteps  verdict\n";
    std::cout << std::string(78, '-') << "\n";
}

// Index the reports by scenario name so two runs can be paired.
std::map<std::string, const bench::ScenarioReport*>
index_by_name(const std::vector<bench::ScenarioReport>& reports) {
    std::map<std::string, const bench::ScenarioReport*> out;
    for (const auto& r : reports)
        out[r.name] = &r;
    return out;
}

// One scenario's delta row, folding its verdict into the running totals.
void print_delta_row(const std::string& name, const bench::ScenarioReport& ra,
                     const bench::ScenarioReport& rb, DeltaTotals& t) {
    const double da = ra.score.total;
    const double db = rb.score.total;
    t.a += da;
    t.b += db;
    const double dscore = db - da;
    const DeltaVerdict verdict = delta_verdict(dscore);
    if (verdict == DeltaVerdict::Win)
        ++t.win;
    else if (verdict == DeltaVerdict::Lose)
        ++t.lose;
    else
        ++t.same;
    printf("%-30s %6.1f %6.1f %+6.1f %+7d %+7d %+5d %+7d  %s\n", name.c_str(), da, db, dscore,
           rb.kpi.wasted - ra.kpi.wasted, rb.kpi.redundant - ra.kpi.redundant,
           rb.kpi.tool_failures - ra.kpi.tool_failures, rb.kpi.steps - ra.kpi.steps,
           delta_verdict_name(verdict));
}

int cmd_delta(const std::vector<std::string>& files) {
    // win/lose/stagnate between two stored runs, per scenario.
    if (files.size() < 2) {
        std::cerr << "error: delta needs two results files\n";
        return 1;
    }
    bench::RunMeta m1, m2;
    std::vector<bench::ScenarioReport> r1, r2;
    if (!parse_report_file(files[0], m1, r1))
        return 1;
    if (!parse_report_file(files[1], m2, r2))
        return 1;

    const auto a = index_by_name(r1);
    const auto b = index_by_name(r2);
    std::cout << "# Delta: " << files[0] << " -> " << files[1] << "\n\n";
    DeltaTotals t;
    print_delta_header();
    for (const auto& [name, ra] : a) {
        const auto it = b.find(name);
        if (it == b.end())
            continue;
        print_delta_row(name, *ra, *it->second, t);
    }
    std::cout << std::string(78, '-') << "\n";
    printf("%-30s %6.1f %6.1f %+6.1f\n", "TOTAL", t.a, t.b, t.b - t.a);
    std::cout << "\nwin " << t.win << " | lose " << t.lose << " | same " << t.same << "\n";
    return 0;
}

} // namespace

namespace {
// Reference-anchored calibration table (BENCH-03): per-model scores, the
// anchor deviation, the headroom, and per-scenario difficulty suggestions.
// The reference defaults to the best model in the population.
int cmd_calibrate(const std::vector<std::string>& files) {
    std::vector<std::pair<bench::RunMeta, std::vector<bench::ScenarioReport>>> runs;
    for (const auto& f : files) {
        bench::RunMeta meta;
        std::vector<bench::ScenarioReport> reports;
        if (!parse_report_file(f, meta, reports))
            return 1;
        runs.emplace_back(std::move(meta), std::move(reports));
    }
    if (runs.empty()) {
        std::cerr << "error: calibrate needs at least one results file\n";
        return 1;
    }
    std::vector<std::vector<bench::ScenarioReport>> population;
    population.reserve(runs.size());
    for (const auto& run : runs)
        population.push_back(run.second);

    size_t reference = 0;
    for (size_t i = 1; i < runs.size(); ++i)
        if (bench::run_score(runs[i].second) > bench::run_score(runs[reference].second))
            reference = i;

    std::cout << "# Calibration (reference: " << runs[reference].first.model << ")\n\n";
    for (const auto& run : runs)
        std::cout << "- " << run.first.model << ": "
                  << static_cast<int>(bench::run_score(run.second) * 10.0) << "/1000\n";
    std::cout << "\nanchor deviation: "
              << static_cast<int>(bench::reference_anchor_deviation(population, reference) * 10.0)
              << " pts from 500\n";
    std::cout << "headroom: " << static_cast<int>(bench::headroom(population) * 10.0)
              << " pts above the best model\n";
    std::cout << "\nsuggested difficulties (per scenario, by name):\n";
    const std::vector<int> d = bench::suggest_difficulties(population, reference);
    const auto& ref_reports = runs[reference].second;
    for (size_t i = 0; i < d.size() && i < ref_reports.size(); ++i)
        std::cout << "- " << ref_reports[i].name << ": " << d[i] << "\n";
    return 0;
}
// The one maintenance command: select direct children of the projects root
// that carry the scenario-state prefix, are directories (never symlinks), and
// are older than the age floor. Dry run unless --apply was passed.
int cmd_reap_state(const CliOptions& args) {
    const fs::path root = fs::path(agent::Workspace::state_dir()).parent_path();
    bench::ReapOptions opts;
    opts.older_than_days = args.older_than_days;
    opts.apply = args.reap_apply;
    const bench::ReapReport report = bench::reap_scenario_state(root, opts);
    const char* verb = opts.apply ? "removed" : "would remove";
    for (const auto& entry : report.entries)
        std::cout << verb << " " << entry.path.string() << " (" << entry.bytes << " bytes)\n";
    std::cout << report.entries.size() << " director" << (report.entries.size() == 1 ? "y" : "ies")
              << ", " << report.bytes / (1024ULL * 1024ULL) << " MiB older than "
              << opts.older_than_days << " days";
    if (!opts.apply && !report.entries.empty())
        std::cout << "; dry run, pass --apply to remove";
    std::cout << "\n";
    if (report.skipped_young > 0)
        std::cout << report.skipped_young << " younger kept\n";
    for (const auto& error : report.errors)
        std::cerr << "error: " << error << "\n";
    return report.errors.empty() ? 0 : 2;
}

namespace {

const char* const kShapeRules[] = {"in-turn", "bash", "supersede", "drop-all"};

// Replay each recorded session through every rule and print what each costs and
// what it loses. Read-only: it parses logs and measures, it never runs tools or
// calls a model.
int cmd_shape_replay(const CliOptions& o) {
    if (o.rest.empty()) {
        std::cerr << "shape-replay: give at least one session log\n";
        return 2;
    }
    for (const std::string& path : o.rest) {
        const bench::ReplayLog log = bench::parse_session_log(path);
        if (log.messages.empty()) {
            std::cerr << path << ": no replayable messages\n";
            continue;
        }
        std::vector<bench::ShapeStats> stats;
        for (const char* rule : kShapeRules)
            stats.push_back(bench::replay_rule(log, rule, o.window));
        std::cout << bench::format_replay_report(path, stats) << "\n";
    }
    return 0;
}

} // namespace

// Commands that read a stored artefact rather than run a scenario.
std::optional<int> dispatch_report_cmd(const std::string& cmd, CliOptions& o) {
    if (cmd == "report")
        return cmd_report(o.rest, o.format);
    if (cmd == "delta")
        return cmd_delta(o.rest);
    if (cmd == "scorecard" && !o.rest.empty()) {
        bench::RunMeta meta;
        std::vector<bench::ScenarioReport> reports;
        if (!parse_report_file(o.rest[0], meta, reports))
            return 1;
        std::cout << bench::render_scorecard(reports, meta);
        return 0;
    }
    if (cmd == "calibrate" && !o.rest.empty())
        return cmd_calibrate(o.rest);
    if (cmd == "shape-replay")
        return cmd_shape_replay(o);
    return std::nullopt;
}

// Dispatch the subcommand. Returns its exit code.
int dispatch_command(const std::string& cmd, const char* argv0, CliOptions& o) {
    if (cmd == "reap-state")
        return cmd_reap_state(o);
    if (cmd == "list")
        return cmd_list(o.suite);
    if (cmd == "manifest")
        return cmd_manifest(o);
    if (cmd == "run") {
        if (!o.rest.empty())
            o.name = o.rest[0];
        return cmd_run(o);
    }
    if (cmd == "record") {
        if (!o.rest.empty())
            o.name = o.rest[0];
        return cmd_record(o);
    }
    if (cmd == "validate-template" && !o.rest.empty())
        return cmd_validate(o.rest[0]);
    if (const std::optional<int> rc = dispatch_report_cmd(cmd, o))
        return *rc;
    print_usage(argv0);
    return 1;
}

} // namespace

int main(int argc, char** argv) try {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }
    const std::string cmd = argv[1];
    CliOptions o;
    if (std::optional<int> rc = parse_cli(argc, argv, o))
        return *rc;
    try {
        return dispatch_command(cmd, argv[0], o);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
} catch (const std::exception& e) {
    std::cerr << "fatal: " << e.what() << "\n";
    return 1;
}
