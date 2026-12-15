
#include "agent.h"
#include "agent/data_path.h"
#include "agent/dialect_anthropic.h"
#include "agent/dialect_openai.h"
#include "agent/llm.h"
#include "agent/todo.h"
#include "agent/tools.h"
#include "bench/binary_driver.h"
#include "bench/client_filters.h"
#include "bench/fake.h"
#include "bench/mock_server.h"
#include "bench/scripted_endpoint.h"
#include "bench/data_root.h"
#include "bench/kpi.h"
#include "bench/oracle.h"
#include "bench/policy.h"
#include "bench/policy_client.h"
#include "bench/policy_zoo.h"
#include "bench/probe.h"
#include "bench/recorder.h"
#include "bench/report.h"
#include "bench/resources.h"
#include "bench/runner.h"
#include "bench/scenario.h"
#include "bench/shape_replay.h"
#include "bench/trace_store.h"
#include "bench/trace_capture.h"
#include "bench/workspace_check.h"
#include "bench/state_reaper.h"
#include "bench/template.h"

#include "tests/test_util.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <netinet/in.h>
#include <optional>
#include <sstream>
#include <sys/socket.h>
#include <system_error>
#ifdef __APPLE__
#include <cerrno>
#include <sys/stat.h>
#endif
#include <unistd.h>

namespace fs = std::filesystem;

using bench::Checks;
using bench::Kpi;
using bench::OracleResult;
using bench::Recorder;
using bench::ResourceMeter;
using bench::Scenario;
using bench::ScenarioStep;
using bench::TemplateResult;
using bench::ToolCallEvent;

static void clear_immutable_flags(const fs::path& root, std::error_code& ec) {
    ec.clear();
#ifdef __APPLE__
    if (!fs::exists(root, ec) || ec)
        return;
    std::error_code walk_ec;
    for (fs::recursive_directory_iterator it(root, walk_ec), end; !walk_ec && it != end;
         it.increment(walk_ec)) {
        chflags(it->path().c_str(), 0);
    }
    chflags(root.c_str(), 0);
#else
    (void)root;
#endif
}

static void remove_tmp_tree(const fs::path& d) {
    std::error_code ec;
    if (fs::exists(d, ec)) {
        clear_immutable_flags(d, ec);
        fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec);
        for (fs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::replace, ec);
        }
        ec.clear();
        fs::remove_all(d, ec);
    }
    fs::create_directories(d);
}

static std::string tmp_dir(const std::string& tag) {
    static int n = 0;
    std::string d = "/tmp/bench_" + tag + "_" + std::to_string(++n);
    remove_tmp_tree(d);
    return d;
}

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path);
    f << content;
}

// ---------------------------------------------------------------------------
// Oracle
// ---------------------------------------------------------------------------

TEST(oracle_exact_ordered_match) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}}},
        {"write", {{"path", "b.txt"}}},
    };
    std::vector<ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"write", {{"path", "b.txt"}}, 0, "ok"},
    };
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.matched_steps, 2);
    ASSERT_EQ(r.on_oracle_calls, 2);
    ASSERT_EQ(r.total_calls, 2);
    ASSERT_EQ(r.wasted, 0);
    ASSERT_EQ(r.redundant, 0);
}

TEST(oracle_wildcard_args) {
    std::vector<ScenarioStep> steps = {{"read", {{"path", "*/a.txt"}}}};
    std::vector<ToolCallEvent> calls = {{"read", {{"path", "src/a.txt"}}, 0, "ok"}};
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.bullseye, 1.0);
}

TEST(oracle_args_subset_relaxes) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}}, true},
    };
    std::vector<ToolCallEvent> calls = {{"read", {{"path", "a.txt"}, {"lines", 40}}, 0, "ok"}};
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.arg_precision, 1.0);
}

TEST(oracle_missing_expected_key_fails) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}, {"lines", 40}}, false},
    };
    std::vector<ToolCallEvent> calls = {{"read", {{"path", "a.txt"}}, 0, "ok"}};
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT_FALSE(r.success);
    ASSERT_EQ(r.matched_steps, 0);
}

TEST(oracle_unordered_steps_any_order) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}}, false, true},
        {"search", {{"query", "*"}}, false, true},
    };
    std::vector<ToolCallEvent> calls = {
        {"search", {{"query", "x"}}, 0, "ok"},
        {"read", {{"path", "a.txt"}}, 0, "ok"},
    };
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.matched_steps, 2);
    ASSERT_EQ(r.bullseye, 1.0);
}

TEST(oracle_partial_match_bullseye) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}}},
        {"write", {{"path", "b.txt"}}},
        {"bash", {{"command", "*diff*"}}},
    };
    std::vector<ToolCallEvent> calls = {{"read", {{"path", "a.txt"}}, 0, "ok"}};
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT_FALSE(r.success);
    ASSERT_EQ(r.matched_steps, 1);
    ASSERT_EQ(r.total_steps, 3);
    ASSERT(r.bullseye > 0.32);
    ASSERT(r.bullseye < 0.34);
}

TEST(oracle_off_oracle_wasted) {
    std::vector<ScenarioStep> steps = {{"read", {{"path", "a.txt"}}}};
    std::vector<ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"bash", {{"command", "ls"}}, 0, "ok"},
    };
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.wasted, 1);
    ASSERT_EQ(r.total_calls, 2);
    ASSERT_EQ(r.on_oracle_calls, 1);
}

TEST(oracle_redundant_identical_calls) {
    std::vector<ScenarioStep> steps = {
        {"read", {{"path", "a.txt"}}},
        {"read", {{"path", "b.txt"}}},
    };
    std::vector<ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"read", {{"path", "b.txt"}}, 0, "ok"},
    };
    OracleResult r = bench::score_oracle(steps, calls);
    ASSERT(r.success);
    ASSERT_EQ(r.redundant, 1);
    ASSERT_EQ(r.wasted, 1);
}

TEST(oracle_empty_oracle_success) {
    OracleResult r = bench::score_oracle({}, {{"read", {{"path", "a.txt"}}, 0, "ok"}});
    ASSERT(r.success);
    ASSERT_EQ(r.bullseye, 1.0);
}

// ---------------------------------------------------------------------------
// Scenario loader
// ---------------------------------------------------------------------------

TEST(scenario_loader_roundtrip) {
    std::string dir = tmp_dir("loader");
#ifdef __APPLE__
    const char* platform_json = R"(["darwin"])";
#else
    const char* platform_json = R"(["linux"])";
#endif
    write_file(dir + "/s.json", std::string(R"({
        "name": "demo",
        "suite": "tools",
        "description": "d",
        "platforms": )") + platform_json +
                                    R"(,
        "prompt": "do it",
        "oracle": [
            {"tool": "read", "args": {"path": "*"}},
            {"tool": "write", "args": {"path": "*"}, "args_subset": true, "unordered": true}
        ],
        "forbidden_tools": ["bash"],
        "prompt_checks": {"must_contain": ["done"]},
        "checks": {"must_contain": ["ok"], "must_not_contain": ["oops"]},
        "template": "coding/fizzbuzz",
        "budget": {"max_steps": 5, "max_wall_ms": 1000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->name, "demo");
    ASSERT_EQ(s->suite, "tools");
    ASSERT_EQ(s->prompt, "do it");
    ASSERT_EQ(s->oracle.size(), 2u);
    ASSERT_EQ(s->oracle[0].tool, "read");
    ASSERT(s->oracle[0].args["path"] == "*");
    ASSERT(s->oracle[1].args_subset);
    ASSERT(s->oracle[1].unordered);
    ASSERT_EQ(s->forbidden_tools.size(), 1u);
    ASSERT_EQ(s->template_dir, "coding/fizzbuzz");
    ASSERT_EQ(s->max_steps, 5);
    ASSERT_EQ(s->max_wall_ms, 1000L);
    ASSERT_EQ(s->prompt_checks.must_contain.size(), 1u);
    ASSERT_EQ(s->checks.must_not_contain.size(), 1u);
    ASSERT(bench::platform_supported(*s));
}

// The live shaping suite is a measurement, so a scenario that cannot measure
// anything must not load: no retention oracle, no prompt, or a "live" scenario
// that would silently run in hermetic mode are all broken by construction.
TEST(shaping_suite_scenarios_carry_a_retention_oracle) {
    for (const char* dir : {"bench/scenarios/shaping"}) {
        int loaded = 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            if (entry.path().extension() != ".json")
                continue;
            std::string err;
            auto s = bench::load_scenario(entry.path().string(), err);
            ASSERT(s.has_value());
            ASSERT_EQ(s->suite, std::string("shaping"));
            ASSERT(!s->prompt.empty());
            ASSERT(!s->checks.must_contain.empty()); // the retention oracle
            ASSERT(!s->oracle.empty());
            ASSERT(!s->hermetic_only); // live-only: skipped in a hermetic run
            ASSERT(s->fake_replies.empty());
            ++loaded;
        }
        ASSERT(loaded >= 2);
    }
}

TEST(scenario_loader_missing_prompt_fails) {
    std::string dir = tmp_dir("loader");
    write_file(dir + "/s.json", R"({"name": "x", "suite": "s"})");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT_FALSE(s.has_value());
    ASSERT(!err.empty());
}

TEST(scenario_loader_missing_file_fails) {
    std::string err;
    auto s = bench::load_scenario("/nonexistent/bench_scenario.json", err);
    ASSERT_FALSE(s.has_value());
    ASSERT(!err.empty());
}

static std::optional<Scenario> load_from_json(const std::string& body, std::string& err) {
    std::string dir = tmp_dir("loader_json");
    write_file(dir + "/s.json", body);
    return bench::load_scenario(dir + "/s.json", err);
}

TEST(scenario_loader_reads_the_approval_policy) {
    std::string err;
    auto allowed =
        load_from_json(R"({"name": "n", "suite": "s", "prompt": "p", "approval": "allow"})", err);
    ASSERT(allowed.has_value());
    ASSERT(allowed->allow_tools);

    auto denied = load_from_json(R"({"name": "n", "suite": "s", "prompt": "p"})", err);
    ASSERT(denied.has_value());
    ASSERT(!denied->allow_tools);
}

TEST(scenario_loader_parses_turns_and_concatenates_the_stream) {
    std::string err;
    auto s = load_from_json(R"({
        "name": "mt", "suite": "multi-turn",
        "turns": [
            {"prompt": "one", "fake_replies": [{"content": "a"}],
             "oracle": [{"tool": "read"}]},
            {"prompt": "two", "fake_replies": [{"content": "b"}],
             "oracle": [{"tool": "write"}]}
        ]
    })",
                            err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->turns.size(), 2u);
    ASSERT(s->prompt.empty());
    ASSERT_EQ(s->fake_replies.size(), 2u);
    ASSERT_EQ(s->oracle.size(), 2u);
    ASSERT_EQ(s->turns[0].prompt, std::string("one"));
    ASSERT_EQ(s->oracle[1].tool, std::string("write"));
}

TEST(report_json_carries_suite_summary_and_schema) {
    bench::ScenarioReport first;
    first.name = "a";
    first.suite = "tools";
    first.kpi.success = true;
    first.kpi.prompt_tokens = 10;
    first.kpi.completion_tokens = 2;
    first.kpi.tool_calls = 1;
    first.kpi.wall_ms = 5;
    bench::ScenarioReport second = first;
    second.name = "b";
    second.kpi.success = false;

    bench::RunMeta meta;
    meta.mode = "hermetic";
    const agent::json j = agent::json::parse(bench::render_json({first, second}, meta));
    ASSERT_EQ(j["schema_version"], 3);
    ASSERT_EQ(j["suite_summary"].size(), 1u);
    ASSERT_EQ(j["suite_summary"][0]["scenarios"], 2);
    ASSERT_EQ(j["suite_summary"][0]["passed"], 1);
    ASSERT_EQ(j["suite_summary"][0]["tool_calls"], 2);
}

TEST(harness_json_carries_the_scorecard) {
    bench::HarnessScorecard sc;
    sc.passed = 1;
    sc.total = 2;
    sc.integrity = 0.5;
    sc.families["parse"] = {1, 2};
    bench::ProbeResult probe;
    probe.family = "parse";
    probe.name = "probe";
    probe.passed = true;
    probe.detail = "d";
    probe.expected = "e";
    probe.ms = 1.5;

    const agent::json j = bench::harness_json(sc, {probe}, /*with_probes=*/true);
    ASSERT_EQ(j["harness_integrity"], 0.5);
    ASSERT_EQ(j["harness_passed"], 1);
    ASSERT_EQ(j["harness_total"], 2);
    ASSERT_EQ(j["harness_families"]["parse"]["passed"], 1);
    ASSERT_EQ(j["probes"].size(), 1u);

    const agent::json summary = bench::harness_json(sc, {probe}, /*with_probes=*/false);
    ASSERT_FALSE(summary.contains("probes"));
}

TEST(scenario_loader_parses_variants) {
    std::string err;
    auto s = load_from_json(R"({
        "name": "v", "suite": "tools", "prompt": "p",
        "variants": {"stream": [false, true], "context_size": [4096, 8192],
                     "approval": ["allow", "deny"]}
    })",
                            err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->variants.size(), 3u);
    ASSERT_EQ(s->variants["stream"].size(), 2u);
}

TEST(scenario_loader_rejects_an_unknown_variant_axis) {
    std::string err;
    auto s = load_from_json(R"({
        "name": "v", "suite": "tools", "prompt": "p",
        "variants": {"temperature": [0.2]}
    })",
                            err);
    ASSERT_FALSE(s.has_value());
    ASSERT(err.find("temperature") != std::string::npos);
}

TEST(expand_variants_runs_the_matrix_and_selects_one_cell) {
    Scenario s;
    s.name = "v";
    s.variants["stream"] = {false, true};
    s.variants["approval"] = {"allow", "deny"};
    std::string err;
    auto cells = bench::expand_variants(s, /*matrix=*/true, /*variant=*/"", err);
    ASSERT(err.empty());
    ASSERT_EQ(cells.size(), 4u);
    ASSERT(cells[0].name.find("@approval=allow") != std::string::npos);
    ASSERT(cells[0].name.find("@stream=off") != std::string::npos);
    ASSERT(cells[3].stream);

    auto one = bench::expand_variants(s, /*matrix=*/false, /*variant=*/"stream=on", err);
    ASSERT(err.empty());
    ASSERT_EQ(one.size(), 1u);
    ASSERT(one[0].stream);
    ASSERT_EQ(one[0].name, std::string("v@stream=on"));
}

TEST(expand_variants_caps_the_matrix_at_eight_cells) {
    Scenario s;
    s.name = "v";
    s.variants["stream"] = {false, true};
    s.variants["context_size"] = {4096, 8192, 16384};
    s.variants["approval"] = {"allow", "deny"};
    std::string err;
    const auto cells = bench::expand_variants(s, /*matrix=*/true, /*variant=*/"", err);
    ASSERT(cells.empty());
    ASSERT(err.find("8") != std::string::npos);
}

TEST(report_json_carries_the_turns) {
    bench::ScenarioReport rep;
    rep.name = "mt";
    rep.suite = "multi-turn";
    bench::ScenarioReport::Turn turn;
    turn.index = 0;
    turn.prompt = "one";
    turn.final_text = "a";
    turn.prompt_tokens = 10;
    turn.completion_tokens = 5;
    turn.tool_calls = 1;
    turn.wall_ms = 7;
    rep.turns.push_back(turn);

    bench::RunMeta meta;
    meta.mode = "hermetic";
    const agent::json j = agent::json::parse(bench::render_json({rep}, meta));
    ASSERT_EQ(j["scenarios"][0]["turns"].size(), 1u);
    ASSERT_EQ(j["scenarios"][0]["turns"][0]["prompt"], std::string("one"));
    ASSERT_EQ(j["scenarios"][0]["turns"][0]["tool_calls"], 1);
}

TEST(scenario_loader_parses_every_optional_field) {
    std::string err;
    auto s = load_from_json(R"({
        "name": "n", "suite": "s", "prompt": "p",
        "description": "d",
        "platforms": ["linux", "darwin"],
        "hermetic_only": true,
        "model_profiles": ["m1", "m2"],
        "setup": {"files": {"a.txt": "hi"}},
        "fake_replies": [{"content": "x"}],
        "subagent_replies": [[{"content": "sub"}], "not-an-array"],
        "stream": true,
        "detection_loop": true,
        "detection_duplicate": true,
        "checks_weight": 0.8,
        "forbidden_tools": ["bash"],
        "template": "coding/fizzbuzz",
        "optimal_plan": {"read": 2},
        "difficulty": 5,
        "expected_steps": 7,
        "budget": {"max_steps": 9, "max_wall_ms": 1500}
    })",
                            err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->description, "d");
    ASSERT_EQ(s->platforms.size(), 2u);
    ASSERT(s->hermetic_only);
    ASSERT_EQ(s->model_profiles.size(), 2u);
    ASSERT(s->setup["files"]["a.txt"] == "hi");
    ASSERT_EQ(s->fake_replies.size(), 1u);
    ASSERT_EQ(s->subagent_replies.size(), 1u);
    ASSERT(s->stream);
    ASSERT(s->detection_loop);
    ASSERT(s->detection_duplicate);
    ASSERT(s->checks_weight > 0.79 && s->checks_weight < 0.81);
    ASSERT_EQ(s->forbidden_tools.size(), 1u);
    ASSERT_EQ(s->template_dir, "coding/fizzbuzz");
    ASSERT_EQ(s->optimal_plan["read"], 2);
    ASSERT_EQ(s->difficulty, 5);
    ASSERT_EQ(s->expected_steps, 7);
    ASSERT_EQ(s->max_steps, 9);
    ASSERT_EQ(s->max_wall_ms, 1500L);
}

TEST(scenario_loader_ignores_wrongly_typed_optionals) {
    std::string err;
    auto s = load_from_json(R"({
        "name": "n", "suite": "s", "prompt": "p",
        "description": 5,
        "platforms": "linux",
        "hermetic_only": "yes",
        "model_profiles": 3,
        "setup": [],
        "fake_replies": {},
        "subagent_replies": "nope",
        "stream": "true",
        "oracle": "nope",
        "checks_weight": "0.9",
        "forbidden_tools": "bash",
        "template": 7,
        "optimal_plan": [],
        "difficulty": 2.5,
        "expected_steps": "4",
        "budget": []
    })",
                            err);
    ASSERT(s.has_value());
    ASSERT(s->description.empty());
    ASSERT(s->platforms.empty());
    ASSERT_FALSE(s->hermetic_only);
    ASSERT(s->model_profiles.empty());
    ASSERT(s->setup.is_object() && s->setup.empty());
    ASSERT(s->fake_replies.is_array() && s->fake_replies.empty());
    ASSERT(s->subagent_replies.empty());
    ASSERT_FALSE(s->stream);
    ASSERT(s->oracle.empty());
    ASSERT(s->checks_weight > 0.19 && s->checks_weight < 0.21);
    ASSERT(s->forbidden_tools.empty());
    ASSERT(s->template_dir.empty());
    ASSERT(s->optimal_plan.is_object() && s->optimal_plan.empty());
    ASSERT_EQ(s->difficulty, 3);
    ASSERT_EQ(s->expected_steps, 0);
    ASSERT_EQ(s->max_steps, 0);
    ASSERT_EQ(s->max_wall_ms, 0L);
}

TEST(scenario_loader_clamps_numeric_fields) {
    std::string err;
    auto hi = load_from_json(
        R"({"name":"n","suite":"s","prompt":"p","checks_weight":5,"difficulty":99})", err);
    ASSERT(hi.has_value());
    ASSERT(hi->checks_weight > 0.99 && hi->checks_weight < 1.01);
    ASSERT_EQ(hi->difficulty, 6);
    auto lo = load_from_json(
        R"({"name":"n","suite":"s","prompt":"p","checks_weight":-2,"difficulty":0})", err);
    ASSERT(lo.has_value());
    ASSERT(lo->checks_weight > -0.01 && lo->checks_weight < 0.01);
    ASSERT_EQ(lo->difficulty, 1);
}

TEST(scenario_loader_requires_name_suite_and_prompt) {
    std::string err;
    ASSERT_FALSE(load_from_json(R"({"suite":"s","prompt":"p"})", err).has_value());
    ASSERT(err.find("name") != std::string::npos);
    ASSERT_FALSE(load_from_json(R"({"name":"n","prompt":"p"})", err).has_value());
    ASSERT(err.find("suite") != std::string::npos);
    ASSERT_FALSE(load_from_json(R"({"name":"n","suite":"s"})", err).has_value());
    ASSERT(err.find("prompt") != std::string::npos);
    ASSERT_FALSE(load_from_json(R"({"name":5,"suite":"s","prompt":"p"})", err).has_value());
    ASSERT(err.find("name") != std::string::npos);
}

TEST(scenario_loader_rejects_bad_oracle_step) {
    std::string err;
    auto s = load_from_json(R"({"name":"n","suite":"s","prompt":"p","oracle":[{"args":{}}]})", err);
    ASSERT_FALSE(s.has_value());
    ASSERT(err.find("oracle") != std::string::npos);
}

TEST(scenario_loader_rejects_bad_checks) {
    std::string err;
    auto s = load_from_json(R"({"name":"n","suite":"s","prompt":"p","checks":[1,2]})", err);
    ASSERT_FALSE(s.has_value());
    ASSERT(err.find("checks") != std::string::npos);
}

TEST(scenario_loader_reports_invalid_json) {
    std::string err;
    auto s = load_from_json("{ not json", err);
    ASSERT_FALSE(s.has_value());
    ASSERT(err.find("JSON") != std::string::npos);
}

TEST(scenario_loader_subagent_replies_keeps_only_arrays) {
    std::string err;
    auto s = load_from_json(
        R"({"name":"n","suite":"s","prompt":"p","subagent_replies":[[{"a":1}],"skip",42]})", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->subagent_replies.size(), 1u);
    ASSERT_EQ(s->subagent_replies[0].size(), 1u);
}

TEST(scenario_loader_parses_must_contain_any_groups) {
    std::string err;
    auto s = load_from_json(R"({"name":"n","suite":"s","prompt":"p",)"
                            R"("checks":{"must_contain_any":[["a","b"],["c"],"skip",[""]]}})",
                            err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->checks.must_contain_any.size(), 2u);
    ASSERT_EQ(s->checks.must_contain_any[0].size(), 2u);
    ASSERT_EQ(s->checks.must_contain_any[1].size(), 1u);
}

TEST(scenario_loader_checks_ignore_non_strings) {
    std::string err;
    auto s = load_from_json(R"({"name":"n","suite":"s","prompt":"p",)"
                            R"("prompt_checks":{"must_contain":["a",5,true]},)"
                            R"("checks":{"must_not_contain":["b",{"x":1}]}})",
                            err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->prompt_checks.must_contain.size(), 1u);
    ASSERT_EQ(s->prompt_checks.must_contain[0], "a");
    ASSERT_EQ(s->checks.must_not_contain.size(), 1u);
    ASSERT_EQ(s->checks.must_not_contain[0], "b");
}

TEST(scenario_platform_filter) {
    Scenario s;
#ifdef __APPLE__
    s.platforms = {"darwin"};
    ASSERT(bench::platform_supported(s));
    s.platforms = {"linux"};
    ASSERT_FALSE(bench::platform_supported(s));
#else
    s.platforms = {"darwin"};
    ASSERT_FALSE(bench::platform_supported(s));
    s.platforms = {"linux"};
    ASSERT(bench::platform_supported(s));
#endif
    s.platforms.clear();
    ASSERT(bench::platform_supported(s));
}

// ---------------------------------------------------------------------------
// Recorder
// ---------------------------------------------------------------------------

TEST(recorder_pairs_tool_call_and_result) {
    Recorder rec;
    agent::AgentHooks hooks = rec.hooks();
    hooks.on_tool_call("read", {{"path", "a.txt"}});
    hooks.on_tool_result("read", agent::ToolResult{true, "hello", "", agent::json{}},
                         agent::json::object());
    ASSERT_EQ(rec.stream().tools.size(), 1u);
    const bench::ToolEvent& e = rec.stream().tools[0];
    ASSERT_EQ(e.name, "read");
    ASSERT(e.ok);
    ASSERT_EQ(e.error, "");
    ASSERT_EQ(e.args["path"], "a.txt");
    ASSERT(e.duration_ms >= 0);
}

TEST(recorder_concurrent_pairing_out_of_order) {
    Recorder rec;
    agent::AgentHooks hooks = rec.hooks();
    hooks.on_tool_call("read", {{"path", "a.txt"}});
    hooks.on_tool_call("search", {{"query", "x"}});
    hooks.on_tool_result("search", agent::ToolResult{true, "hit", "", agent::json{}},
                         agent::json::object());
    hooks.on_tool_result("read", agent::ToolResult{true, "text", "", agent::json{}},
                         agent::json::object());
    ASSERT_EQ(rec.stream().tools.size(), 2u);
    bool seen_read = false, seen_search = false;
    for (const auto& e : rec.stream().tools) {
        seen_read |= e.name == "read" && e.ok;
        seen_search |= e.name == "search" && e.ok;
        ASSERT(e.duration_ms >= 0);
    }
    ASSERT(seen_read);
    ASSERT(seen_search);
}

TEST(recorder_denied_and_timeout_flags) {
    Recorder rec;
    agent::AgentHooks hooks = rec.hooks();
    hooks.on_tool_call("bash", {{"command", "rm -rf /"}});
    hooks.on_tool_result("bash",
                         agent::ToolResult{false, "", "denied", agent::json{{"denied", true}}},
                         agent::json::object());
    hooks.on_tool_call("read", {{"path", "a.txt"}});
    hooks.on_tool_result("read",
                         agent::ToolResult{false, "", "timeout", agent::json{{"timeout", true}}},
                         agent::json::object());
    // The spellings a legacy or third-party tool emits: a numeric flag must be
    // adopted, not thrown — this read is what used to kill a bench run.
    hooks.on_tool_call("bash", {{"command", "make test"}});
    hooks.on_tool_result(
        "bash", agent::ToolResult{false, "", "timed out after 60s", agent::json{{"timeout", 60}}},
        agent::json::object());
    ASSERT_EQ(rec.stream().tools.size(), 3u);
    ASSERT(rec.stream().tools[0].denied);
    ASSERT(rec.stream().tools[1].timeout);
    ASSERT(rec.stream().tools[2].timeout);
}

TEST(recorder_counts_workspace_cd_prefix) {
    Recorder rec;
    agent::AgentHooks hooks = rec.hooks();
    const std::string root = agent::Workspace::project_root();
    hooks.on_tool_call("bash", {{"command", "cd " + root + " && grep foo ."}});
    hooks.on_tool_call("bash", {{"command", "cd " + root + "&& ls"}});
    hooks.on_tool_call("bash", {{"command", "cd " + root + "/ && ls"}});
    hooks.on_tool_call("bash", {{"command", "cd " + root}});
    hooks.on_tool_call("bash", {{"command", "cd /tmp && ls"}});
    hooks.on_tool_call("bash", {{"command", "cd " + root + "x && ls"}});
    hooks.on_tool_call("bash", {{"command", "ls"}});
    hooks.on_tool_call("read", {{"path", "a.txt"}});
    ASSERT_EQ(rec.stream().bash_cd_prefix, 4);
}

TEST(recorder_status_parsing) {
    Recorder rec;
    rec.on_status("LLM error - retrying (2/3) in 1s");
    rec.on_status("LLM request repaired, retrying (generation)");
    rec.on_status("tool recovery: injected steer");
    rec.on_status("text loop: injected recovery steer");
    rec.on_status("loop detected: breaking tool loop");
    rec.on_status("server rejected model \"qwen\"");
    rec.on_status("tool recovery failed, stopping");
    ASSERT_EQ(rec.stream().retries.size(), 1u);
    ASSERT_EQ(rec.stream().retries[0].attempt, 2);
    ASSERT_EQ(rec.stream().recoveries.size(), 5u);
    ASSERT_EQ(rec.stream().recoveries[0].kind, "repaired");
    ASSERT_EQ(rec.stream().recoveries[1].kind, "steer");
    ASSERT_EQ(rec.stream().recoveries[4].kind, "model");
    ASSERT(rec.stream().hard_stop);
}

TEST(recorder_iteration_debug) {
    Recorder rec;
    rec.on_debug("iteration 3/100");
    ASSERT_EQ(rec.stream().iterations, 3);
}

TEST(recorder_stats_accumulate) {
    Recorder rec;
    agent::Stats s;
    s.latency_ms = 120;
    s.tps = 40;
    s.prompt_tokens = 100;
    s.completion_tokens = 50;
    s.valid = true;
    rec.on_stats(s);
    ASSERT_EQ(rec.stream().stats.size(), 1u);
    ASSERT_EQ(rec.stream().prompt_tokens, 100L);
    ASSERT_EQ(rec.stream().completion_tokens, 50L);
    ASSERT_EQ(rec.stream().ttft_ms, 120.0);
}

// ---------------------------------------------------------------------------
// KPI computation
// ---------------------------------------------------------------------------

TEST(kpi_computation_synthesized_stream) {
    bench::EventStream stream;
    stream.tools.push_back({"read", {{"path", "a.txt"}}, true, "", false, false, 5});
    stream.tools.push_back({"write", {{"path", "b.txt"}}, true, "", false, false, 7});
    stream.retries.push_back({2});
    stream.recoveries.push_back({"repaired"});
    stream.recoveries.push_back({"steer"});
    stream.stats.push_back({100, 10, 10, 20});
    stream.iterations = 3;
    stream.ttft_ms = 100;
    stream.prompt_tokens = 10;
    stream.completion_tokens = 20;

    OracleResult oracle;
    oracle.success = true;
    oracle.bullseye = 1.0;
    oracle.matched_steps = 2;
    oracle.total_steps = 2;
    oracle.on_oracle_calls = 2;
    oracle.total_calls = 2;
    oracle.arg_precision = 1.0;

    ResourceMeter meter;
    meter.start();
    meter.stop();

    TemplateResult tmpl;

    Checks pc;
    pc.must_contain = {"done"};

    Kpi k = bench::compute_kpi(stream, oracle, meter, tmpl, pc, "all done.", 5000, 3000);
    ASSERT(k.success);
    ASSERT_EQ(k.bullseye, 1.0);
    ASSERT_EQ(k.tool_call_accuracy, 1.0);
    ASSERT_EQ(k.arg_precision, 1.0);
    ASSERT_EQ(k.steps, 3);
    ASSERT_EQ(k.retries, 1);
    ASSERT_EQ(k.recoveries, 2);
    ASSERT_EQ(k.steers, 1);
    ASSERT_EQ(k.wall_ms, 5000L);
    ASSERT_EQ(k.bullseye_at_ms, 3000L);
    ASSERT_EQ(k.ttft_ms, 100.0);
    ASSERT_EQ(k.tps_avg, 10.0);
    ASSERT_EQ(k.prompt_tokens, 10L);
    ASSERT_EQ(k.completion_tokens, 20L);
    ASSERT_EQ(k.artifact_score, 1.0);
    ASSERT_EQ(k.prompt_adherence, 1.0);
}

static Kpi kpi_of(bench::EventStream& stream, const OracleResult& oracle = {},
                  const TemplateResult& tmpl = {}, const Checks& pc = {},
                  const std::string& final_text = "") {
    ResourceMeter meter;
    meter.start();
    meter.stop();
    return bench::compute_kpi(stream, oracle, meter, tmpl, pc, final_text, 0, 0);
}

TEST(kpi_reports_compaction_accounting) {
    bench::EventStream stream;
    stream.compressions = 3;
    agent::CompressionResult first;
    first.tokens_before = 1000;
    first.payload_tokens_before = 1000;
    first.payload_tokens_after = 400;
    first.archive_tokens = 30;
    agent::CompressionResult second;
    second.tokens_before = 500;
    second.payload_tokens_before = 500;
    second.payload_tokens_after = 120;
    second.archive_tokens = 25;
    agent::CompressionResult failed;
    failed.error = "no reduction";
    stream.compactions = {first, second, failed};

    Kpi k = kpi_of(stream);
    // The run's reduction is first input -> last successful output.
    ASSERT_EQ(k.compaction_tokens_before, 1000L);
    ASSERT_EQ(k.compaction_tokens_after, 120L);
    ASSERT_EQ(k.compaction_archive_tokens, 25L);
    ASSERT_EQ(k.compaction_failures, 1);
    ASSERT(k.compaction_ratio > 0.11 && k.compaction_ratio < 0.13);
}

TEST(kpi_without_a_compaction_is_neutral) {
    bench::EventStream stream;
    Kpi k = kpi_of(stream);
    ASSERT_EQ(k.compaction_tokens_before, 0L);
    ASSERT_EQ(k.compaction_ratio, 1.0);
    ASSERT_EQ(k.compaction_failures, 0);
}

TEST(kpi_requires_a_real_compaction_when_a_ratio_is_requested) {
    // "No compaction" must not pass a scenario that asked for one.
    bench::Scenario s;
    s.max_compaction_ratio = 0.9;
    s.min_compactions = 1;
    for (int i = 0; i < 2; ++i) {
        bench::EventStream stream;
        if (i == 1) {
            agent::CompressionResult c;
            c.payload_tokens_before = 1000;
            c.payload_tokens_after = 800;
            stream.compressions = 1;
            stream.compactions = {c};
        }
        Kpi k = kpi_of(stream);
        k.success = true;
        ASSERT_EQ(bench::kpi_success(k, s), i == 1);
    }
}

TEST(recorder_captures_compaction_results) {
    bench::Recorder rec;
    agent::CompressionResult r;
    r.payload_tokens_before = 900;
    r.payload_tokens_after = 90;
    r.archive_tokens = 20;
    rec.on_compression(r);
    ASSERT_EQ(rec.stream().compactions.size(), 1u);
    ASSERT_EQ(rec.stream().compactions[0].payload_tokens_before, 900u);
    ASSERT_EQ(rec.stream().compactions[0].payload_tokens_after, 90u);
}

TEST(kpi_classifies_tool_failures) {
    bench::EventStream stream;
    stream.calls = {
        {"read", {}, 0, "error"},  // first matching record wins
        {"bash", {}, 0, "error"},  // timeout flag
        {"write", {}, 0, "error"}, // no usable record -> generic
        {"grep", {}, 0, "denied"}, {"ls", {}, 0, "ok"},
    };
    stream.tools = {
        {"read", {}, false, "plain error", false, false, 1},
        {"read", {}, false, "timed out", false, true, 2},
        {"bash", {}, false, "timed out", false, true, 3},
        {"write", {}, false, "", false, false, 4}, // empty error is not a signal
    };
    Kpi k = kpi_of(stream);
    ASSERT_EQ(k.tool_failures, 3);
    ASSERT_EQ(k.failure_taxonomy["error"], 2);
    ASSERT_EQ(k.failure_taxonomy["timeout"], 1);
    ASSERT_EQ(k.tool_denied, 1);
}

TEST(kpi_average_tps_ignores_samples_without_a_rate) {
    bench::EventStream stream;
    stream.stats = {{100, 10, 0, 0}, {100, -1, 0, 0}, {100, 20, 0, 0}};
    ASSERT_EQ(kpi_of(stream).tps_avg, 15.0);
}

TEST(kpi_average_tps_is_negative_one_without_any_sample) {
    bench::EventStream stream;
    stream.stats = {{100, -1, 0, 0}};
    ASSERT_EQ(kpi_of(stream).tps_avg, -1.0);
}

TEST(kpi_counts_distinct_written_files) {
    bench::EventStream stream;
    stream.tools = {
        {"write", {{"path", "a.txt"}}, true, "", false, false, 1},
        {"write", {{"path", "a.txt"}}, true, "", false, false, 1},
        {"write", {{"path", "b.txt"}}, true, "", false, false, 1},
        {"read", {{"path", "c.txt"}}, true, "", false, false, 1},
        {"write", {{"nopath", "x"}}, true, "", false, false, 1},
        {"write", {{"path", 5}}, true, "", false, false, 1},
    };
    ASSERT_EQ(kpi_of(stream).files_touched, 2);
}

TEST(kpi_tool_call_accuracy_defaults_to_one_without_calls) {
    bench::EventStream stream;
    OracleResult oracle;
    oracle.total_calls = 0;
    ASSERT_EQ(kpi_of(stream, oracle).tool_call_accuracy, 1.0);
    oracle.total_calls = 4;
    oracle.on_oracle_calls = 3;
    ASSERT_EQ(kpi_of(stream, oracle).tool_call_accuracy, 0.75);
}

TEST(kpi_template_absent_is_full_credit) {
    bench::EventStream stream;
    Kpi k = kpi_of(stream);
    ASSERT_EQ(k.artifact_score, 1.0);
    ASSERT(k.compile_ok);
    ASSERT(k.behavior_equivalent);
    ASSERT_EQ(k.structure_checks, 1.0);
}

TEST(kpi_template_present_is_reported_verbatim) {
    bench::EventStream stream;
    TemplateResult tmpl;
    tmpl.tests_total = 4;
    tmpl.tests_passed = 3;
    tmpl.compile_ok = false;
    tmpl.behavior_equivalent = false;
    tmpl.structure_checks = 0.5;
    Kpi k = kpi_of(stream, {}, tmpl);
    ASSERT_EQ(k.artifact_score, 0.75);
    ASSERT_FALSE(k.compile_ok);
    ASSERT_FALSE(k.behavior_equivalent);
    ASSERT_EQ(k.structure_checks, 0.5);
}

TEST(kpi_success_requires_adherence_and_no_hard_stop) {
    bench::EventStream stream;
    OracleResult oracle;
    oracle.success = true;
    Checks pc;
    pc.must_contain = {"done"};
    ASSERT_FALSE(kpi_of(stream, oracle, {}, pc, "not there").success);
    ASSERT(kpi_of(stream, oracle, {}, pc, "all done").success);
    stream.hard_stop = true;
    ASSERT_FALSE(kpi_of(stream, oracle, {}, pc, "all done").success);
}

TEST(kpi_budget_enforcement) {
    Scenario s;
    s.max_steps = 2;
    Kpi k;
    k.success = true;
    k.steps = 3;
    ASSERT_FALSE(bench::kpi_success(k, s));
    s.max_steps = 0;
    ASSERT(bench::kpi_success(k, s));
}

// ---------------------------------------------------------------------------
// Resources
// ---------------------------------------------------------------------------

TEST(resource_meter_samples) {
    ResourceMeter meter;
    meter.start();
    volatile long sink = 0;
    for (int i = 0; i < 100000; ++i)
        sink += i;
    (void)sink;
    meter.stop();
    ASSERT(meter.cpu_ms() >= 0);
    ASSERT(meter.peak_rss_kb() > 0);
}

// ---------------------------------------------------------------------------
// Template engine (real compilation)
// ---------------------------------------------------------------------------

TEST(template_structure_checks) {
    std::string dir = tmp_dir("tpl");
    write_file(dir + "/checks.json",
               R"({"must_contain": ["fizzbuzz"], "must_not_contain": ["std::sort"]})");
    std::vector<bench::StructureCheck> out;
    std::string err;
    ASSERT(bench::load_structure_checks(dir, out, err));
    ASSERT_EQ(out.size(), 2u);
    ASSERT_EQ(out[0].kind, "must_contain");
    ASSERT_EQ(out[0].pattern, "fizzbuzz");
}

TEST(template_validate_reference_and_score_artifact) {
    std::string dir = tmp_dir("tplrun");
    std::string tpl = dir + "/template";
    fs::create_directories(tpl + "/reference");
    fs::create_directories(tpl + "/hidden_tests");
    write_file(tpl + "/reference/solution.h", "#pragma once\n"
                                              "#include <string>\n"
                                              "std::string fizzbuzz(int n);\n");
    write_file(tpl + "/reference/solution.cpp", "#include \"solution.h\"\n"
                                                "std::string fizzbuzz(int n) {\n"
                                                "  if (n % 15 == 0) return \"FizzBuzz\";\n"
                                                "  if (n % 3 == 0) return \"Fizz\";\n"
                                                "  if (n % 5 == 0) return \"Buzz\";\n"
                                                "  return std::to_string(n);\n"
                                                "}\n");
    write_file(tpl + "/hidden_tests/test_main.cpp",
               "#include \"solution.h\"\n"
               "#include <cstdio>\n"
               "#include <cstdlib>\n"
               "int main(int argc, char** argv) {\n"
               "  int n = argc > 1 ? std::atoi(argv[1]) : 3;\n"
               "  std::printf(\"%s\", fizzbuzz(n).c_str());\n"
               "  return fizzbuzz(n) == std::string(\"Fizz\") ? 0 : 1;\n"
               "}\n");
    write_file(tpl + "/checks.json", R"({"must_contain": ["fizzbuzz"]})");

    // Reference artifact: identical files -> validate + equivalent + pass.
    std::string art_ref = dir + "/artifact_ref";
    fs::create_directories(art_ref);
    {
        std::ifstream in(tpl + "/reference/solution.h");
        std::ofstream out(art_ref + "/solution.h");
        out << in.rdbuf();
        in.close();
        std::ifstream in2(tpl + "/reference/solution.cpp");
        std::ofstream out2(art_ref + "/solution.cpp");
        out2 << in2.rdbuf();
    }
    std::string err;
    TemplateResult r = bench::run_template(tpl, art_ref, "g++", err);
    ASSERT(r.compile_ok);
    ASSERT_EQ(r.tests_passed, r.tests_total);
    ASSERT(r.tests_total > 0);
    ASSERT(r.behavior_equivalent);
    ASSERT_EQ(r.structure_checks, 1.0);
    ASSERT(r.artifact_loc > 0);
    ASSERT_EQ(err, "");
}

TEST(template_artifact_failure_no_equivalence) {
    std::string dir = tmp_dir("tplfail");
    std::string tpl = dir + "/template";
    fs::create_directories(tpl + "/reference");
    fs::create_directories(tpl + "/hidden_tests");
    write_file(tpl + "/reference/solution.h",
               "#pragma once\n#include <string>\nstd::string fizzbuzz(int n);\n");
    write_file(tpl + "/reference/solution.cpp", "#include \"solution.h\"\n"
                                                "std::string fizzbuzz(int n) {\n"
                                                "  if (n % 15 == 0) return \"FizzBuzz\";\n"
                                                "  if (n % 3 == 0) return \"Fizz\";\n"
                                                "  if (n % 5 == 0) return \"Buzz\";\n"
                                                "  return std::to_string(n);\n"
                                                "}\n");
    write_file(tpl + "/hidden_tests/test_main.cpp",
               "#include \"solution.h\"\n#include <cstdlib>\n"
               "int main() { return fizzbuzz(3) == \"Fizz\" ? 0 : 1; }\n");

    // Broken artifact: fizzbuzz(3) returns "Fizzz".
    std::string art = dir + "/artifact";
    fs::create_directories(art);
    write_file(art + "/solution.h",
               "#pragma once\n#include <string>\nstd::string fizzbuzz(int n);\n");
    write_file(art + "/solution.cpp", "#include \"solution.h\"\n"
                                      "std::string fizzbuzz(int) { return \"Fizzz\"; }\n");
    write_file(tpl + "/checks.json", R"({"must_contain": ["fizzbuzz"]})");

    std::string err;
    TemplateResult r = bench::run_template(tpl, art, "g++", err);
    ASSERT(r.compile_ok);
    ASSERT_EQ(r.tests_passed, 0);
    ASSERT_EQ(r.tests_total, 1);
    ASSERT_FALSE(r.behavior_equivalent);
}

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

TEST(report_text_renders_scenario_and_verdict) {
    bench::ScenarioReport rep;
    rep.name = "demo-scenario";
    rep.suite = "tools";
    rep.kpi.success = true;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string text = bench::render_text({rep}, meta);
    ASSERT(text.find("demo-scenario") != std::string::npos);
    ASSERT(text.find("PASS") != std::string::npos);

    std::string rendered = bench::render_json({rep}, meta);
    ASSERT(rendered.find("demo-scenario") != std::string::npos);
    ASSERT(rendered.find("success") != std::string::npos);
}

// ---------------------------------------------------------------------------
// End-to-end hermetic run (runner + agent + fake client)
// ---------------------------------------------------------------------------

TEST(e2e_hermetic_read_scenario) {
    std::string dir = tmp_dir("e2e");
    write_file(dir + "/s.json", R"({
        "name": "e2e-read",
        "suite": "tools",
        "prompt": "what is in a.txt",
        "setup": {"files": {"a.txt": "hello world"}},
        "fake_replies": [
            {"tool_calls": [{"id": "call_1", "type": "function",
                             "function": {"name": "read",
                                          "arguments": "{\"path\":\"a.txt\"}"}}],
             "prompt_tokens": 50, "completion_tokens": 10},
            {"content": "done. a.txt contains hello world.",
             "prompt_tokens": 60, "completion_tokens": 5},
            {"content": "yes", "prompt_tokens": 1, "completion_tokens": 1}
        ],
        "oracle": [{"tool": "read", "args": {"path": "a.txt"}}],
        "checks": {"must_contain": ["hello world"]},
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->fake_replies.size(), 3u);

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";

    // The runner owns a fresh Agent + recorder + workspace per scenario.
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);
    ASSERT(rep.kpi.success);
    ASSERT_EQ(rep.kpi.bullseye, 1.0);
    ASSERT_EQ(rep.kpi.steps, 2);
    ASSERT_EQ(rep.kpi.tool_call_accuracy, 1.0);
    ASSERT_EQ(rep.kpi.prompt_adherence, 1.0);
    ASSERT(rep.kpi.wall_ms >= 0);
}

TEST(e2e_hermetic_variant_cell_runs) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/tools/t-06-write-verify-loop.json", err);
    ASSERT(s.has_value());
    auto cells = bench::expand_variants(*s, /*matrix=*/true, /*variant=*/"", err);
    ASSERT(err.empty());
    ASSERT_EQ(cells.size(), 2u);
    ASSERT_EQ(cells[1].context_size, 8192);

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(cells[1], opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT(rep.kpi.success);
    ASSERT_EQ(rep.name, std::string("t-06-write-verify-loop@context_size=8192"));
}

TEST(e2e_hermetic_multi_turn_scenario) {
    std::string dir = tmp_dir("e2e_multi");
    write_file(dir + "/s.json", R"({
        "name": "e2e-multi", "suite": "multi-turn",
        "setup": {"files": {"a.txt": "hello", "b.txt": "world"}},
        "turns": [
            {"prompt": "read a.txt",
             "fake_replies": [
                 {"tool_calls": [{"id": "c1", "type": "function",
                                  "function": {"name": "read",
                                               "arguments": "{\"path\":\"a.txt\"}"}}],
                  "prompt_tokens": 10, "completion_tokens": 2},
                 {"content": "a.txt has hello", "prompt_tokens": 12, "completion_tokens": 2}
             ],
             "oracle": [{"tool": "read", "args": {"path": "a.txt"}}],
             "checks": {"must_contain": ["hello"]}},
            {"prompt": "read b.txt",
             "fake_replies": [
                 {"tool_calls": [{"id": "c2", "type": "function",
                                  "function": {"name": "read",
                                               "arguments": "{\"path\":\"b.txt\"}"}}],
                  "prompt_tokens": 12, "completion_tokens": 2},
                 {"content": "done", "prompt_tokens": 14, "completion_tokens": 2}
             ],
             "oracle": [{"tool": "read", "args": {"path": "b.txt"}}],
             "checks": {"must_contain": ["done"]}}
        ],
        "checks": {"must_contain": ["done"]},
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->turns.size(), 2u);

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT(rep.kpi.success);
    ASSERT_EQ(rep.turns.size(), 2u);
    ASSERT_EQ(rep.turns[0].tool_calls, 1);
    ASSERT_EQ(rep.turns[1].tool_calls, 1);
    ASSERT_EQ(rep.turns[0].final_text, std::string("a.txt has hello"));
    ASSERT_EQ(rep.turns[1].final_text, std::string("done"));
}

// The shipped delegate scenario runs end to end: the parent calls delegate
// twice, each worker runs on its own thread with its own script, the parent
// ends without waiting, and the suite's force-join makes the result
// deterministic before scoring.
TEST(e2e_hermetic_delegate_scenario) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/delegate/d-01-two-area-survey.json", err);
    ASSERT(s.has_value());
    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);
    ASSERT(rep.kpi.success);
    ASSERT_EQ(rep.kpi.bullseye, 1.0);
    ASSERT_EQ(rep.suite, std::string("delegate"));
    int delegates = 0;
    for (const auto& call : rep.tool_calls)
        delegates += call.first.rfind("delegate", 0) == 0 ? 1 : 0;
    ASSERT_EQ(delegates, 2);
}

// run_one_scenario must restore the workspace root it overrode for the
// scenario's temp workspace. Without the restore, a serial multi-scenario
// run (and the harness probes running after scenarios) sees a root that
// points at a workspace already removed at teardown — the bash tool then
// cannot spawn, and dispatch fails.
// The per-call and per-step metrics the report is filled from: two calls
// dispatched in one step, their telemetry paired with the recorded results, and
// the plan metrics for an in-order oracle.
TEST(e2e_hermetic_run_metrics) {
    std::string dir = tmp_dir("e2e_metrics");
    write_file(dir + "/s.json", R"({
        "name": "e2e-metrics",
        "suite": "tools",
        "prompt": "read both files",
        "setup": {"files": {"a.txt": "alpha", "b.txt": "beta"}},
        "fake_replies": [
            {"tool_calls": [{"id": "c1", "type": "function",
                             "function": {"name": "read", "arguments": "{\"path\":\"a.txt\"}"}},
                            {"id": "c2", "type": "function",
                             "function": {"name": "read", "arguments": "{\"path\":\"b.txt\"}"}}]},
            {"content": "both read."}
        ],
        "oracle": [{"tool": "read", "args": {"path": "a.txt"}},
                   {"tool": "read", "args": {"path": "b.txt"}}],
        "checks": {"must_contain": ["both read"]},
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT(s.has_value());

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);

    // Both calls were dispatched in the same loop iteration.
    ASSERT_EQ(rep.max_calls_per_step, 2);
    ASSERT_EQ(rep.calls_per_step_mean, 2.0);
    ASSERT_EQ(rep.calls_per_step_p95, 2.0);
    // Every recorded call is paired with its result telemetry.
    ASSERT_EQ(rep.tool_calls.size(), 2u);
    ASSERT_EQ(rep.tool_details.size(), 2u);
    ASSERT_EQ(rep.tool_details[0].name, "read");
    ASSERT(rep.tool_details[0].status != "");
    // The oracle matched in dependency order, and nothing was replanned.
    ASSERT_EQ(rep.plan_adherence_ratio, 1.0);
    ASSERT_FALSE(rep.dependency_violation);
    ASSERT_FALSE(rep.replan_adapted);
}

TEST(e2e_hermetic_restores_workspace_root) {
    const std::string prior = agent::Workspace::project_root();

    std::string dir = tmp_dir("wsrestore");
    write_file(dir + "/s.json", R"({
        "name": "e2e-restore",
        "suite": "tools",
        "prompt": "what is in a.txt",
        "setup": {"files": {"a.txt": "hi"}},
        "fake_replies": [
            {"content": "done", "prompt_tokens": 1, "completion_tokens": 1}
        ],
        "budget": {"max_steps": 5, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/s.json", err);
    ASSERT(s.has_value());

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);

    // The root must be back to the pre-run value — never a deleted temp ws.
    ASSERT_EQ(agent::Workspace::project_root(), prior);
}

int main() {
    return agent::test::run_all();
}

// ---------------------------------------------------------------------------
// Scoring (v2 — continuous, weighted, discriminating)
// ---------------------------------------------------------------------------

static bench::Kpi perfect_kpi() {
    bench::Kpi k;
    k.success = true;
    k.bullseye = 1.0;
    k.tool_call_accuracy = 1.0;
    k.arg_precision = 1.0;
    k.prompt_adherence = 1.0;
    return k;
}

#define ASSERT_NEAR(a, b, eps)                                                                     \
    do {                                                                                           \
        const double _a = (a);                                                                     \
        const double _b = (b);                                                                     \
        if (_a < _b - (eps) || _a > _b + (eps))                                                    \
            ::agent::test::fail("assert_near failed: " #a " ~= " #b " (" + std::to_string(_a) +    \
                                " vs " + std::to_string(_b) + ")");                                \
    } while (0)

TEST(score_perfect_run_100) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}, {"write", {{"path", "b.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 2;
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_EQ(sc.correctness, 100.0);
    ASSERT_EQ(sc.efficiency, 100.0);
    ASSERT_EQ(sc.robustness, 100.0);
    ASSERT_EQ(sc.adherence, 100.0);
    ASSERT_EQ(sc.total, 100.0);
}

TEST(score_template_partial_artifact) {
    Scenario s;
    s.template_dir = "coding/x";
    Kpi k = perfect_kpi();
    k.steps = 1;
    k.artifact_score = 0.5;
    k.compile_ok = true;
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_NEAR(sc.correctness, 85.0, 0.01);
    ASSERT_NEAR(sc.total, 94.0, 0.01);
}

TEST(score_efficiency_penalties) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}, {"write", {{"path", "b.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 4;
    k.wasted = 2;
    k.redundant = 1;
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_NEAR(sc.efficiency, 40.0, 0.01);
    ASSERT_NEAR(sc.total, 85.0, 0.01);
}

TEST(score_robustness_hard_stop) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 1;
    k.hard_stop = true;
    k.success = false; // compute_kpi marks hard stops as failures
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_NEAR(sc.robustness, 0.0, 0.01);
    ASSERT_NEAR(sc.total, 60.0, 0.01); // partial credit capped at 60
}

TEST(score_failure_cap_keeps_partial_credit) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 1;
    k.success = false; // one failed check, otherwise flawless
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_NEAR(sc.correctness, 100.0, 0.01);
    ASSERT_NEAR(sc.total, 60.0, 0.01);
}

TEST(score_adherence_forbidden_penalty) {
    Scenario s;
    s.prompt_checks.must_contain = {"done"};
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 1;
    bench::Score sc = bench::compute_score(k, s, 1.0, 2, 100.0);
    ASSERT_NEAR(sc.adherence, 50.0, 0.01);
    ASSERT_NEAR(sc.total, 97.5, 0.01);
}

TEST(score_expected_steps_from_oracle) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}},
                {"write", {{"path", "b.txt"}}},
                {"bash", {{"command", "*"}}}};
    Kpi k = perfect_kpi();
    k.steps = 3;
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 100.0);
    ASSERT_EQ(sc.efficiency, 100.0);
}

TEST(run_score_difficulty_weighted) {
    bench::ScenarioReport a;
    a.difficulty = 1;
    a.score.total = 100.0;
    bench::ScenarioReport b;
    b.difficulty = 3;
    b.score.total = 50.0;
    double score = bench::run_score({a, b});
    ASSERT_EQ(score, 62.5);
}

TEST(run_score_empty_1000) {
    double score = bench::run_score({});
    ASSERT_EQ(score, 100.0);
}

// ---------------------------------------------------------------------------
// Markdown report
// ---------------------------------------------------------------------------

TEST(report_markdown_renders_score_and_table) {
    bench::ScenarioReport rep;
    rep.name = "demo-scenario";
    rep.suite = "tools";
    rep.kpi.success = true;
    rep.kpi.bullseye = 1.0;
    rep.kpi.steps = 2;
    rep.difficulty = 3;
    rep.score.total = 95.0;
    bench::RunMeta meta;
    meta.mode = "live";
    meta.model = "test-model";
    std::string md = bench::render_markdown({rep}, meta);
    ASSERT(md.find("demo-scenario") != std::string::npos);
    ASSERT(md.find("950/1000") != std::string::npos);
    ASSERT(md.find('|') != std::string::npos);
}

TEST(report_markdown_comparison_matrix) {
    bench::ScenarioReport a;
    a.name = "s1";
    a.suite = "t";
    a.difficulty = 3;
    a.score.total = 90.0;
    a.kpi.success = true;
    bench::ScenarioReport b;
    b.name = "s1";
    b.suite = "t";
    b.difficulty = 3;
    b.score.total = 60.0;
    b.kpi.success = false;
    bench::RunMeta m1;
    m1.model = "model-a";
    bench::RunMeta m2;
    m2.model = "model-b";
    std::string md = bench::render_markdown_comparison({{m1, {a}}, {m2, {b}}});
    ASSERT(md.find("model-a") != std::string::npos);
    ASSERT(md.find("model-b") != std::string::npos);
    ASSERT(md.find("90") != std::string::npos);
    ASSERT(md.find("60") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Agentic tool KPIs (per-model tool efficiency)
// ---------------------------------------------------------------------------

TEST(kpi_tool_aggregation_from_stream) {
    bench::EventStream stream;
    stream.calls.push_back({"read", {{"path", "a.txt"}}, 0, "ok"});
    stream.calls.push_back({"read", {{"path", "b.txt"}}, 0, "error"});
    stream.calls.push_back({"bash", {{"command", "ls"}}, 0, "denied"});
    stream.calls.push_back({"read", {{"path", "a.txt"}}, 0, "ok"});
    stream.bash_cd_prefix = 2;

    OracleResult oracle;
    oracle.success = true;
    oracle.bullseye = 1.0;
    oracle.total_steps = 2;
    oracle.matched_steps = 2;
    oracle.on_oracle_calls = 2;
    oracle.total_calls = 4;
    oracle.arg_precision = 1.0;
    oracle.redundant = 1; // identical read a.txt twice (score_oracle detects)

    ResourceMeter meter;
    TemplateResult tmpl;
    Checks pc;

    Kpi k = bench::compute_kpi(stream, oracle, meter, tmpl, pc, "done.", 1000, 500);
    ASSERT_EQ(k.tool_calls, 4);
    ASSERT_EQ(k.tool_failures, 1);
    ASSERT_EQ(k.tool_denied, 1);
    ASSERT_EQ(k.redundant, 1); // read a.txt twice
    ASSERT_EQ(k.bash_cd_prefix, 2);
}

TEST(report_markdown_agentic_profile) {
    bench::ScenarioReport rep;
    rep.name = "demo";
    rep.suite = "tools";
    rep.kpi.success = true;
    rep.kpi.bullseye = 1.0;
    rep.kpi.steps = 3;
    rep.kpi.tool_calls = 5;
    rep.kpi.tool_failures = 1;
    rep.kpi.tool_denied = 0;
    rep.kpi.redundant = 2;
    rep.kpi.retries = 1;
    rep.difficulty = 3;
    rep.score.total = 90.0;
    bench::RunMeta meta;
    meta.mode = "live";
    meta.model = "m1";
    std::string md = bench::render_markdown({rep}, meta);
    ASSERT(md.find("Agentic profile") != std::string::npos);
    ASSERT(md.find("tool failures") != std::string::npos);
    ASSERT(md.find('1') != std::string::npos);
}

// ---------------------------------------------------------------------------
// Agentic performance: distance from the optimal tool plan
// ---------------------------------------------------------------------------

static bench::Agentic agentic_for(const std::vector<bench::ToolCallEvent>& calls,
                                  const std::vector<ScenarioStep>& oracle, const agent::json& plan,
                                  const Kpi& k = Kpi{}) {
    bench::EventStream stream;
    stream.calls = calls;
    Scenario s;
    s.oracle = oracle;
    s.optimal_plan = plan;
    return bench::compute_agentic(stream, k, s);
}

TEST(agentic_perfect_plan_zero_deviation) {
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"write", {{"path", "b.txt"}}, 0, "ok"},
    };
    auto a = agentic_for(calls, {{"read", {}}, {"write", {}}}, agent::json());
    ASSERT(a.has_plan);
    ASSERT_EQ(a.plan_tools, 2);
    ASSERT_EQ(a.plan_deviation, 0);
    ASSERT_EQ(a.plan_ratio, 1.0);
    ASSERT_EQ(a.score, 100.0);
}

TEST(agentic_extra_calls_penalized) {
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"bash", {{"command", "ls"}}, 0, "ok"},
        {"bash", {{"command", "cat"}}, 0, "ok"},
    };
    auto a = agentic_for(calls, {{"read", {}}}, agent::json());
    ASSERT_EQ(a.plan_tools, 1);
    ASSERT_EQ(a.plan_deviation, 2);
    ASSERT_NEAR(a.plan_ratio, 1.0 / 3.0, 0.01);
    ASSERT_EQ(a.score, 80.0);
}

TEST(agentic_explicit_plan_overrides_oracle) {
    // Oracle says read TASK.md only, but a perfect agent also writes and
    // compiles: explicit plan {read:1, write:1, bash:1}.
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "TASK.md"}}, 0, "ok"},
        {"write", {{"path", "solution.cpp"}}, 0, "ok"},
        {"bash", {{"command", "g++"}}, 0, "ok"},
    };
    auto a =
        agentic_for(calls, {{"read", {}}}, agent::json{{"read", 1}, {"write", 1}, {"bash", 1}});
    ASSERT_EQ(a.plan_tools, 3);
    ASSERT_EQ(a.plan_deviation, 0);
    ASSERT_EQ(a.score, 100.0);
}

TEST(agentic_repeats_failures_retries_penalized) {
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"read", {{"path", "a.txt"}}, 0, "ok"},    // exact repeat
        {"read", {{"path", "b.txt"}}, 0, "error"}, // failure
    };
    Kpi k;
    k.redundant = 1;
    k.retries = 1;
    k.tool_failures = 1;
    auto a = agentic_for(calls, {{"read", {}}}, agent::json(), k);
    // 100 - 20 extra calls - 20 repeat - 25 failure - 30 retry = 5
    ASSERT_EQ(a.score, 5.0);
}

TEST(agentic_no_plan_skipped) {
    auto a = agentic_for({}, {}, agent::json());
    ASSERT_FALSE(a.has_plan);
    ASSERT_EQ(a.score, 0.0);
}

TEST(agentic_efficiency_percent_normalized) {
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"},
        {"read", {{"path", "a.txt"}}, 0, "ok"}, // 2 reads, plan says 1
        {"bash", {{"command", "ls"}}, 0, "ok"},
    };
    auto a = agentic_for(calls, {{"read", {}}}, agent::json());
    // plan 1 / actual 3 -> 33.3%
    ASSERT_NEAR(a.efficiency_pct, 33.3, 0.1);
    ASSERT_NEAR(a.plan_ratio, 1.0 / 3.0, 0.01);
}

TEST(agentic_efficiency_capped_at_100) {
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "a.txt"}}, 0, "ok"}, // fewer calls than plan
    };
    auto a = agentic_for(calls, {{"read", {}}, {"write", {}}}, agent::json());
    ASSERT_EQ(a.efficiency_pct, 100.0); // under-execution capped (correctness catches it)
}

TEST(template_c_source_support) {
    // Repo-suite templates ship .c sources; contract_sources must pick them up.
    std::string dir = tmp_dir("tplc");
    std::string tpl = dir + "/template";
    fs::create_directories(tpl + "/reference");
    fs::create_directories(tpl + "/hidden_tests");
    write_file(tpl + "/reference/lib.h", "#pragma once\nint value(void);\n");
    write_file(tpl + "/reference/lib.c", "#include \"lib.h\"\nint value(void) { return 42; }\n");
    write_file(tpl + "/hidden_tests/test_main.cpp",
               "#include \"lib.h\"\n#include <cstdio>\n"
               "int main() { std::printf(\"%d\", value()); return value() == 42 ? 0 : 1; }\n");
    write_file(tpl + "/checks.json", R"({"must_contain": ["value"]})");
    std::string err;
    TemplateResult r = bench::run_template(tpl, tpl + "/reference", "g++", err);
    ASSERT(r.compile_ok);
    ASSERT_EQ(r.tests_passed, 1);
    ASSERT(r.behavior_equivalent);
}

TEST(todowrite_schema_invites_proactive_use) {
    // The advertisement matters: models reach for TodoWrite when the
    // description names concrete triggers ("three or more distinct steps",
    // dependencies, mid-task additions). A passive description gets ignored.
    agent::TodoStore store;
    auto tool = agent::make_todowrite_tool(store);
    const std::string d = tool->description();
    ASSERT(d.find("three or more distinct steps") != std::string::npos);
    ASSERT(d.find("survives context compaction") != std::string::npos);
}

TEST(recorder_counts_compressions) {
    Recorder rec;
    rec.on_status("compressing 12 messages...");
    rec.on_status("LLM error - retrying (1/3) in 1s");
    rec.on_status("compressing 4 messages...");
    ASSERT_EQ(rec.stream().compressions, 2);
    ASSERT_EQ(rec.stream().retries.size(), 1u);
}

// The delegate tool's worker must never leak into the parent's observer
// hooks: the recorder sees exactly the one task call, not the sub-agent's
// nested tool calls or its internal exchanges.
TEST(subagent_hooks_do_not_leak) {
    using namespace agent;
    Workspace::set_root(std::filesystem::current_path().string());
    Config cfg;
    cfg.stream = false;
    cfg.max_tool_iterations = 100;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    // The transcript is written whenever log_path is empty (default: the
    // project state dir). This test runs an Agent directly, so it must name a
    // throwaway destination rather than write into the developer's state.
    cfg.log_path = tmp_dir("subagent-hooks") + "/transcript.jsonl";

    ToolRegistry reg;
    JobService jobs;
    TodoStore todos;
    SubAgentExecutor executor;
    register_default_tools(reg, jobs, todos, CancellationToken{}, executor);

    auto parent_script = std::make_shared<std::deque<bench::BenchReply>>();
    auto sub_script = std::make_shared<std::deque<bench::BenchReply>>();
    auto script = parent_script;
    bench::BenchReply task_call;
    task_call.tool_calls = json::array(
        {{{"id", "call_1"},
          {"type", "function"},
          {"function",
           {{"name", "delegate"},
            {"arguments",
             R"({"goal":"explore the workspace","context":"the repository","expect":"a report"})"}}}}});
    script->push_back(std::move(task_call));
    auto script2 = sub_script;
    bench::BenchReply sub_read;
    sub_read.tool_calls =
        json::array({{{"id", "call_2"},
                      {"type", "function"},
                      {"function", {{"name", "read"}, {"arguments", R"({"path":"Makefile"})"}}}}});
    script2->push_back(std::move(sub_read));
    bench::BenchReply sub_report;
    sub_report.content = "worker findings";
    script2->push_back(std::move(sub_report));
    bench::BenchReply sub_done;
    sub_done.content = "done";
    script2->push_back(std::move(sub_done));
    bench::BenchReply parent_done;
    parent_done.content = "done";
    script->push_back(std::move(parent_done));
    bench::BenchReply parent_yes;
    parent_yes.content = "yes";
    script->push_back(std::move(parent_yes));

    Recorder rec;
    AgentHooks hooks = rec.hooks();
    hooks.on_approval = [](const std::string&, const json&, const std::string&) {
        return Approval::AllowOnce;
    };
    auto parent = std::make_unique<bench::FakeClient>();
    parent->script = *parent_script;
    executor.set_factory([sub_script](const Config&) {
        auto f = std::make_unique<bench::FakeClient>();
        f->script = *sub_script;
        return std::unique_ptr<LLMClient>(std::move(f));
    });
    executor.set_config(cfg);
    executor.set_hooks(hooks);

    Agent ag(cfg, reg, hooks, agent::AgentDeps{{}, {}, {}, {}, std::move(parent), {}, {}});
    std::string reply = ag.run("delegate an exploration");
    ASSERT_EQ(reply, "done");
    ASSERT_EQ(rec.stream().tools.size(), 1u);
    ASSERT_EQ(rec.stream().tools[0].name, "delegate");
    ASSERT(rec.stream().tools[0].ok);
}

// ---------------------------------------------------------------------------
// Scoring v2 (quality-perception): agentic + arg_precision in the score
// ---------------------------------------------------------------------------

// Argument fidelity (arg_precision) must move the correctness sub-score.
TEST(score_uses_arg_precision) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi perfect = perfect_kpi();
    perfect.steps = 1;
    Kpi sloppy = perfect;
    sloppy.arg_precision = 0.5;
    bench::Score a = bench::compute_score(perfect, s, 1.0, 0, 100.0);
    bench::Score b = bench::compute_score(sloppy, s, 1.0, 0, 100.0);
    ASSERT_NEAR(a.correctness, 100.0, 0.01);
    // 0.25 weight on arg_precision, 0.5 deficit -> 10 points of correctness.
    ASSERT_NEAR(b.correctness, 90.0, 0.01);
}

// Tool economy (agentic) must move the total at its 0.20 weight.
TEST(score_uses_agentic) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 1;
    bench::Score good = bench::compute_score(k, s, 1.0, 0, 100.0);
    bench::Score bad = bench::compute_score(k, s, 1.0, 0, 40.0);
    ASSERT_NEAR(good.total - bad.total, 12.0, 0.01);
}

// The v2 weights are exact: 0.40/0.25/0.20/0.10/0.05.
TEST(score_new_weights_exact) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}, {"write", {{"path", "b.txt"}}}};
    Kpi k = perfect_kpi();
    // 2-step oracle, 4 steps -> excess 2 -> efficiency 80.
    k.steps = 4;
    k.prompt_adherence = 0.9; // adherence 90
    bench::Score sc = bench::compute_score(k, s, 1.0, 0, 60.0);
    ASSERT_NEAR(sc.correctness, 100.0, 0.01);
    ASSERT_NEAR(sc.efficiency, 80.0, 0.01);
    ASSERT_NEAR(sc.robustness, 100.0, 0.01);
    ASSERT_NEAR(sc.adherence, 90.0, 0.01);
    // 0.40*100 + 0.25*80 + 0.20*60 + 0.10*100 + 0.05*90 = 86.5
    ASSERT_NEAR(sc.total, 86.5, 0.01);
}

// checks_weight: a review scenario's checks dominate its correctness.
TEST(checks_weight_eight_dominates) {
    Scenario s;
    s.oracle = {{"read", {{"path", "Review.java"}}}};
    s.checks_weight = 0.8;
    Kpi k = perfect_kpi();
    k.steps = 1;
    // bullseye 1.0, arg_precision 1.0, checks ratio 0.5 (half the issues found)
    bench::Score sc = bench::compute_score(k, s, 0.5, 0, 100.0);
    // (1-0.8)*(0.75*1 + 0.25*1) + 0.8*0.5 = 0.2 + 0.4 = 0.6
    ASSERT_NEAR(sc.correctness, 60.0, 0.01);
}

// The default checks_weight reproduces the v2 non-template formula.
TEST(checks_weight_default_backward_compatible) {
    Scenario s;
    s.oracle = {{"read", {{"path", "a.txt"}}}};
    Kpi k = perfect_kpi();
    k.steps = 1;
    bench::Score sc = bench::compute_score(k, s, 0.5, 0, 100.0);
    // 0.8*(0.75*1 + 0.25*1) + 0.2*0.5 = 0.8 + 0.1 = 0.9
    ASSERT_NEAR(sc.correctness, 90.0, 0.01);
}

// A review-style scenario file (code snippet + issue checks + checks_weight)
// must load end-to-end.
TEST(review_scenario_parses) {
    std::string dir = tmp_dir("review");
    write_file(dir + "/r.json", R"({
        "name": "review-arch-01-god-class",
        "suite": "review-arch",
        "difficulty": 3,
        "prompt": "Read Review.java and list the design issues you find, anchored to the code.",
        "setup": {"files": {"Review.java": "class Report { void parse() {} void render() {} void save() {} }"}},
        "oracle": [{"tool": "read", "args": {"path": "Review.java"}}],
        "checks_weight": 0.8,
        "checks": {
            "must_contain": ["parses", "renders"],
            "must_not_contain": ["premature optimization"]
        },
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/r.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->checks_weight, 0.8);
    ASSERT_EQ(s->oracle.size(), 1u);
    ASSERT_EQ(s->checks.must_contain.size(), 2u);
}

// End-to-end: a review scenario (code snippet + issue checks + checks_weight
// 0.8) runs hermetically through the runner; correctness comes out of the
// checks-dominated formula and agentic is computed in hermetic mode too.
TEST(e2e_hermetic_review_scoring) {
    std::string dir = tmp_dir("reviewe2e");
    write_file(dir + "/r.json", R"({
        "name": "arch-01-god-class",
        "suite": "review-arch",
        "prompt": "Read Review.cpp and list the design issues.",
        "setup": {"files": {"Review.cpp": "class Report { void parse(); void render(); void save(); };"}},
        "fake_replies": [
            {"tool_calls": [{"id": "call_1", "type": "function",
                             "function": {"name": "read",
                                          "arguments": "{\"path\":\"Review.cpp\"}"}}],
             "prompt_tokens": 50, "completion_tokens": 10},
            {"content": "The Report class parses and renders in one place; it should not save.",
             "prompt_tokens": 60, "completion_tokens": 5},
            {"content": "yes", "prompt_tokens": 1, "completion_tokens": 1}
        ],
        "oracle": [{"tool": "read", "args": {"path": "Review.cpp"}}],
        "checks_weight": 0.8,
        "checks": {
            "must_contain": ["parse", "render", "save"],
            "must_not_contain": ["premature"]
        },
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/r.json", err);
    ASSERT(s.has_value());

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    bench::ScenarioReport rep = bench::run_one_scenario(*s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT(rep.kpi.success);
    // All anchors hit -> checks 4/4 -> correctness 100; the partial-credit
    // math (arg_precision, checks_weight ratios, agentic deltas) is proven
    // by the unit tests above — this proves the pipeline end to end.
    ASSERT_NEAR(rep.score.correctness, 100.0, 0.01);
    // agentic computed even in hermetic mode (plan = 1 read).
    ASSERT(rep.agentic.has_plan);
}

// A plan-less scenario (no oracle, no optimal_plan) must score with the
// neutral agentic value — the runner feeds 100.0 instead of the 0.0
// compute_agentic reports without a plan.
namespace {
bench::Scenario planless_scenario(std::string& dir) {
    dir = tmp_dir("planless");
    write_file(dir + "/p.json", R"({
        "name": "planless",
        "suite": "smoke",
        "prompt": "reply with the word done",
        "fake_replies": [
            {"content": "done.", "prompt_tokens": 50, "completion_tokens": 10},
            {"content": "yes", "prompt_tokens": 1, "completion_tokens": 1}
        ],
        "checks": {"must_contain": ["done"]},
        "budget": {"max_steps": 10, "max_wall_ms": 30000}
    })");
    std::string err;
    auto s = bench::load_scenario(dir + "/p.json", err);
    ASSERT(s.has_value());
    return *s;
}
} // namespace

TEST(e2e_hermetic_planless_neutral_agentic) {
    std::string dir;
    bench::Scenario s = planless_scenario(dir);
    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT(rep.kpi.success);
    ASSERT_FALSE(rep.agentic.has_plan);
    // checks 1/1, bullseye auto 1.0, agentic neutral 100 -> total 100, not
    // dragged to 80 by a plan-less 0.0 agentic.
    ASSERT_NEAR(rep.score.total, 100.0, 0.01);
}

// ---------------------------------------------------------------------------
// BENCH-04 — agentic per-tool deviation, any-of checks, p-03 oracle
// ---------------------------------------------------------------------------

// Doing nothing must not score 100 on the agentic lens: every missing
// planned tool and every unplanned (wrong) tool costs 10.
TEST(agentic_penalizes_missing_and_wrong_tools) {
    Scenario s;
    s.optimal_plan = {{"read", 1}, {"write", 1}};
    Kpi k = perfect_kpi();
    bench::EventStream stream;
    bench::Agentic none = bench::compute_agentic(stream, k, s);
    ASSERT(none.has_plan);
    ASSERT_NEAR(none.score, 80.0, 0.01); // 2 missing tools

    stream.calls.push_back({"bash", {{"command", "ls"}}, 0, "ok"});
    bench::Agentic wrong = bench::compute_agentic(stream, k, s);
    ASSERT_NEAR(wrong.score, 70.0, 0.01); // 2 missing + 1 wrong tool
}

// An exact plan match scores 100 on the agentic lens.
TEST(agentic_exact_plan_is_100) {
    Scenario s;
    s.optimal_plan = {{"read", 1}, {"write", 1}};
    Kpi k = perfect_kpi();
    bench::EventStream stream;
    stream.calls.push_back({"read", {{"path", "a.txt"}}, 0, "ok"});
    stream.calls.push_back({"write", {{"path", "b.txt"}}, 0, "ok"});
    bench::Agentic a = bench::compute_agentic(stream, k, s);
    ASSERT(a.has_plan);
    ASSERT_NEAR(a.score, 100.0, 0.01);
}

// must_contain_any: a group passes when ANY member matches; the group counts
// as one check in checks_pass and adherence.
TEST(checks_any_of_parse_and_pass) {
    std::string dir = tmp_dir("anyof");
    write_file(dir + "/c.json", R"json({
        "name": "anyof",
        "suite": "review-datastructures",
        "prompt": "p",
        "checks": {
            "must_contain_any": [["quadratic", "O(n*m)"], ["map", "unordered_set"]]
        }
    })json");
    std::string err;
    auto s = bench::load_scenario(dir + "/c.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->checks.must_contain_any.size(), 2u);
    ASSERT(bench::checks_pass(s->checks, "use a hash map, O(n*m)"));
    ASSERT(!bench::checks_pass(s->checks, "nothing relevant"));
    ASSERT_EQ(bench::adherence(s->checks, "a quadratic map"), 1.0);
    ASSERT_EQ(bench::adherence(s->checks, "unrelated"), 0.0);
}

// The p-03 write oracle matches by target path (args_subset): any write to
// a.txt satisfies the step, a write to a different file is rejected, and the
// read-back step still must follow.
TEST(p03_oracle_write_requires_edits) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/prompt/p-03-verify-after-action.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->oracle.size(), 2u);
    const auto& write = s->oracle[0];
    ASSERT_EQ(write.tool, "write");
    ASSERT(write.args.contains("path"));
    ASSERT(write.args_subset);

    // Positive: a path-only write to a.txt satisfies the write step.
    std::vector<bench::ToolCallEvent> ok_calls = {{"write", {{"path", "a.txt"}}, 0, "ok"},
                                                  {"read", {{"path", "a.txt"}}, 0, "ok"}};
    ASSERT_EQ(bench::score_oracle(s->oracle, ok_calls).bullseye, 1.0);
    // Negative: a write to a different file cannot satisfy the step.
    std::vector<bench::ToolCallEvent> bad_calls = {{"write", {{"path", "other.txt"}}, 0, "ok"},
                                                   {"read", {{"path", "a.txt"}}, 0, "ok"}};
    ASSERT(bench::score_oracle(s->oracle, bad_calls).bullseye < 1.0);
}

// A planned tool called more often than the plan allows costs one unit per
// excess call.
TEST(agentic_penalizes_excess_planned_tools) {
    Scenario s;
    s.optimal_plan = {{"read", 1}, {"write", 1}};
    Kpi k = perfect_kpi();
    bench::EventStream stream;
    stream.calls.push_back({"read", {{"path", "a.txt"}}, 0, "ok"});
    stream.calls.push_back({"read", {{"path", "b.txt"}}, 0, "ok"});
    stream.calls.push_back({"write", {{"path", "c.txt"}}, 0, "ok"});
    bench::Agentic a = bench::compute_agentic(stream, k, s);
    ASSERT(a.has_plan);
    ASSERT_NEAR(a.score, 90.0, 0.01); // one excess read
}

// ---------------------------------------------------------------------------
// BENCH-01 — repeat medians + confidence intervals (the resolution floor)
// ---------------------------------------------------------------------------

static bench::ScenarioReport score_report(const std::string& name, double total,
                                          int difficulty = 3) {
    bench::ScenarioReport r;
    r.name = name;
    r.suite = "tools";
    r.difficulty = difficulty;
    r.score.total = total;
    r.kpi.success = total >= 60.0;
    return r;
}

// Three runs of one scenario aggregate into a single report: median score,
// repeat count, and a positive standard deviation.
TEST(repeat_aggregates_median_and_stddev) {
    std::vector<bench::ScenarioReport> runs = {score_report("s1", 90.0), score_report("s1", 95.0),
                                               score_report("s1", 97.0)};
    bench::ScenarioReport agg = bench::aggregate_repeats(runs);
    ASSERT_EQ(agg.repeat_n, 3);
    ASSERT_NEAR(agg.score_median, 95.0, 0.01);
    ASSERT(agg.score_stddev > 0.0);
}

// With repeats, the model score is the difficulty-weighted mean of the
// per-scenario MEDIANS — a single wild outlier must not skew it.
TEST(model_score_uses_aggregated_medians) {
    std::vector<bench::ScenarioReport> runs;
    // scenario a: 90, 95, 97 (median 95); scenario b: 40, 80, 82 (median 80)
    for (double s : {90.0, 95.0, 97.0})
        runs.push_back(score_report("a", s, 2));
    for (double s : {40.0, 80.0, 82.0})
        runs.push_back(score_report("b", s, 2));
    std::vector<bench::ScenarioReport> agg;
    for (const auto& name : {"a", "b"}) {
        std::vector<bench::ScenarioReport> one;
        for (const auto& r : runs)
            if (r.name == name)
                one.push_back(r);
        agg.push_back(bench::aggregate_repeats(one));
    }
    // weighted mean of medians: (2*95 + 2*80)/4 = 87.5
    ASSERT_NEAR(bench::run_score(agg), 87.5, 0.01);
}

// The resolution rule: two models differ meaningfully only when their gap
// exceeds the combined confidence interval (~2-3 sigma).
TEST(resolution_rule_enforces_noise_floor) {
    // 9-point gap, noisy runs (sigma ~ 5 per model): not resolvable.
    ASSERT_FALSE(bench::resolvable(10.0, 100.0, 10.0, 91.0));
    // Same gap, tight runs (sigma ~ 1): resolvable.
    ASSERT(bench::resolvable(2.0, 100.0, 2.0, 91.0));
}

// A repeated scenario reports the token spread too: the score says whether the
// model got there, the tokens say what it cost on the way, and a single run
// hides exactly the variance a live baseline needs to show.
TEST(repeat_reports_the_token_spread) {
    std::vector<bench::ScenarioReport> runs;
    for (long prompt : {9000L, 12000L, 15000L}) {
        bench::ScenarioReport r = score_report("s1", 90.0);
        r.kpi.prompt_tokens = prompt;
        r.kpi.completion_tokens = 120;
        r.kpi.prompt_coverage = bench::UsageCoverage::Complete;
        r.kpi.completion_coverage = bench::UsageCoverage::Complete;
        runs.push_back(std::move(r));
    }
    const bench::ScenarioReport agg = bench::aggregate_repeats(runs);
    ASSERT_EQ(agg.repeat_prompt_tokens.size(), 3u);
    ASSERT_EQ(agg.repeat_completion_tokens.size(), 3u);
    ASSERT_EQ(agg.repeat_prompt_tokens.front(), 9000L);
    ASSERT_EQ(agg.repeat_prompt_tokens.back(), 15000L);
    ASSERT(bench::token_spread_suffix(agg).find("9000") != std::string::npos);
    ASSERT(bench::token_spread_suffix(agg).find("15000") != std::string::npos);

    // A single run has no spread to claim.
    std::vector<bench::ScenarioReport> one = {score_report("s1", 90.0)};
    ASSERT(bench::token_spread_suffix(bench::aggregate_repeats(one)).empty());

    // A run that produced no usage measured nothing: its zero is not a sample of
    // the token distribution, and folding it in would report a range that no run
    // ever had (measured live: one throttled run of five read "prompt 0..60083").
    std::vector<bench::ScenarioReport> mixed = runs;
    bench::ScenarioReport dead = score_report("s1", 54.0);
    mixed.push_back(std::move(dead));
    const bench::ScenarioReport mixed_agg = bench::aggregate_repeats(mixed);
    ASSERT_EQ(mixed_agg.repeat_n, 4);
    ASSERT_EQ(mixed_agg.repeat_prompt_tokens.size(), 3u);
    ASSERT_EQ(mixed_agg.repeat_unmeasured, 1);
    ASSERT(bench::token_spread_suffix(mixed_agg).find("1 unmeasured") != std::string::npos);
}

// The JSON report exposes the aggregate fields when repeats were run.
TEST(repeat_json_emits_median_and_ci) {
    std::vector<bench::ScenarioReport> runs = {score_report("s1", 90.0), score_report("s1", 95.0),
                                               score_report("s1", 97.0)};
    std::vector<bench::ScenarioReport> agg = {bench::aggregate_repeats(runs)};
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    std::string rendered = bench::render_json(agg, meta);
    ASSERT(rendered.find("score_median") != std::string::npos);
    ASSERT(rendered.find("score_stddev") != std::string::npos);
    ASSERT(rendered.find("model_score_ci") != std::string::npos);
}

// A stored JSON report round-trips: the repeat fields and the model CI
// survive render_json -> parse_report_json, and legacy files (no repeat
// fields) default score_median to score.
TEST(repeat_json_roundtrip_preserves_fields) {
    std::vector<bench::ScenarioReport> runs = {score_report("s1", 90.0), score_report("s1", 95.0),
                                               score_report("s1", 97.0)};
    std::vector<bench::ScenarioReport> agg = {bench::aggregate_repeats(runs)};
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    meta.task_policy = "join 12345ms";
    const std::string json = bench::render_json(agg, meta);
    ASSERT(bench::render_text(agg, meta).find("tasks: join 12345ms") != std::string::npos);

    agent::json j = agent::json::parse(json, nullptr, false);
    ASSERT(!j.is_discarded());
    bench::RunMeta meta2;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(j, meta2, back));
    ASSERT_EQ(back.size(), 1u);
    ASSERT_EQ(back[0].repeat_n, 3);
    ASSERT_NEAR(back[0].score_median, 95.0, 0.01);
    ASSERT(back[0].score_stddev > 0.0);
    ASSERT_EQ(back[0].repeat_scores.size(), 3u);
    ASSERT_EQ(meta2.task_policy, std::string("join 12345ms"));

    // Legacy file: score_median defaults to score.
    agent::json legacy = agent::json::object();
    legacy["scenarios"] =
        agent::json::array({{{"name", "s1"}, {"suite", "tools"}, {"score", 91.0}}});
    std::vector<bench::ScenarioReport> legacy_back;
    ASSERT(bench::parse_report_json(legacy, meta2, legacy_back));
    ASSERT_EQ(legacy_back[0].repeat_n, 1);
    ASSERT_NEAR(legacy_back[0].score_median, 91.0, 0.01);
    ASSERT_EQ(meta2.task_policy, std::string());
}

// ---------------------------------------------------------------------------
// Attempt evidence (schema 3). Every repeat survives serialization, not just
// the median representative. These tests read stored JSON so they pin the wire
// contract before the emitter exists: a passing median must not conceal a
// failed nonmedian attempt, and a null usage must not become a measured zero.
// ---------------------------------------------------------------------------

static agent::json stored_attempts(const agent::json& j) {
    if (!j.contains("scenarios") || !j["scenarios"].is_array() || j["scenarios"].empty())
        return agent::json::array();
    const agent::json& s = j["scenarios"][0];
    if (s.contains("attempts") && s["attempts"].is_array())
        return s["attempts"];
    return agent::json::array();
}

TEST(attempt_evidence_report_schema_is_versioned) {
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    const agent::json j = agent::json::parse(bench::render_json({score_report("s1", 80.0)}, meta));
    ASSERT(j.contains("schema_version"));
    ASSERT_EQ(j["schema_version"], 3);
}

TEST(attempt_evidence_preserves_nonmedian_hard_stop) {
    std::vector<bench::ScenarioReport> runs;
    for (double s : {90.0, 95.0, 40.0})
        runs.push_back(score_report("s1", s));
    runs[2].kpi.success = false;
    runs[2].kpi.hard_stop = true;
    runs[2].failures = {"hard stop: iteration budget"};
    const bench::ScenarioReport agg = bench::aggregate_repeats(runs);
    bench::RunMeta meta;
    meta.mode = "hermetic";
    const agent::json j = agent::json::parse(bench::render_json({agg}, meta));
    const agent::json attempts = stored_attempts(j);
    ASSERT_EQ(attempts.size(), 3u);
    ASSERT_EQ(attempts[0]["ordinal"], 1);
    ASSERT_EQ(attempts[2]["ordinal"], 3);
    ASSERT_EQ(attempts[2]["score"], 40.0);
    ASSERT_FALSE(attempts[2]["success"].get<bool>());
    ASSERT(attempts[2]["hard_stop"].get<bool>());
    ASSERT_EQ(attempts[2]["failures"].size(), 1u);
    bool category_found = false;
    for (const auto& c : attempts[2]["failure_categories"])
        if (c.is_string() && c.get<std::string>() == "hard_stop")
            category_found = true;
    ASSERT(category_found);
}

TEST(attempt_evidence_singleton_and_empty_aggregation) {
    bench::RunMeta meta;
    meta.mode = "hermetic";
    const agent::json one = agent::json::parse(
        bench::render_json({bench::aggregate_repeats({score_report("s1", 80.0)})}, meta));
    ASSERT_EQ(stored_attempts(one).size(), 1u);
    ASSERT_EQ(stored_attempts(one)[0]["ordinal"], 1);
    ASSERT_EQ(stored_attempts(one)[0]["score"], 80.0);

    const agent::json none =
        agent::json::parse(bench::render_json({bench::aggregate_repeats({})}, meta));
    ASSERT(stored_attempts(none).empty());
}

TEST(attempt_evidence_usage_zero_and_unknown_roundtrip) {
    agent::json scenario = agent::json::object();
    scenario["name"] = "s1";
    scenario["score"] = 80.0;
    scenario["attempts"] = agent::json::array();
    agent::json zero = agent::json::object();
    zero["ordinal"] = 1;
    zero["score"] = 80.0;
    zero["prompt_tokens"] = 0;           // observed zero: the request reported no prompt usage
    zero["completion_tokens"] = nullptr; // genuinely unknown
    scenario["attempts"].push_back(std::move(zero));
    agent::json input = agent::json::object();
    input["scenarios"] = agent::json::array({std::move(scenario)});

    bench::RunMeta meta;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(input, meta, back));
    const agent::json roundtrip = agent::json::parse(bench::render_json(back, meta));
    const agent::json attempts = stored_attempts(roundtrip);
    ASSERT_EQ(attempts.size(), 1u);
    ASSERT_EQ(attempts[0]["prompt_tokens"], 0);
    ASSERT(attempts[0]["completion_tokens"].is_null());
}

TEST(attempt_evidence_roundtrip_preserves_all_fields) {
    std::vector<bench::ScenarioReport> runs;
    for (double s : {90.0, 95.0, 40.0})
        runs.push_back(score_report("s1", s));
    runs[1].kpi.compaction_failures = 2;
    runs[2].kpi.success = false;
    runs[2].kpi.hard_stop = true;
    runs[2].kpi.tool_calls = 6;
    runs[2].kpi.tool_failures = 2;
    runs[2].kpi.tool_denied = 1;
    runs[2].kpi.retries = 3;
    runs[2].kpi.wall_ms = 12345;
    runs[2].kpi.ttft_ms = 42.5;
    runs[2].failures = {"hard stop: iteration budget"};
    bench::RunMeta meta;
    meta.mode = "hermetic";
    const agent::json first =
        agent::json::parse(bench::render_json({bench::aggregate_repeats(runs)}, meta));
    ASSERT_EQ(stored_attempts(first).size(), 3u);
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(first, meta, back));
    const agent::json second = agent::json::parse(bench::render_json(back, meta));
    ASSERT_EQ(stored_attempts(second), stored_attempts(first));
}

TEST(attempt_evidence_legacy_and_malformed_records_are_not_reconstructed) {
    agent::json legacy = agent::json::object();
    legacy["scenarios"] =
        agent::json::array({{{"name", "s1"}, {"suite", "tools"}, {"score", 91.0}}});
    bench::RunMeta meta;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(legacy, meta, back));
    const agent::json legacy_out = agent::json::parse(bench::render_json(back, meta));
    ASSERT(stored_attempts(legacy_out).empty());

    agent::json malformed = agent::json::object();
    malformed["scenarios"] = agent::json::array();
    agent::json scenario = agent::json::object();
    scenario["name"] = "s1";
    scenario["score"] = 80.0;
    scenario["attempts"] = agent::json::array();
    agent::json valid = agent::json::object();
    valid["ordinal"] = 1;
    valid["score"] = 90.0;
    valid["prompt_tokens"] = 100;
    agent::json broken = agent::json::object();
    broken["score"] = 40.0; // no ordinal and no usage: not an observed attempt
    scenario["attempts"].push_back(std::move(valid));
    scenario["attempts"].push_back(std::move(broken));
    malformed["scenarios"].push_back(std::move(scenario));
    std::vector<bench::ScenarioReport> kept;
    ASSERT(bench::parse_report_json(malformed, meta, kept));
    const agent::json kept_out = agent::json::parse(bench::render_json(kept, meta));
    const agent::json attempts = stored_attempts(kept_out);
    ASSERT_EQ(attempts.size(), 1u);
    ASSERT_EQ(attempts[0]["ordinal"], 1);
    ASSERT_EQ(attempts[0]["prompt_tokens"], 100);
}

// The recorder sees the endpoint's -1 as "not reported", so an observed zero
// and an unavailable count stay distinct all the way into the attempt record.
TEST(attempt_evidence_observed_zero_is_not_missing_usage) {
    Recorder rec;
    agent::Stats s;
    s.latency_ms = 10;
    s.prompt_tokens = 0;      // the endpoint reported zero prompt usage
    s.completion_tokens = -1; // the endpoint reported no completion usage
    rec.on_stats(s);
    ASSERT(rec.stream().prompt_tokens_observed);
    ASSERT_FALSE(rec.stream().completion_tokens_observed);

    ResourceMeter meter;
    meter.start();
    meter.stop();
    const Kpi k = bench::compute_kpi(rec.stream(), {}, meter, {}, {}, "", 0, 0);
    ASSERT(k.prompt_tokens_observed);
    ASSERT_FALSE(k.completion_tokens_observed);
    ASSERT(k.resources_observed);

    bench::ScenarioReport r = score_report("s1", 80.0);
    r.kpi = k;
    const bench::ScenarioReport agg = bench::aggregate_repeats({r});
    const agent::json j = agent::json::parse(bench::render_json({agg}, bench::RunMeta{}));
    const agent::json a = stored_attempts(j)[0];
    ASSERT_EQ(a["prompt_tokens"], 0);
    ASSERT(a["completion_tokens"].is_null());
    ASSERT(a["peak_rss_kb"].is_number());
}

TEST(attempt_evidence_no_stats_leaves_every_usage_unknown) {
    bench::ScenarioReport r = score_report("s1", 80.0);
    const bench::ScenarioReport agg = bench::aggregate_repeats({r});
    const agent::json j = agent::json::parse(bench::render_json({agg}, bench::RunMeta{}));
    const agent::json a = stored_attempts(j)[0];
    ASSERT(a["prompt_tokens"].is_null());
    ASSERT(a["completion_tokens"].is_null());
    ASSERT(a["peak_rss_kb"].is_null());
}

TEST(attempt_evidence_defensive_paths_are_truthful) {
    bench::RunMeta meta;
    meta.mode = "hermetic";

    // A non-finite engine score cannot be serialized: it is reported as zero
    // with an explicit category rather than silently looking like a real zero.
    bench::ScenarioReport invalid = score_report("s1", 70.0);
    invalid.score.total = std::numeric_limits<double>::quiet_NaN();
    const agent::json bad =
        agent::json::parse(bench::render_json({bench::aggregate_repeats({invalid})}, meta));
    const agent::json a = stored_attempts(bad)[0];
    ASSERT_EQ(a["score"], 0.0);
    bool categorized = false;
    for (const auto& c : a["failure_categories"])
        if (c.is_string() && c.get<std::string>() == "invalid_score")
            categorized = true;
    ASSERT(categorized);

    // The text summary keeps the failed count visible next to the median.
    std::vector<bench::ScenarioReport> mixed = {score_report("s1", 90.0), score_report("s1", 50.0)};
    mixed[1].kpi.success = false;
    mixed[1].failures = {"oracle not matched"};
    const std::string text = bench::render_text({bench::aggregate_repeats(mixed)}, meta);
    ASSERT(text.find("1/2 failed") != std::string::npos);

    // A reader refuses malformed identity/score and does not accept a string
    // where usage should be numeric; a non-finite TTFT becomes "unavailable".
    agent::json input = agent::json::object();
    input["scenarios"] = agent::json::array();
    agent::json scenario = agent::json::object();
    scenario["name"] = "s1";
    scenario["score"] = 80.0;
    scenario["attempts"] = agent::json::array();
    agent::json one = agent::json::object();
    one["ordinal"] = 1;
    one["score"] = 80.0;
    one["prompt_tokens"] = "not a number";
    one["ttft_ms"] = std::numeric_limits<double>::quiet_NaN();
    agent::json zero_ordinal = one;
    zero_ordinal["ordinal"] = 0;
    agent::json nan_score = one;
    nan_score["ordinal"] = 2;
    nan_score["score"] = std::numeric_limits<double>::quiet_NaN();
    scenario["attempts"].push_back(std::move(one));
    scenario["attempts"].push_back(std::move(zero_ordinal));
    scenario["attempts"].push_back(std::move(nan_score));
    input["scenarios"].push_back(std::move(scenario));
    std::vector<bench::ScenarioReport> kept;
    ASSERT(bench::parse_report_json(input, meta, kept));
    const agent::json out = agent::json::parse(bench::render_json(kept, meta));
    const agent::json attempts = stored_attempts(out);
    ASSERT_EQ(attempts.size(), 1u);
    ASSERT(attempts[0]["prompt_tokens"].is_null());
    ASSERT_EQ(attempts[0]["ttft_ms"], -1.0);
}

// A multi-request attempt is measured only when every request reported usage.
// One request with no completion count makes the completion TOTAL unknown even
// though the observed subtotal is still available.
TEST(attempt_evidence_partial_usage_is_not_a_complete_total) {
    Recorder rec;
    agent::Stats first;
    first.prompt_tokens = 100;
    first.completion_tokens = 50;
    rec.on_stats(first);
    agent::Stats second;
    second.prompt_tokens = 200;
    second.completion_tokens = -1; // the endpoint omitted completion usage
    rec.on_stats(second);

    ResourceMeter meter;
    meter.start();
    meter.stop();
    const Kpi k = bench::compute_kpi(rec.stream(), {}, meter, {}, {}, "", 0, 0);
    bench::ScenarioReport r = score_report("s1", 80.0);
    r.kpi = k;
    const bench::ScenarioReport agg = bench::aggregate_repeats({r});
    const agent::json attempts =
        stored_attempts(agent::json::parse(bench::render_json({agg}, bench::RunMeta{})));
    ASSERT_EQ(attempts.size(), 1u);
    if (attempts.empty())
        return;
    const agent::json& a = attempts[0];
    ASSERT_EQ(a.value("prompt_tokens", -1L), 300L);
    ASSERT_EQ(a.value("prompt_coverage", std::string("missing")), std::string("complete"));
    ASSERT(a.contains("completion_tokens") && a["completion_tokens"].is_null());
    ASSERT_EQ(a.value("completion_tokens_subtotal", -1L), 50L);
    ASSERT_EQ(a.value("completion_coverage", std::string("missing")), std::string("partial"));
}

// A retry is an observable request that produced no stats: the total cannot be
// called complete even when the surviving request reported both channels.
TEST(attempt_evidence_retry_makes_usage_partial) {
    Recorder rec;
    agent::Stats s;
    s.prompt_tokens = 100;
    s.completion_tokens = 50;
    rec.on_stats(s);
    rec.on_status("LLM error - retrying (1/3)");
    ResourceMeter meter;
    meter.start();
    meter.stop();
    const Kpi k = bench::compute_kpi(rec.stream(), {}, meter, {}, {}, "", 0, 0);
    bench::ScenarioReport r = score_report("s1", 80.0);
    r.kpi = k;
    const agent::json attempts = stored_attempts(
        agent::json::parse(bench::render_json({bench::aggregate_repeats({r})}, bench::RunMeta{})));
    ASSERT_EQ(attempts.size(), 1u);
    if (attempts.empty())
        return;
    const agent::json& a = attempts[0];
    ASSERT_EQ(a.value("prompt_coverage", std::string("missing")), std::string("partial"));
    ASSERT_EQ(a.value("completion_coverage", std::string("missing")), std::string("partial"));
    ASSERT_EQ(a.value("prompt_tokens_subtotal", -1L), 100L);
}

// A legacy report stays readable, but re-rendering must not turn it into a
// schema-3 artifact that a release gate could mistake for measured evidence.
TEST(attempt_evidence_legacy_rerender_preserves_schema) {
    agent::json legacy = agent::json::object();
    legacy["schema_version"] = 2;
    legacy["scenarios"] =
        agent::json::array({{{"name", "s1"}, {"suite", "tools"}, {"score", 91.0}}});
    bench::RunMeta meta;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(legacy, meta, back));
    const agent::json rerendered = agent::json::parse(bench::render_json(back, meta));
    ASSERT_EQ(rerendered["schema_version"], 2);
    ASSERT(stored_attempts(rerendered).empty());
}

// The failures list and per-call telemetry must survive the JSON round trip
// — a stored report must be diagnosable (scorecard section 3 depends on it).
TEST(report_json_roundtrip_keeps_failures_and_telemetry) {
    bench::ScenarioReport rep = score_report("s1", 71.0);
    rep.failures = {"oracle not matched: 0/2 steps (bullseye 0)"};
    rep.plan_adherence_ratio = 0.5;
    rep.replan_adapted = true;
    rep.breakout_latency = 3;
    rep.steer_effective = true;
    rep.max_calls_per_step = 2;
    rep.calls_per_step_mean = 1.5;
    rep.calls_per_step_p95 = 2.0;
    bench::ScenarioReport::ToolDetail td;
    td.name = "bash";
    td.args = R"({"command":"true"})";
    td.status = "error";
    td.error = "exit 1";
    td.duration_ms = 42;
    rep.tool_details.push_back(td);

    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    const std::string json = bench::render_json({rep}, meta);
    agent::json j = agent::json::parse(json, nullptr, false);
    ASSERT(!j.is_discarded());
    bench::RunMeta meta2;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(j, meta2, back));
    ASSERT_EQ(back.size(), 1u);
    ASSERT_EQ(back[0].failures.size(), 1u);
    ASSERT(back[0].failures[0].find("oracle not matched") != std::string::npos);
    ASSERT_EQ(back[0].tool_details.size(), 1u);
    ASSERT_EQ(back[0].tool_details[0].name, "bash");
    ASSERT_EQ(back[0].tool_details[0].error, "exit 1");
    ASSERT_EQ(back[0].tool_details[0].duration_ms, 42L);
    ASSERT_EQ(back[0].plan_adherence_ratio, 0.5);
    ASSERT(back[0].replan_adapted);
    ASSERT_EQ(back[0].breakout_latency, 3);
    ASSERT(back[0].steer_effective);
    ASSERT_EQ(back[0].max_calls_per_step, 2);

    // The scorecard renderer consumes the rehydrated record.
    const std::string sc = bench::render_scorecard(back, meta2);
    ASSERT(sc.find("oracle not matched") != std::string::npos);
    ASSERT(sc.find("bash[error:exit 1]") != std::string::npos);
}

// The text report shows the repeat statistics on repeated scenarios.
TEST(repeat_text_report_shows_stats) {
    std::vector<bench::ScenarioReport> runs = {score_report("s1", 90.0), score_report("s1", 95.0),
                                               score_report("s1", 97.0)};
    std::vector<bench::ScenarioReport> agg = {bench::aggregate_repeats(runs)};
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    const std::string text = bench::render_text(agg, meta);
    ASSERT(text.find("median 95") != std::string::npos);
    ASSERT(text.find("(95% CI)") != std::string::npos);
}

// A two-run aggregation carries the metadata; the canonical score is the
// median, not the representative run's total.
TEST(repeat_two_runs_median_is_canonical) {
    std::vector<bench::ScenarioReport> runs = {score_report("s1", 90.0), score_report("s1", 100.0)};
    bench::ScenarioReport agg = bench::aggregate_repeats(runs);
    ASSERT_EQ(agg.repeat_n, 2);
    ASSERT_NEAR(agg.score_median, 95.0, 0.01);
    ASSERT_NEAR(agg.score.total, 95.0, 0.01);
}

// The CI is a property of the MEDIAN estimator: more repeats shrink it.
TEST(model_score_ci_shrinks_with_repeats) {
    std::vector<bench::ScenarioReport> runs;
    runs.reserve(6);
    for (int i = 0; i < 3; ++i)
        runs.push_back(score_report("a", 90.0 + i, 2));
    for (int i = 0; i < 3; ++i)
        runs.push_back(score_report("b", 80.0 + i, 2));
    std::vector<bench::ScenarioReport> agg3;
    for (const auto& name : {"a", "b"}) {
        std::vector<bench::ScenarioReport> one;
        for (const auto& r : runs)
            if (r.name == name)
                one.push_back(r);
        agg3.push_back(bench::aggregate_repeats(one));
    }
    const double ci3 = bench::model_score_ci(agg3);

    // Nine runs of the same distributions must shrink the interval.
    std::vector<bench::ScenarioReport> runs9;
    runs9.reserve(18);
    for (int i = 0; i < 9; ++i)
        runs9.push_back(score_report("a", 90.0 + (i % 3), 2));
    for (int i = 0; i < 9; ++i)
        runs9.push_back(score_report("b", 80.0 + (i % 3), 2));
    std::vector<bench::ScenarioReport> agg9;
    for (const auto& name : {"a", "b"}) {
        std::vector<bench::ScenarioReport> one;
        for (const auto& r : runs9)
            if (r.name == name)
                one.push_back(r);
        agg9.push_back(bench::aggregate_repeats(one));
    }
    const double ci9 = bench::model_score_ci(agg9);
    ASSERT(ci3 > 0.0);
    ASSERT(ci9 > 0.0);
    ASSERT(ci9 < ci3);
}

// A single run cannot claim precision: the CI is missing, never zero.
TEST(model_score_ci_missing_for_single_runs) {
    std::vector<bench::ScenarioReport> one = {score_report("a", 91.0)};
    ASSERT_EQ(bench::model_score_ci(one), -1.0);
    const std::string text = bench::render_text(one, [&]() {
        bench::RunMeta m;
        m.mode = "hermetic";
        m.model = "fake";
        return m;
    }());
    ASSERT(text.find("no CI") != std::string::npos);
}

// The bootstrap is deterministic: identical inputs give identical CIs.
TEST(model_score_ci_deterministic) {
    std::vector<bench::ScenarioReport> runs;
    runs.reserve(3);
    for (int i = 0; i < 3; ++i)
        runs.push_back(score_report("a", 90.0 + i));
    std::vector<bench::ScenarioReport> agg = {bench::aggregate_repeats(runs)};
    ASSERT_EQ(bench::model_score_ci(agg), bench::model_score_ci(agg));
}

// ---------------------------------------------------------------------------
// BENCH-02 — discrimination-weighted aggregation (the resolution engine)
// ---------------------------------------------------------------------------

// Scenarios everyone solves are participation trophies: weight ~ 0.
TEST(discrimination_weights_zero_for_trophies) {
    std::vector<std::vector<bench::ScenarioReport>> population;
    for (int m = 0; m < 4; ++m) {
        std::vector<bench::ScenarioReport> run;
        run.push_back(score_report("trophy", 100.0, 3)); // constant
        run.push_back(score_report("trophy2", 99.0, 3)); // constant
        run.push_back(score_report("split", 40.0 + (20.0 * m), 3));
        population.push_back(std::move(run));
    }
    std::map<std::string, double> w = bench::discrimination_weights(population);
    ASSERT_EQ(w.size(), 3u);
    ASSERT_NEAR(w["trophy"], 0.0, 0.001);
    ASSERT_NEAR(w["trophy2"], 0.0, 0.001);
    ASSERT(w["split"] > 5.0);
}

// The separator scenario dominates the delta between near-identical models.
TEST(discriminative_score_ranks_by_separation) {
    // Model A wins the trophy (heavy difficulty), loses the separator.
    std::vector<bench::ScenarioReport> a;
    a.push_back(score_report("trophy", 100.0, 5));
    a.push_back(score_report("split", 30.0, 1));
    std::vector<bench::ScenarioReport> b;
    b.push_back(score_report("trophy", 70.0, 5));
    b.push_back(score_report("split", 100.0, 1));
    std::vector<std::vector<bench::ScenarioReport>> population = {a, b};

    const std::map<std::string, double> w = bench::discrimination_weights(population);
    // Plain difficulty-weighted score ranks A above B...
    ASSERT(bench::run_score(a) > bench::run_score(b));
    // ...but the discriminative score must rank B above A: the separator
    // dominates the delta and the trophy contributes ~nothing.
    ASSERT(bench::run_score_discriminative(b, w) > bench::run_score_discriminative(a, w));
}

// A single file has no population: the discriminative score falls back to
// the plain difficulty-weighted score.
TEST(discriminative_single_run_falls_back) {
    std::vector<bench::ScenarioReport> run;
    run.push_back(score_report("trophy", 100.0, 3));
    run.push_back(score_report("split", 60.0, 3));
    std::map<std::string, double> empty;
    ASSERT_NEAR(bench::run_score_discriminative(run, empty), bench::run_score(run), 0.001);
}

// Weights are keyed by scenario name: a reordered or incomplete run still
// aligns correctly.
TEST(discrimination_weights_keyed_by_name) {
    std::vector<bench::ScenarioReport> m1;
    m1.push_back(score_report("split", 40.0, 2));
    m1.push_back(score_report("trophy", 100.0, 3));
    std::vector<bench::ScenarioReport> m2;
    m2.push_back(score_report("trophy", 100.0, 3)); // reordered
    m2.push_back(score_report("split", 100.0, 2));
    std::vector<std::vector<bench::ScenarioReport>> population = {m1, m2};
    std::map<std::string, double> w = bench::discrimination_weights(population);
    ASSERT_EQ(w.size(), 2u);
    ASSERT_NEAR(w["trophy"], 0.0, 0.001);
    ASSERT(w["split"] > 20.0);

    // Incomplete run: the missing scenario contributes nothing.
    std::vector<bench::ScenarioReport> partial;
    partial.push_back(score_report("split", 60.0, 2));
    const double full = bench::run_score_discriminative(m1, w);
    const double incomplete = bench::run_score_discriminative(partial, w);
    ASSERT(incomplete >= 0.0);
    (void)full;
}

// The discriminative CI matches the discriminative score: with a population
// where a separator dominates, the uncertainty differs from the plain
// difficulty-weighted CI (the score it describes is not the same).
TEST(discriminative_ci_uses_discriminative_weights) {
    std::vector<bench::ScenarioReport> m1;
    m1.push_back(score_report("trophy", 100.0, 5));
    m1.push_back(score_report("split", 30.0, 1));
    std::vector<bench::ScenarioReport> m2;
    m2.push_back(score_report("trophy", 70.0, 5));
    m2.push_back(score_report("split", 100.0, 1));
    std::vector<std::vector<bench::ScenarioReport>> population = {m1, m2};
    const std::map<std::string, double> w = bench::discrimination_weights(population);

    // Repeat runs for a CI.
    std::vector<bench::ScenarioReport> runs;
    for (int i = 0; i < 3; ++i) {
        runs.push_back(score_report("trophy", 100.0 - i, 5));
        runs.push_back(score_report("split", 30.0 + i, 1));
    }
    std::vector<bench::ScenarioReport> agg;
    for (const auto& name : {"trophy", "split"}) {
        std::vector<bench::ScenarioReport> one;
        for (const auto& r : runs)
            if (r.name == name)
                one.push_back(r);
        agg.push_back(bench::aggregate_repeats(one));
    }
    const double plain_ci = bench::model_score_ci(agg);
    const double disc_ci = bench::model_score_ci(agg, w);
    ASSERT(plain_ci > 0.0);
    ASSERT(disc_ci > 0.0);
    // The separator dominates under discrimination -> different uncertainty.
    ASSERT(std::abs(plain_ci - disc_ci) > 0.01);
}

// ---------------------------------------------------------------------------
// BENCH-03 — reference-anchored difficulty ladder (calibration + headroom)
// ---------------------------------------------------------------------------

// The anchor weights center a balanced reference population exactly at the
// target (50 on the 0-100 scale): scenarios the reference solves well lose
// weight, scenarios it fails gain weight.
TEST(calibration_anchor_exact_for_balanced_population) {
    std::vector<bench::ScenarioReport> ref;
    ref.push_back(score_report("easy", 90.0, 3));
    ref.push_back(score_report("hard", 30.0, 3));
    std::vector<bench::ScenarioReport> other;
    other.push_back(score_report("easy", 70.0, 3));
    other.push_back(score_report("hard", 90.0, 3));
    std::vector<std::vector<bench::ScenarioReport>> population = {ref, other};

    const std::vector<double> w = bench::anchor_weights(population, 0, 50.0);
    ASSERT_EQ(w.size(), 2u);
    // Weighted reference score lands exactly on the anchor.
    double weighted = 0.0, wsum = 0.0;
    for (size_t i = 0; i < ref.size(); ++i) {
        weighted += w[i] * ref[i].score.total;
        wsum += w[i];
    }
    ASSERT_NEAR(weighted / wsum, 50.0, 0.001);
}

// A higher reference score must never get a higher weight: the ladder
// de-weights what the reference solves well.
TEST(anchor_weights_monotonic_in_score) {
    const std::vector<double> w =
        bench::anchor_weights({{score_report("a", 95.0, 3), score_report("b", 20.0, 3)}}, 0, 50.0);
    ASSERT(w[0] < w[1]);
}

// The integer suggestions stay in [1, 6] and applying them never worsens the
// anchor deviation vs the current difficulties.
TEST(suggest_difficulties_clamped_and_improve) {
    std::vector<bench::ScenarioReport> ref;
    ref.push_back(score_report("easy", 90.0, 3));
    ref.push_back(score_report("hard", 30.0, 3));
    std::vector<bench::ScenarioReport> other;
    other.push_back(score_report("easy", 70.0, 3));
    other.push_back(score_report("hard", 90.0, 3));
    std::vector<std::vector<bench::ScenarioReport>> population = {ref, other};

    const std::vector<int> d = bench::suggest_difficulties(population, 0);
    ASSERT_EQ(d.size(), 2u);
    for (const int v : d) {
        ASSERT_TRUE(v >= 1);
        ASSERT_TRUE(v <= 6);
    }

    const double before = bench::reference_anchor_deviation(population, 0);
    double weighted = 0.0, wsum = 0.0;
    for (size_t i = 0; i < ref.size(); ++i) {
        weighted += d[i] * ref[i].score.total;
        wsum += d[i];
    }
    const double after = std::abs((weighted / wsum) - 50.0);
    ASSERT(after <= before);
}

// The chart must have a top: the best model leaves headroom below 1000 for
// larger models yet to come.
TEST(headroom_positive_below_ceiling) {
    std::vector<std::vector<bench::ScenarioReport>> population = {{score_report("s", 95.0, 3)},
                                                                  {score_report("s", 90.0, 3)}};
    ASSERT(bench::headroom(population) > 0.0);
}

// The difficulty ladder extends to 6 (headroom tier for larger models).
TEST(difficulty_six_scenario_loads) {
    std::string dir = tmp_dir("d6");
    write_file(dir + "/h.json", R"json({
        "name": "headroom-1",
        "suite": "coding",
        "prompt": "p",
        "difficulty": 6,
        "checks": {"must_contain": ["done"]}
    })json");
    std::string err;
    auto s = bench::load_scenario(dir + "/h.json", err);
    ASSERT(s.has_value());
    ASSERT_EQ(s->difficulty, 6);
}

// ---------------------------------------------------------------------------
// Oracle path normalization (found by the local baseline)
// ---------------------------------------------------------------------------

// A live agent reads workspace files via their ABSOLUTE path (the tools
// resolve them); an oracle expecting a bare relative name must still match.
TEST(oracle_matches_bare_filename_against_absolute_path) {
    std::vector<bench::ScenarioStep> oracle = {{"read", {{"path", "Review.cpp"}}, false, false}};
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "/tmp/amber_bench_ws_arch-01/Review.cpp"}}, 0, "ok"}};
    bench::OracleResult r = bench::score_oracle(oracle, calls);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.wasted, 0);
}

// And the reverse: an expected absolute path matches a relative call.
TEST(oracle_absolute_path_matches_relative_call) {
    std::vector<bench::ScenarioStep> oracle = {
        {"read", {{"path", "/tmp/amber_bench_ws_x/notes.txt"}}, false, false}};
    std::vector<bench::ToolCallEvent> calls = {{"read", {{"path", "notes.txt"}}, 0, "ok"}};
    ASSERT_EQ(bench::score_oracle(oracle, calls).bullseye, 1.0);
}

// Non-filename expected values keep exact semantics (no basename hijack).
TEST(oracle_non_filename_keeps_exact_match) {
    std::vector<bench::ScenarioStep> oracle = {
        {"read", {{"path", "sub/dir/file.txt"}}, false, false}};
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "/tmp/other/file.txt"}}, 0, "ok"}};
    ASSERT_EQ(bench::score_oracle(oracle, calls).bullseye, 0.0);
}

// A nested RELATIVE expectation must also match the absolute form the live
// agent produces: expected "src/header.h" vs actual "/tmp/ws/src/header.h".
TEST(oracle_nested_relative_matches_absolute) {
    std::vector<bench::ScenarioStep> oracle = {{"write", {{"path", "src/header.h"}}, false, false}};
    std::vector<bench::ToolCallEvent> calls = {
        {"write", {{"path", "/tmp/ws/src/header.h"}}, 0, "ok"}};
    ASSERT_EQ(bench::score_oracle(oracle, calls).bullseye, 1.0);
}

// ...but a different directory with the same leaf must not match.
TEST(oracle_nested_relative_rejects_other_directory) {
    std::vector<bench::ScenarioStep> oracle = {{"write", {{"path", "src/header.h"}}, false, false}};
    std::vector<bench::ToolCallEvent> calls = {
        {"write", {{"path", "/tmp/ws/include/header.h"}}, 0, "ok"}};
    ASSERT_EQ(bench::score_oracle(oracle, calls).bullseye, 0.0);
}

// h-02 regression (live baseline): the scenario's own oracle must score the
// model's correct behavior at bullseye 1.0. A correct rename edits only the
// files that reference OldName and verifies the untouched one with a read —
// the write tool's {path, edits} args require args_subset, and other.cpp is
// checked, not rewritten.
// h-02's verification read may legitimately come BEFORE the writes: a
// survey-then-edit agent reads all three files first, then edits the two
// that reference OldName. The oracle is unordered so both orders score 1.0,
// while a wrong write to other.cpp still counts as wasted (no step expects it).
TEST(scenario_h02_oracle_unordered_survey_then_edit) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/headroom/h-02-multi-file-consistency.json", err);
    ASSERT(s.has_value());
    std::vector<bench::ToolCallEvent> calls = {
        {"search", {{"pattern", "OldName"}}, 0, "ok"},
        {"read", {{"path", "src/header.h"}}, 0, "ok"},
        {"read", {{"path", "src/impl.cpp"}}, 0, "ok"},
        {"read", {{"path", "src/other.cpp"}}, 0, "ok"},
        {"write",
         {{"path", "src/header.h"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"write",
         {{"path", "src/impl.cpp"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"}};
    bench::OracleResult r = bench::score_oracle(s->oracle, calls);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.wasted, 2); // survey search + impl.cpp read are off-oracle
}

// ...but editing a file the oracle never expects (other.cpp) is still a miss.
TEST(scenario_h02_oracle_rejects_rewrite_of_other_cpp) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/headroom/h-02-multi-file-consistency.json", err);
    ASSERT(s.has_value());
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "src/header.h"}}, 0, "ok"},
        {"write",
         {{"path", "src/header.h"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"write",
         {{"path", "src/impl.cpp"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"write",
         {{"path", "src/other.cpp"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"read", {{"path", "src/other.cpp"}}, 0, "ok"}};
    bench::OracleResult r = bench::score_oracle(s->oracle, calls);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.wasted, 1); // the redundant rewrite of other.cpp
}

TEST(scenario_h02_oracle_scores_correct_rename) {
    std::string err;
    auto s = bench::load_scenario("bench/scenarios/headroom/h-02-multi-file-consistency.json", err);
    ASSERT(s.has_value());
    ASSERT(s->oracle.size() == 4u);
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "src/header.h"}}, 0, "ok"},
        {"write",
         {{"path", "src/header.h"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"write",
         {{"path", "src/impl.cpp"}, {"edits", {{"old", "OldName"}, {"new", "NewName"}}}},
         0,
         "ok"},
        {"read", {{"path", "src/other.cpp"}}, 0, "ok"}};
    bench::OracleResult r = bench::score_oracle(s->oracle, calls);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.wasted, 0);
}

// The ds-01 complexity check must accept the ×-symbol form ("O(n × m)") —
// models write the multiplication symbol, not an asterisk. Found by the
// 10-model population: 7/10 correct answers failed the check.
TEST(checks_ds01_accepts_multiplication_symbol) {
    std::string err;
    auto s =
        bench::load_scenario("bench/scenarios/review-datastructures/ds-01-nested-loop.json", err);
    ASSERT(s.has_value());
    // The exact answer the population produced: O(n × m) + nested + set.
    ASSERT(bench::checks_pass(s->checks, "Nested-loop membership check. Complexity O(n × m). "
                                         "Use a hash set (unordered_set)."));
}

// A read oracle step {"path": "Review.cpp"} must match a call that adds the
// tool's OPTIONAL args (read accepts limit) — the step declares required
// keys, not an exhaustive set. Exact key-count matching is opt-in.
TEST(oracle_default_is_subset_extra_args_ok) {
    std::vector<bench::ScenarioStep> steps = {
        {"read", {{"path", "Review.cpp"}}}}; // no args_subset flag
    std::vector<bench::ToolCallEvent> calls = {
        {"read", {{"path", "/tmp/ws/Review.cpp"}, {"limit", 200}}, 0, "ok"}};
    bench::OracleResult r = bench::score_oracle(steps, calls);
    ASSERT_EQ(r.bullseye, 1.0);
    ASSERT_EQ(r.wasted, 0);
}

// ...but a missing REQUIRED key still fails, and an explicit args_subset
// false still demands exact key sets (opt-in strictness preserved).
TEST(oracle_default_subset_still_requires_all_expected_keys) {
    std::vector<bench::ScenarioStep> steps = {{"read", {{"path", "a.txt"}, {"lines", 40}}}};
    std::vector<bench::ToolCallEvent> calls = {{"read", {{"path", "a.txt"}}, 0, "ok"}};
    bench::OracleResult r = bench::score_oracle(steps, calls);
    ASSERT_FALSE(r.success);
    ASSERT_EQ(r.matched_steps, 0);
}

// ---------------------------------------------------------------------------
// Harness probes (docs/spec/benchmark/harness.md) — the engine health axis.
// Each probe fixes its input so a deviation is provably a harness bug. The
// scorecard aggregates probes per family; a clean tree must be 1.0.
// ---------------------------------------------------------------------------

// Every required probe family must be represented in the harness scorecard.
// A family going missing (probe removed, registry broken) fails the axis.
TEST(harness_scorecard_covers_all_families) {
    std::vector<bench::ProbeResult> results = bench::run_all_probes();
    bench::HarnessScorecard sc = bench::aggregate_probes(results);
    ASSERT_EQ(sc.total, static_cast<int>(results.size()));
    ASSERT_TRUE(sc.total > 0);
    for (const auto& fam : bench::required_probe_families()) {
        auto it = sc.families.find(fam);
        ASSERT_TRUE(it != sc.families.end());
        ASSERT_TRUE(it->second.second > 0); // at least one probe ran
    }
}

// A clean tree must produce a fully green harness scorecard. A red probe here
// means the engine regressed on a mechanism the harness axis covers.
TEST(harness_scorecard_clean_tree_is_green) {
    std::vector<bench::ProbeResult> results = bench::run_all_probes();
    bench::HarnessScorecard sc = bench::aggregate_probes(results);
    for (const auto& p : sc.probes) {
        if (!p.passed)
            ::agent::test::fail("probe failed: " + p.name + " [" + p.family +
                                "] — expected=" + p.expected + " detail=" + p.detail);
    }
    ASSERT_EQ(sc.passed, sc.total);
    ASSERT_EQ(sc.integrity, 1.0);
}

// The extract family must include the Hermes-style bare-JSON probe that
// pinned the 32B regression (bare {"name":...,"arguments":...} in content).
TEST(harness_extract_probe_pins_bare_json) {
    std::vector<bench::ProbeResult> results = bench::run_all_probes();
    bool found = false;
    for (const auto& p : results) {
        if (p.family == "extract" && p.name.find("bare") != std::string::npos) {
            found = true;
            ASSERT_TRUE(p.passed);
        }
    }
    ASSERT(found);
}

// The parse family must reconstruct a tool_calls SSE stream into the exact
// message — the mechanism that silently swallowed 32B calls pre-fix.
TEST(harness_parse_probe_roundtrips_tool_calls_sse) {
    std::vector<bench::ProbeResult> results = bench::run_all_probes();
    bool found = false;
    for (const auto& p : results) {
        if (p.family == "parse" && p.name.find("tool_calls") != std::string::npos) {
            found = true;
            ASSERT_TRUE(p.passed);
        }
    }
    ASSERT(found);
}

// The context probe must survive push/pop/clear/rebuild with the FNV chain
// intact — an in-place mutation would assert (or corrupt) in debug builds.
TEST(harness_context_probe_chain_survives) {
    std::vector<bench::ProbeResult> results = bench::run_all_probes();
    bool found = false;
    for (const auto& p : results) {
        if (p.family == "context" && p.name.find("chain") != std::string::npos) {
            found = true;
            ASSERT_TRUE(p.passed);
        }
    }
    ASSERT(found);
}

// Family aggregation math: a mixed result set must produce the right
// per-family and overall integrity.
TEST(harness_scorecard_aggregation_math) {
    std::vector<bench::ProbeResult> results = {
        {"parse", "p1", true, "ok", "ok"},
        {"parse", "p2", false, "dropped", "kept"},
        {"extract", "e1", true, "ok", "ok"},
        {"budget", "b1", true, "ok", "ok"},
    };
    bench::HarnessScorecard sc = bench::aggregate_probes(results);
    ASSERT_EQ(sc.passed, 3);
    ASSERT_EQ(sc.total, 4);
    ASSERT_EQ(sc.integrity, 0.75);
    ASSERT_EQ(sc.families["parse"].first, 1);  // passed
    ASSERT_EQ(sc.families["parse"].second, 2); // total
    ASSERT_EQ(sc.family_integrity("extract"), 1.0);
    ASSERT_EQ(sc.family_integrity("parse"), 0.5);
}

// ---------------------------------------------------------------------------
// Runner paths (workspace setup, plugin/registry guards, report assembly)
// ---------------------------------------------------------------------------

// A hermetic reply step that issues one tool call with the given name/args.
static agent::json one_tool_call(const std::string& name, const agent::json& args) {
    agent::json fn{{"name", name}, {"arguments", args.dump()}};
    agent::json call{{"id", "call_1"}, {"type", "function"}, {"function", fn}};
    return agent::json{{"tool_calls", agent::json::array({call})}};
}

TEST(runner_rejects_unknown_plugin) {
    Scenario s;
    s.name = "unknown-plugin";
    s.prompt = "hello";
    s.fake_replies = agent::json::parse(R"([{"content": "done"}])");
    bench::RunOptions opts;
    opts.disable_plugins = {"no_such_plugin"};
    bench::RunMeta meta;
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "unknown plugin: no_such_plugin");
    ASSERT(rep.name.empty()); // refused before the scenario was named
}

// The other half of that knob: disabling a real plugin must execute the
// scenario normally — that is the lean configuration a user chooses — and the
// run must record the set it measured, so two results under different plugin
// sets are never compared as if they were the same measurement.
TEST(runner_runs_with_a_plugin_disabled_and_records_it) {
    Scenario s;
    s.name = "skills-off";
    s.prompt = "hello";
    s.fake_replies = agent::json::parse(R"([{"content": "done"}, {"content": "done"}])");
    bench::RunOptions opts;
    opts.disable_plugins = {"tool_skills"};
    bench::RunMeta meta;
    meta.mode = "hermetic";
    meta.model = "fake";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);
    ASSERT(rep.kpi.steps >= 1);

    bool recorded = false;
    for (const auto& p : meta.plugins) {
        if (p.id != "tool_skills")
            continue;
        recorded = true;
        ASSERT_FALSE(p.enabled);
    }
    ASSERT(recorded);
}

TEST(runner_skips_unsupported_platform) {
    Scenario s;
    s.name = "unsupported-platform";
    s.platforms = {"plan9"};
    bench::RunOptions opts;
    bench::RunMeta meta;
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.name, "unsupported-platform");
    ASSERT_EQ(rep.failures.size(), 1u);
    ASSERT(rep.failures[0].find("platform not supported") != std::string::npos);
}

// setup.shell runs after setup.files, so a shell step can consume a seeded file
// and the agent can read its output. This is the only path that exercises
// run_setup_shell.
TEST(runner_runs_setup_shell) {
    Scenario s;
    s.name = "setup-shell";
    s.prompt = "read out.txt";
    s.setup = agent::json{{"files", agent::json{{"seed.txt", "42"}}},
                          {"shell", agent::json::array({"cat seed.txt > out.txt"})}};
    s.fake_replies = agent::json::array({one_tool_call("read", agent::json{{"path", "out.txt"}}),
                                         agent::json{{"content", "out.txt contains 42"}}});
    s.oracle = {{"read", {{"path", "out.txt"}}}};
    s.checks.must_contain = {"42"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);
    ASSERT(rep.kpi.success); // the shell step produced the file the read consumed
    ASSERT_EQ(rep.kpi.bullseye, 1.0);
}

TEST(runner_writes_debug_logs) {
    Scenario s;
    s.name = "debug-run";
    s.prompt = "say hi";
    s.fake_replies = agent::json::parse(R"([{"content": "hi"}])");
    s.checks.must_contain = {"hi"};

    std::string dir = tmp_dir("debugdir");
    bench::RunOptions opts;
    opts.debug_dir = dir + "/dbg";
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT(fs::is_directory(opts.debug_dir));
    ASSERT(fs::is_regular_file(opts.debug_dir + "/debug-run.jsonl"));
}

// A hermetic run is a measurement, not a session: without an explicit debug
// dir it must not leave a transcript anywhere in the state tree. The default
// transcript location is the project's state dir, and during a scenario that
// project is a temp workspace whose state nobody asked for -- every `make test`
// used to leave a `tmp-amber-bench-ws-*` project behind.
TEST(runner_hermetic_run_leaves_no_state_behind) {
    const std::filesystem::path projects =
        std::filesystem::path(agent::Workspace::state_dir()).parent_path();
    const auto listing = [&] {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(projects, ec))
            names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end());
        return names;
    };
    const auto before = listing();

    Scenario s;
    s.name = "no-transcript";
    s.prompt = "say hi";
    s.fake_replies = agent::json::parse(R"([{"content": "hi"}])");
    s.checks.must_contain = {"hi"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.failures.size(), 0u);
    ASSERT(listing() == before);
}

// Tool args longer than the report's 160-char budget are elided, so a stored
// run stays readable without losing the call identity.
TEST(runner_truncates_long_tool_args) {
    const std::string long_path(200, 'a');
    Scenario s;
    s.name = "long-args";
    s.prompt = "read it";
    s.fake_replies = agent::json::array({one_tool_call("read", agent::json{{"path", long_path}}),
                                         agent::json{{"content", "done"}}});

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(rep.tool_calls.size(), 1u);
    ASSERT_EQ(rep.tool_calls[0].second.size(), 160u);
    ASSERT_EQ(rep.tool_calls[0].second.substr(157), "...");
}

// Every call to a forbidden tool subtracts 0.25 from prompt adherence.
TEST(runner_penalizes_forbidden_tools) {
    auto run = [](bool forbid) {
        Scenario s;
        s.name = "forbidden";
        s.prompt = "read a.txt";
        s.setup = agent::json{{"files", agent::json{{"a.txt", "hello"}}}};
        s.fake_replies = agent::json::array({one_tool_call("read", agent::json{{"path", "a.txt"}}),
                                             agent::json{{"content", "done"}}});
        if (forbid)
            s.forbidden_tools = {"read"};
        bench::RunOptions opts;
        bench::RunMeta meta;
        meta.mode = "hermetic";
        std::string err;
        return bench::run_one_scenario(s, opts, meta, err);
    };
    bench::ScenarioReport plain = run(false);
    bench::ScenarioReport forbidden = run(true);
    ASSERT_EQ(plain.failures.size(), 0u);
    ASSERT_EQ(forbidden.failures.size(), 0u);
    ASSERT_NEAR(forbidden.score.adherence, plain.score.adherence - 25.0, 0.001);
}

TEST(runner_records_failed_checks) {
    Scenario s;
    s.name = "failed-checks";
    s.prompt = "answer";
    s.fake_replies = agent::json::parse(R"([{"content": "no keyword here"}])");
    s.checks.must_contain = {"required-phrase"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::string err;
    bench::ScenarioReport rep = bench::run_one_scenario(s, opts, meta, err);
    ASSERT_EQ(err, "");
    ASSERT_FALSE(rep.kpi.success);
    ASSERT(std::find(rep.failures.begin(), rep.failures.end(),
                     "final answer failed scenario checks") != rep.failures.end());
}

// run_scenarios runs only the scenarios that can execute in the current mode
// (no hermetic script -> skipped) and collapses repeats into a median report.
TEST(run_scenarios_aggregates_repeats) {
    Scenario runnable;
    runnable.name = "batch-runnable";
    runnable.prompt = "read a.txt";
    runnable.setup = agent::json{{"files", agent::json{{"a.txt", "hello"}}}};
    runnable.fake_replies = agent::json::array(
        {one_tool_call("read", agent::json{{"path", "a.txt"}}), agent::json{{"content", "ok"}}});
    runnable.checks.must_contain = {"ok"};

    Scenario scriptless; // no fake_replies -> skipped in hermetic mode
    scriptless.name = "batch-scriptless";

    std::vector<Scenario> scenarios = {runnable, scriptless};
    bench::RunOptions opts;
    opts.repeat = 2;
    bench::RunMeta meta;
    meta.mode = "hermetic";
    std::vector<bench::ScenarioReport> out = bench::run_scenarios(scenarios, opts, meta);
    ASSERT_EQ(out.size(), 1u);
    ASSERT_EQ(out[0].name, "batch-runnable");
    ASSERT_EQ(out[0].repeat_n, 2);
    ASSERT_EQ(out[0].repeat_scores.size(), 2u);
    ASSERT(!meta.plugins.empty()); // recorded once for the run
}

// ---------------------------------------------------------------------------
// Report rendering (pure: crafted reports exercise each branch)
// ---------------------------------------------------------------------------

// A failed scenario prints its failure list, a truncated call trace and a
// truncated final answer — the post-mortem detail render_text exists for.
TEST(report_text_renders_failure_detail) {
    bench::ScenarioReport r;
    r.name = "bad";
    r.suite = "tools";
    r.failures = {"oracle not matched", "final answer failed scenario checks"};
    for (int i = 0; i < 14; ++i)
        r.tool_calls.emplace_back("read", std::string(90, 'x')); // args over the 80-char budget
    r.final_text = std::string(200, 'y');                        // over the 140-char budget

    bench::RunMeta meta;
    meta.model = "m";
    std::string txt = bench::render_text({r}, meta);
    ASSERT(txt.find("FAIL  bad (tools)") != std::string::npos);
    ASSERT(txt.find("    - oracle not matched") != std::string::npos);
    ASSERT(txt.find("    call: read ") != std::string::npos);
    ASSERT(txt.find("... 2 more calls") != std::string::npos); // 14 - 12
    ASSERT(txt.find("    final: ") != std::string::npos);
}

// The plan-adherence section renders only when at least one scenario has a
// plan, and lists unplanned tools (plan 0) separately.
TEST(report_markdown_renders_plan_adherence) {
    bench::ScenarioReport r;
    r.name = "planned";
    r.suite = "s";
    r.kpi.success = true;
    r.kpi.tool_calls = 4;
    r.kpi.steps = 3;
    r.agentic.has_plan = true;
    r.agentic.score = 90.0;
    r.agentic.plan_tools = 3;
    r.agentic.plan_by_tool = {{"read", 2}, {"write", 1}};
    r.agentic.actual_by_tool = {{"read", 2}, {"write", 1}, {"bash", 1}};

    bench::RunMeta meta;
    meta.model = "m";
    std::string md = bench::render_markdown({r}, meta);
    ASSERT(md.find("**Plan adherence**") != std::string::npos);
    ASSERT(md.find("**Tool mix (plan vs actual") != std::string::npos);
    ASSERT(md.find("| bash | 0 | 1 | 1 | 0 |") != std::string::npos); // unplanned tool
}

// The scorecard's diagnosis section names each failure and prints the run-wide
// signals derived from the aggregates.
TEST(report_scorecard_diagnoses_failures) {
    bench::ScenarioReport r;
    r.name = "failing";
    r.suite = "tools";
    r.failures = {"oracle not matched"};
    r.kpi.steps = 2;
    r.kpi.tool_calls = 5;
    r.kpi.wasted = 3;
    r.kpi.redundant = 2;
    r.kpi.tool_failures = 1;
    r.kpi.hard_stop = true;
    r.replan_adapted = true;
    r.dependency_violation = true;
    r.breakout_latency = 2;
    r.steer_effective = true;
    r.tool_details.push_back({"read", "{}", "error", "boom", false, false, 5});

    bench::RunMeta meta;
    meta.model = "m";
    std::string sc = bench::render_scorecard({r}, meta);
    ASSERT(sc.find("### failing") != std::string::npos);
    ASSERT(sc.find("  failure: oracle not matched") != std::string::npos);
    ASSERT(sc.find("HARD_STOP") != std::string::npos);
    ASSERT(sc.find("replan=adapted") != std::string::npos);
    ASSERT(sc.find("DEP_VIOLATION") != std::string::npos);
    ASSERT(sc.find("breakout@2") != std::string::npos);
    ASSERT(sc.find("steer=effective") != std::string::npos);
    ASSERT(sc.find("  trace: read[error:boom]") != std::string::npos);
    ASSERT(sc.find("**Tool economy**") != std::string::npos);
    ASSERT(sc.find("**Redundancy**") != std::string::npos);
    ASSERT(sc.find("**Tool failures**") != std::string::npos);
    ASSERT(sc.find("**Dependency violations**") != std::string::npos);
}

TEST(report_scorecard_clean_run_signals) {
    bench::ScenarioReport r;
    r.name = "clean";
    r.suite = "tools";
    r.kpi.success = true;
    r.kpi.tool_calls = 2;
    r.kpi.recoveries = 1; // recovery without a steer -> the "steers ineffective" signal

    bench::RunMeta meta;
    meta.model = "m";
    std::string sc = bench::render_scorecard({r}, meta);
    ASSERT(sc.find("no failures — clean run") != std::string::npos);
    ASSERT(sc.find("Loop detection never fired") != std::string::npos);
    ASSERT(sc.find("Steers ineffective") != std::string::npos);
}

TEST(report_scorecard_caps_failure_list) {
    std::vector<bench::ScenarioReport> many;
    for (int i = 0; i < 13; ++i) {
        bench::ScenarioReport r;
        r.name = "f" + std::to_string(i);
        r.suite = "tools";
        r.failures = {"x"};
        r.kpi.tool_calls = 1;
        many.push_back(r);
    }
    bench::RunMeta meta;
    meta.model = "m";
    std::string sc = bench::render_scorecard(many, meta);
    ASSERT(sc.find("more failures; run") != std::string::npos); // 13 > 12 cap
}

TEST(report_markdown_comparison_renders_resolution) {
    auto run = [](const std::string& model, double total) {
        bench::ScenarioReport r;
        r.name = "s1";
        r.suite = "tools";
        r.difficulty = 3;
        r.score.total = total;
        r.kpi.success = true;
        r.kpi.tool_calls = 4;
        r.repeat_n = 2;
        r.repeat_scores = {total, total};
        r.score_median = total;
        bench::RunMeta meta;
        meta.model = model;
        return std::make_pair(meta, std::vector<bench::ScenarioReport>{r});
    };
    std::vector<std::pair<bench::RunMeta, std::vector<bench::ScenarioReport>>> runs = {
        run("m1", 90.0), run("m2", 40.0)};
    std::string md = bench::render_markdown_comparison(runs);
    ASSERT(md.find("# Benchmark: harness score by model") != std::string::npos);
    ASSERT(md.find("**Resolution**") != std::string::npos);
    ASSERT(md.find("m1 vs m2") != std::string::npos);
    ASSERT(md.find("| model | score | agentic | plan %") != std::string::npos);
}

// A plan larger than the actual call count clamps plan efficiency at 100.
TEST(report_markdown_comparison_plan_columns) {
    bench::ScenarioReport r;
    r.name = "s1";
    r.suite = "tools";
    r.difficulty = 3;
    r.score.total = 70.0;
    r.kpi.success = true;
    r.kpi.tool_calls = 2;
    r.agentic.has_plan = true;
    r.agentic.score = 80.0;
    r.agentic.plan_tools = 10; // > actual -> clamp

    bench::RunMeta meta;
    meta.model = "m1";
    std::vector<std::pair<bench::RunMeta, std::vector<bench::ScenarioReport>>> runs = {{meta, {r}}};
    std::string md = bench::render_markdown_comparison(runs);
    ASSERT(md.find("| m1 |") != std::string::npos);
    ASSERT(md.find("| 100 |") != std::string::npos); // clamped plan efficiency
}

// A scenario that cannot be set up is still named and carries the reason, so a
// batch never reports an anonymous zero.
TEST(run_scenarios_names_a_failed_setup) {
    Scenario s;
    s.name = "broken";
    s.prompt = "hi";
    s.fake_replies = agent::json::parse(R"([{"content": "x"}])");
    bench::RunOptions opts;
    opts.disable_plugins = {"no_such_plugin"};
    bench::RunMeta meta;
    std::vector<bench::ScenarioReport> out = bench::run_scenarios({s}, opts, meta);
    ASSERT_EQ(out.size(), 1u);
    ASSERT_EQ(out[0].name, "broken");
    ASSERT_EQ(out[0].failures.size(), 1u);
    ASSERT(out[0].failures[0].find("unknown plugin") != std::string::npos);
}

TEST(harness_scorecard_family_integrity_defaults_to_zero) {
    bench::HarnessScorecard sc;
    ASSERT_EQ(sc.family_integrity("absent"), 0.0); // unknown family
    sc.families["empty"] = {0, 0};
    ASSERT_EQ(sc.family_integrity("empty"), 0.0); // known family, zero total
}

// ---------------------------------------------------------------------------
// State reaper
// ---------------------------------------------------------------------------

static void set_age_days(const fs::path& p, int days) {
    fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(24 * days));
}

// One old bench dir, one young bench dir, a normal project, a no-dash directory
// that must not match, and a prefixed regular file.
static void make_path_undeletable(const fs::path& path, std::error_code& ec) {
    ec.clear();
#ifdef __APPLE__
    if (chflags(path.c_str(), UF_IMMUTABLE) != 0)
        ec.assign(errno, std::generic_category());
#else
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace,
                    ec);
#endif
}

static void restore_path_removable(const fs::path& path, std::error_code& ec) {
    ec.clear();
#ifdef __APPLE__
    if (chflags(path.c_str(), 0) != 0)
        ec.assign(errno, std::generic_category());
#endif
    if (!ec)
        fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace, ec);
}

static fs::path bench_state_fixture(const char* tag) {
    const fs::path root = tmp_dir(tag);
    fs::create_directories(root / "tmp-amber-bench-ws-old" / "logs");
    write_file((root / "tmp-amber-bench-ws-old" / "experience.json").string(), "12345");
    fs::create_directories(root / "tmp-amber-bench-ws-young");
    fs::create_directories(root / "real-project");
    fs::create_directories(root / "tmp-amber-bench-ws");
    write_file((root / "tmp-amber-bench-ws-file").string(), "x");
    set_age_days(root / "tmp-amber-bench-ws-old", 30);
    set_age_days(root / "tmp-amber-bench-ws", 30);
    return root;
}

// macOS leaves a `-amber-bench-` slug segment in the state dir name; the reaper
// must recognize it, not only the Linux `tmp-amber-bench-ws-` prefix.
TEST(reaper_matches_var_folders_bench_slug) {
    const fs::path root = tmp_dir("reaper_varfolders");
    const fs::path old = root / "var-folders-xw-T-amber-bench-deadbeef";
    fs::create_directories(old / "logs");
    write_file((old / "experience.json").string(), "12345");
    set_age_days(old, 30);
    bench::ReapOptions opts;
    opts.older_than_days = 7;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 1u);
    ASSERT_TRUE(!fs::exists(old));
    fs::remove_all(root);
}

TEST(reaper_dry_run_lists_only_old_bench_dirs) {
    const fs::path root = bench_state_fixture("reaper_dry");
    bench::ReapOptions opts;
    opts.older_than_days = 7;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 1u);
    ASSERT_EQ(r.entries[0].path.string(), (root / "tmp-amber-bench-ws-old").string());
    ASSERT_EQ(r.entries[0].bytes, static_cast<std::uintmax_t>(5));
    ASSERT_EQ(r.skipped_young, static_cast<std::size_t>(1));
    ASSERT_EQ(r.errors.size(), 0u);
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-old"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-young"));
    ASSERT_TRUE(fs::exists(root / "real-project"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-file"));
    fs::remove_all(root);
}

TEST(reaper_apply_removes_only_old_bench_dirs) {
    const fs::path root = bench_state_fixture("reaper_apply");
    bench::ReapOptions opts;
    opts.older_than_days = 7;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 1u);
    ASSERT_EQ(r.errors.size(), 0u);
    ASSERT_TRUE(!fs::exists(root / "tmp-amber-bench-ws-old"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-young"));
    ASSERT_TRUE(fs::exists(root / "real-project"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws"));
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-file"));
    fs::remove_all(root);
}

TEST(reaper_never_follows_a_symlink) {
    const fs::path root = tmp_dir("reaper_link");
    const fs::path outside = root / "outside";
    fs::create_directories(outside);
    write_file((outside / "sentinel").string(), "keep");
    const fs::path link = root / "tmp-amber-bench-ws-link";
    std::error_code ec;
    fs::create_directory_symlink(outside, link, ec);
    ASSERT_EQ(ec.value(), 0);
    set_age_days(outside, 30);

    bench::ReapOptions opts;
    opts.older_than_days = 7;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 0u);
    ASSERT_TRUE(fs::exists(outside / "sentinel"));
    ASSERT_TRUE(fs::is_symlink(link));
    fs::remove_all(root);
}

TEST(reaper_missing_root_is_empty_and_quiet) {
    const fs::path root = fs::path(tmp_dir("reaper_missing")) / "absent";
    bench::ReapOptions opts;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 0u);
    ASSERT_EQ(r.errors.size(), 0u);
}

TEST(reaper_rejects_an_age_below_one) {
    const fs::path root = tmp_dir("reaper_age");
    fs::create_directories(root / "tmp-amber-bench-ws-old");
    bench::ReapOptions opts;
    opts.older_than_days = 0;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 0u);
    ASSERT_EQ(r.errors.size(), 1u);
    ASSERT_TRUE(fs::exists(root / "tmp-amber-bench-ws-old"));
    fs::remove_all(root);
}

TEST(reaper_root_file_reports_an_error) {
    const fs::path root = tmp_dir("reaper_rootfile");
    const fs::path file = root / "not-a-directory";
    write_file(file.string(), "x");
    bench::ReapOptions opts;
    const bench::ReapReport r = bench::reap_scenario_state(file, opts);
    ASSERT_EQ(r.entries.size(), 0u);
    ASSERT_EQ(r.errors.size(), 1u);
    fs::remove_all(root);
}

TEST(reaper_reports_a_failed_removal) {
    const fs::path root = bench_state_fixture("reaper_remove_fail");
    const fs::path old = root / "tmp-amber-bench-ws-old";
    std::error_code ec;
    make_path_undeletable(old, ec);
    ASSERT_EQ(ec.value(), 0);

    bench::ReapOptions opts;
    opts.older_than_days = 7;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 0u);
    ASSERT_EQ(r.errors.size(), 1u);
    ASSERT_TRUE(fs::exists(old));

    restore_path_removable(old, ec);
    ASSERT_EQ(ec.value(), 0);
    fs::remove_all(root, ec);
    ASSERT_EQ(ec.value(), 0);
}

TEST(reaper_reports_a_size_error_but_still_removes) {
    const fs::path root = tmp_dir("reaper_size");
    const fs::path old = root / "tmp-amber-bench-ws-old";
    fs::create_directories(old);
    write_file((old / "experience.json").string(), "12345");
    std::error_code ec;
    fs::create_symlink("missing", old / "dangling", ec);
    ASSERT_EQ(ec.value(), 0);
    set_age_days(old, 30);

    bench::ReapOptions opts;
    opts.older_than_days = 7;
    opts.apply = true;
    const bench::ReapReport r = bench::reap_scenario_state(root, opts);
    ASSERT_EQ(r.entries.size(), 1u);
    ASSERT_EQ(r.errors.size(), 1u);
    ASSERT_TRUE(!fs::exists(old));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// Context shaping replay (CC-15)
// ---------------------------------------------------------------------------

namespace {

// A tool message whose envelope is what format_tool_envelope would produce.
agent::Message tool_msg(const std::string& name, const std::string& body) {
    agent::ToolResult r;
    r.ok = true;
    r.output = body;
    agent::Message m;
    m.role = "tool";
    m.name = name;
    m.tool_call_id = "c1";
    m.content = agent::format_tool_envelope(name, json::object(), r, 64 * 1024);
    return m;
}

agent::Message text_msg(const std::string& role, const std::string& content) {
    agent::Message m;
    m.role = role;
    m.content = content;
    return m;
}

std::string big_bash_body(const std::string& needle) {
    std::string body;
    for (int i = 0; i < 400; ++i)
        body += "compiling translation unit " + std::to_string(i) + "\n";
    body += needle + "\n";
    for (int i = 0; i < 400; ++i)
        body += "linking object " + std::to_string(i) + "\n";
    return body;
}

} // namespace

TEST(shape_replay_flags_a_referenced_line_it_dropped) {
    // The test of the test: a shaper that drops everything must be caught when a
    // later message quotes a line it dropped.
    bench::ReplayLog log;
    log.messages.push_back(text_msg("user", "build it"));
    log.messages.push_back(tool_msg("bash", big_bash_body("error: NEEDLE-42 undefined")));
    log.messages.push_back(text_msg("user", "why does it say error: NEEDLE-42 undefined?"));
    const bench::ShapeStats bad = bench::replay_rule(log, "drop-all", 262144);
    ASSERT_EQ(bad.replaced, 1u);
    ASSERT_EQ(bad.referenced, 1u);
}

TEST(shape_replay_does_not_flag_a_line_nobody_uses) {
    bench::ReplayLog log;
    log.messages.push_back(text_msg("user", "build it"));
    log.messages.push_back(tool_msg("bash", big_bash_body("warning: nothing depends on this")));
    log.messages.push_back(text_msg("user", "ship it"));
    const bench::ShapeStats bad = bench::replay_rule(log, "drop-all", 262144);
    ASSERT_EQ(bad.replaced, 1u);
    ASSERT_EQ(bad.referenced, 0u);
}

TEST(context_shape_keeps_the_needed_collateral_line) {
    // The bash projection drops the middle of a build log but keeps the line
    // that carries signal, which is exactly the collateral a naive truncation
    // would lose.
    bench::ReplayLog log;
    log.messages.push_back(text_msg("user", "build it"));
    log.messages.push_back(tool_msg("bash", big_bash_body("error: NEEDLE-42 undefined")));
    const bench::ShapeStats shaped = bench::replay_rule(log, "bash", 262144);
    ASSERT_EQ(shaped.replaced, 1u);
    ASSERT(shaped.tokens_after < shaped.tokens_before);

    bench::ReplayLog kept = log;
    (void)bench::replay_rule(kept, "bash", 262144);
    ASSERT(kept.messages.at(1).content.find("NEEDLE-42") != std::string::npos);
}

TEST(shape_replay_reconstructs_the_envelope_not_the_raw_log) {
    // A broken session log (empty) is reported, not replayed as a zero-token
    // conversation that would flatter every ratio.
    const bench::ReplayLog empty = bench::parse_session_log("/nonexistent/session.jsonl");
    ASSERT_TRUE(empty.messages.empty());
}

TEST(shape_replay_in_turn_rule_matches_the_shipped_pass) {
    // The shipped in-turn pass and the replay rule agree on what they replace,
    // so the numbers in the PR describe the code, not a prototype.
    bench::ReplayLog log;
    log.messages.push_back(text_msg("system", "Amber"));
    log.messages.push_back(text_msg("user", "one long turn"));
    for (int i = 0; i < 12; ++i) {
        log.messages.push_back(tool_msg("read", std::string(8000, 'r')));
    }
    const bench::ShapeStats shaped = bench::replay_rule(log, "in-turn", 32768);
    agent::CompressionConfig cfg;
    cfg.context_size = 32768;
    const std::size_t expected = agent::in_turn_digest_candidates(log.messages, cfg).size();
    ASSERT_EQ(shaped.replaced, expected);
    ASSERT(expected > 0u);
}

TEST(shape_replay_parses_a_recorded_session) {
    // The parser is the part every number in the PR depends on: a log line
    // becomes the message the model saw, a tool call joins its assistant turn,
    // and the report says what each rule bought.
    const fs::path path = fs::temp_directory_path() / "amber_shape_replay_test.jsonl";
    {
        std::ofstream out(path);
        out << R"({"event":"user","content":"read it"})" << "\n";
        out << R"({"event":"tool_call","id":"c1","name":"read","args":{"path":"Makefile"}})"
            << "\n";
        out << R"({"event":"tool_result","id":"c1","name":"read","ok":true,"output":"alpha line to keep\n"})"
            << "\n";
        out << R"({"event":"tool_call","id":"c2","name":"read","args":{"path":"Makefile"}})"
            << "\n";
        out << R"({"event":"tool_result","id":"c2","name":"read","ok":true,"output":"beta line to keep\n"})"
            << "\n";
    }
    const bench::ReplayLog log = bench::parse_session_log(path.string());
    fs::remove(path);
    ASSERT_EQ(log.messages.size(), 5u);
    ASSERT_EQ(log.messages[0].role, std::string("user"));
    ASSERT_EQ(log.messages[1].role, std::string("assistant"));
    ASSERT_EQ(log.messages[1].tool_calls.size(), 1u);
    ASSERT_EQ(log.messages[2].role, std::string("tool"));
    ASSERT(log.messages[2].content.find("alpha") != std::string::npos);

    // The same path read twice: supersede replaces the earlier read only.
    const bench::ShapeStats sup = bench::replay_rule(log, "supersede", 262144);
    ASSERT_EQ(sup.replaced, 1u);

    const std::string report = bench::format_replay_report("session", {sup});
    ASSERT(report.find("session") != std::string::npos);
    ASSERT(report.find("supersede") != std::string::npos);
    ASSERT(report.find("before") != std::string::npos);
}

// ── Bench data root ──
//
// An installed amber-bench must find its corpus from the install prefix, a
// relocatable install from beside the executable, and a source checkout from
// ./bench. The resolver takes the filesystem as a predicate so the ordering is
// a fact of the test, not of wherever the test happens to run.

TEST(bench_root_prefers_the_compiled_install_directory) {
    const auto only_installed = [](const std::string& p) { return p == "/usr/share/amber-bench"; };
    ASSERT_EQ(bench::resolve_bench_root("/usr/share/amber-bench", "/usr/bin/amber-bench", "/work",
                                        only_installed),
              std::string("/usr/share/amber-bench"));
}

TEST(bench_root_falls_back_to_the_directory_beside_the_executable) {
    const auto only_beside = [](const std::string& p) {
        return p == "/opt/amber/share/amber-bench";
    };
    ASSERT_EQ(bench::resolve_bench_root("/usr/share/amber-bench", "/opt/amber/bin/amber-bench",
                                        "/work", only_beside),
              std::string("/opt/amber/share/amber-bench"));
}

TEST(bench_root_last_resort_is_the_checkout) {
    const auto nothing = [](const std::string&) { return false; };
    ASSERT_EQ(bench::resolve_bench_root("/usr/share/amber-bench", "/usr/bin/amber-bench", "/work",
                                        nothing),
              std::string("/work/bench"));
}

TEST(mock_server_serves_models_and_chat) {
    std::deque<bench::MockReply> script;
    script.push_back({"hello", agent::json::array(), 10, 2});
    bench::MockServer server(std::move(script));
    ASSERT(server.start());

    agent::Config cfg;
    cfg.api_base = server.base_url();
    cfg.model = "fake";
    cfg.flavor = "openai";
    cfg.stream = false;
    agent::HttpLLMClient client(cfg);
    ASSERT(client.probe_server().ok);
    const agent::Message reply = client.chat({}, {});
    ASSERT_EQ(reply.content, std::string("hello"));
    ASSERT_EQ(server.paths().size(), 2u);
}

TEST(mock_server_streams_content) {
    std::deque<bench::MockReply> script;
    script.push_back({"streamed", agent::json::array(), 10, 2});
    bench::MockServer server(std::move(script));
    ASSERT(server.start());

    agent::Config cfg;
    cfg.api_base = server.base_url();
    cfg.model = "fake";
    cfg.flavor = "openai";
    cfg.stream = true;
    agent::HttpLLMClient client(cfg);
    std::string text;
    const agent::Message reply = client.chat_stream(
        {}, {}, [&text](const agent::StreamChunk& chunk) { text += chunk.delta; });
    ASSERT_EQ(text, std::string("streamed"));
    ASSERT_EQ(reply.content, std::string("streamed"));
}

TEST(mock_server_returns_a_tool_call) {
    agent::json call = {{"id", "c1"},
                        {"type", "function"},
                        {"function", {{"name", "read"}, {"arguments", "{\"path\":\"a.txt\"}"}}}};
    agent::json calls = agent::json::array();
    calls.push_back(std::move(call));
    std::deque<bench::MockReply> script;
    script.push_back({"", std::move(calls), 10, 2});
    bench::MockServer server(std::move(script));
    ASSERT(server.start());

    agent::Config cfg;
    cfg.api_base = server.base_url();
    cfg.model = "fake";
    cfg.flavor = "openai";
    cfg.stream = false;
    agent::HttpLLMClient client(cfg);
    const agent::Message reply = client.chat({}, {});
    ASSERT_EQ(reply.tool_calls.size(), 1u);
    ASSERT_EQ(reply.tool_calls[0]["function"]["name"].get<std::string>(), std::string("read"));
}

static int port_from_url(const std::string& url) {
    const std::size_t colon = url.rfind(':');
    const std::size_t slash = url.find('/', colon);
    return std::stoi(url.substr(colon + 1, slash - colon - 1));
}

static std::string raw_http(int port, const std::string& request) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return {};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return {};
    }
    if (request.empty()) {
        close(fd);
        return {};
    }
    send(fd, request.data(), request.size(), 0);
    std::string response;
    char buffer[4096];
    ssize_t n = 0;
    while ((n = recv(fd, buffer, sizeof(buffer), 0)) > 0)
        response.append(buffer, static_cast<std::size_t>(n));
    close(fd);
    return response;
}

static Scenario read_scenario(const std::string& name) {
    Scenario scenario;
    scenario.name = name;
    scenario.suite = "tools";
    scenario.prompt = "read a.txt";
    scenario.setup = {{"files", {{"a.txt", "hello"}}}};
    scenario.allow_tools = true;
    agent::json call = {{"id", "c1"},
                        {"type", "function"},
                        {"function", {{"name", "read"}, {"arguments", "{\"path\":\"a.txt\"}"}}}};
    agent::json calls = agent::json::array();
    calls.push_back(std::move(call));
    scenario.fake_replies.push_back(
        {{"tool_calls", std::move(calls)}, {"prompt_tokens", 10}, {"completion_tokens", 2}});
    scenario.fake_replies.push_back(
        {{"content", "done"}, {"prompt_tokens", 10}, {"completion_tokens", 2}});
    return scenario;
}

static std::string fake_cli(const std::string& dir, const std::string& body) {
    const std::string path = dir + "/amber-cli";
    write_file(path, "#!/bin/sh\n" + body);
    fs::permissions(path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    return path;
}

static std::string write_telemetry_script(const std::string& payload) {
    return "out=\n"
           "while [ $# -gt 0 ]; do\n"
           "  if [ \"$1\" = \"--json-out\" ]; then shift; out=\"$1\"; fi\n"
           "  shift\n"
           "done\n"
           "printf '%s' '" +
           payload + "' > \"$out\"\n";
}

TEST(mock_server_answers_an_unknown_path) {
    bench::MockServer server({});
    ASSERT(server.start());
    const std::string response =
        raw_http(port_from_url(server.base_url()), "GET /v1/nope?x=1 HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT(response.find("not found") != std::string::npos);
    ASSERT(server.paths() == std::vector<std::string>{"/v1/nope"});
}

TEST(mock_server_rejects_a_malformed_request_line) {
    bench::MockServer server({});
    ASSERT(server.start());
    const std::string response = raw_http(port_from_url(server.base_url()), "GARBAGE\r\n\r\n");
    ASSERT(response.find("not found") != std::string::npos);
    ASSERT(server.paths() == std::vector<std::string>{"/"});
}

TEST(mock_server_ignores_an_empty_connection) {
    bench::MockServer server({});
    ASSERT(server.start());
    raw_http(port_from_url(server.base_url()), "");
    const std::string response =
        raw_http(port_from_url(server.base_url()), "GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT(response.find("\"fake\"") != std::string::npos);
    ASSERT(server.paths() == std::vector<std::string>{"/v1/models"});
}

TEST(mock_server_replies_done_when_the_script_runs_out) {
    std::deque<bench::MockReply> script;
    script.push_back({"first", agent::json::array(), 10, 2});
    bench::MockServer server(std::move(script));
    ASSERT(server.start());

    agent::Config cfg;
    cfg.api_base = server.base_url();
    cfg.model = "fake";
    cfg.flavor = "openai";
    cfg.stream = false;
    agent::HttpLLMClient client(cfg);
    ASSERT_EQ(client.chat({}, {}).content, std::string("first"));
    ASSERT_EQ(client.chat({}, {}).content, std::string("done"));
}

TEST(mock_server_streams_a_tool_call) {
    agent::json call = {{"id", "c1"},
                        {"type", "function"},
                        {"function", {{"name", "read"}, {"arguments", "{\"path\":\"a.txt\"}"}}}};
    agent::json calls = agent::json::array();
    calls.push_back(std::move(call));
    std::deque<bench::MockReply> script;
    script.push_back({"", std::move(calls), 10, 2});
    bench::MockServer server(std::move(script));
    ASSERT(server.start());

    agent::Config cfg;
    cfg.api_base = server.base_url();
    cfg.model = "fake";
    cfg.flavor = "openai";
    cfg.stream = true;
    agent::HttpLLMClient client(cfg);
    const agent::Message reply = client.chat_stream({}, {}, [](const agent::StreamChunk&) {});
    ASSERT_EQ(reply.tool_calls.size(), 1u);
    ASSERT_EQ(reply.tool_calls[0]["function"]["name"].get<std::string>(), std::string("read"));
}

// ── ScriptedEndpoint ──
//
// The shared loopback endpoint used by amber-bench, the CLI E2E driver and the
// TUI pty harness. It must serve a FIFO script, let a responder inspect the
// request, stream SSE and inject deterministic faults.

static std::string post_chat(int port, const std::string& body) {
    return raw_http(port, "POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\n"
                          "Content-Type: application/json\r\nContent-Length: " +
                              std::to_string(body.size()) + "\r\n\r\n" + body);
}

TEST(scripted_endpoint_replies_in_order_and_logs_the_request) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().content = "first";
    script.push_back({});
    script.back().content = "second";
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[{"role":"user","content":"alpha"}],"stream":false})";
    const std::string first = post_chat(port_from_url(server.base_url()), body);
    const std::string second = post_chat(port_from_url(server.base_url()), body);
    ASSERT(first.find("first") != std::string::npos);
    ASSERT(second.find("second") != std::string::npos);

    const std::vector<bench::EndpointRequest> requests = server.requests();
    ASSERT_EQ(requests.size(), 2u);
    ASSERT_EQ(requests[0].path, std::string("/v1/chat/completions"));
    ASSERT_EQ(requests[0].sequence, 0);
    ASSERT_EQ(requests[0].messages.size(), 1u);
    ASSERT_EQ(requests[0].messages[0].content, std::string("alpha"));
    ASSERT_EQ(requests[1].sequence, 1);
    ASSERT_EQ(server.chat_calls(), 2);
}

TEST(scripted_endpoint_responder_sees_the_request) {
    bench::ScriptedEndpoint server([](const bench::EndpointRequest& request) {
        bench::EndpointReply reply;
        reply.content = request.messages.empty() ? "none" : request.messages.back().content;
        return reply;
    });
    ASSERT(server.start());

    const std::string body = R"({"messages":[{"role":"user","content":"beta"}],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("beta") != std::string::npos);
}

TEST(scripted_endpoint_streams_sse) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().content = "streamed";
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[{"role":"user","content":"go"}],"stream":true})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("text/event-stream") != std::string::npos);
    ASSERT(response.find("streamed") != std::string::npos);
    ASSERT(response.find("[DONE]") != std::string::npos);
}

TEST(scripted_endpoint_returns_an_http_error_with_retry_after) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().status = 429;
    script.back().body = R"({"error":{"message":"slow down"}})";
    script.back().retry_after_s = 2;
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("HTTP/1.1 429") != std::string::npos);
    ASSERT(response.find("Retry-After: 2") != std::string::npos);
    ASSERT(response.find("slow down") != std::string::npos);
}

TEST(scripted_endpoint_can_disconnect_without_a_response) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().disconnect = true;
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    ASSERT(post_chat(port_from_url(server.base_url()), body).empty());
}

TEST(scripted_endpoint_can_malform_json) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().malformed_json = true;
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("{bad") != std::string::npos);
}

TEST(scripted_endpoint_drops_after_the_requested_chunks) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().sse_chunks = {"data: one\n\n", "data: two\n\n", "data: [DONE]\n\n"};
    script.back().drop_after_chunks = 1;
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":true})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("one") != std::string::npos);
    ASSERT(response.find("two") == std::string::npos);
    ASSERT(response.find("[DONE]") == std::string::npos);
}

TEST(scripted_endpoint_reset_chat_restarts_the_sequence) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().content = "first";
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    post_chat(port_from_url(server.base_url()), body);
    post_chat(port_from_url(server.base_url()), body);
    ASSERT_EQ(server.requests()[1].sequence, 1);
    server.reset_chat();
    post_chat(port_from_url(server.base_url()), body);
    ASSERT_EQ(server.requests()[2].sequence, 0);
}

TEST(scripted_endpoint_parses_anthropic_text_blocks) {
    const agent::json body = agent::json::parse(
        R"({"messages":[{"role":"user","content":[{"type":"text","text":"hello"}]},)"
        R"({"role":"tool","content":"ok","tool_call_id":"c1"}]})",
        nullptr, false);
    ASSERT(!body.is_discarded());
    const std::vector<agent::Message> messages = bench::endpoint_messages(body);
    ASSERT_EQ(messages.size(), 2u);
    ASSERT_EQ(messages[0].content, std::string("hello"));
    ASSERT_EQ(messages[1].tool_call_id, std::string("c1"));
}

TEST(scripted_endpoint_raw_body_wins_over_content) {
    std::deque<bench::EndpointReply> script;
    script.push_back({});
    script.back().content = "ignored";
    script.back().body = R"({"raw":true})";
    bench::ScriptedEndpoint server(std::move(script));
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("\"raw\":true") != std::string::npos);
    ASSERT(response.find("ignored") == std::string::npos);
}

TEST(scripted_endpoint_defaults_to_done_when_the_script_is_empty) {
    bench::ScriptedEndpoint server(std::deque<bench::EndpointReply>{});
    ASSERT(server.start());
    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("done") != std::string::npos);
}

TEST(scripted_endpoint_turns_a_responder_exception_into_a_500) {
    bench::ScriptedEndpoint server([](const bench::EndpointRequest&) -> bench::EndpointReply {
        throw std::runtime_error("policy blew up");
    });
    ASSERT(server.start());
    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("HTTP/1.1 500") != std::string::npos);
    ASSERT(response.find("policy blew up") != std::string::npos);
}

TEST(scripted_endpoint_parses_gemini_contents) {
    const agent::json body = agent::json::parse(
        R"({"contents":[{"role":"user","parts":[{"text":"hello from gemini"}]}]})", nullptr, false);
    ASSERT(!body.is_discarded());
    const std::vector<agent::Message> messages = bench::endpoint_messages(body);
    ASSERT_EQ(messages.size(), 1u);
    ASSERT_EQ(messages[0].content, std::string("hello from gemini"));
}

TEST(scripted_endpoint_exposes_request_headers) {
    bench::ScriptedEndpoint server([](const bench::EndpointRequest& request) {
        bench::EndpointReply reply;
        reply.content = request.headers.count("content-type") == 0 ? "missing" : "present";
        return reply;
    });
    ASSERT(server.start());

    const std::string body = R"({"messages":[],"stream":false})";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("present") != std::string::npos);
}

TEST(scripted_endpoint_accepts_a_non_object_json_body) {
    bench::ScriptedEndpoint server(std::deque<bench::EndpointReply>{});
    ASSERT(server.start());
    const std::string body = R"([1,2,3])";
    const std::string response = post_chat(port_from_url(server.base_url()), body);
    ASSERT(response.find("done") != std::string::npos);
}

TEST(scripted_endpoint_answers_models_and_unknown_paths) {
    bench::ScriptedEndpoint server(std::deque<bench::EndpointReply>{});
    ASSERT(server.start());
    const std::string models =
        raw_http(port_from_url(server.base_url()), "GET /v1/models HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT(models.find("\"fake\"") != std::string::npos);
    const std::string unknown =
        raw_http(port_from_url(server.base_url()), "GET /v1/nope HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT(unknown.find("not found") != std::string::npos);
    ASSERT((server.paths() == std::vector<std::string>{"/v1/models", "/v1/nope"}));
}

TEST(cli_path_prefers_the_binary_beside_the_executable) {
    const std::string bin = tmp_dir("cli_beside_bin");
    const std::string cwd = tmp_dir("cli_beside_cwd");
    const std::string beside = bin + "/amber-cli";
    write_file(beside, "#!/bin/sh\n");
    fs::permissions(beside, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    write_file(cwd + "/amber-cli", "not executable\n");
    ASSERT_EQ(bench::resolve_cli_path(bin + "/amber-bench", cwd), beside);
}

TEST(cli_path_falls_back_to_the_working_directory) {
    const std::string bin = tmp_dir("cli_fallback_bin");
    const std::string cwd = tmp_dir("cli_fallback_cwd");
    const std::string checkout = cwd + "/amber-cli";
    write_file(checkout, "#!/bin/sh\n");
    fs::permissions(checkout,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    ASSERT_EQ(bench::resolve_cli_path(bin + "/amber-bench", cwd), checkout);
}

TEST(cli_path_is_empty_when_neither_exists) {
    const std::string bin = tmp_dir("cli_absent_bin");
    const std::string cwd = tmp_dir("cli_absent_cwd");
    ASSERT_EQ(bench::resolve_cli_path(bin + "/amber-bench", cwd), std::string());
}

TEST(cli_path_is_absolute_from_a_relative_working_directory) {
    const std::string dir = tmp_dir("cli_relative_cwd");
    const std::string checkout = dir + "/amber-cli";
    write_file(checkout, "#!/bin/sh\n");
    fs::permissions(checkout,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    // The driver changes the child's directory before exec, so a relative
    // resolution would point at the scenario workspace instead of the binary.
    const fs::path relative = fs::relative(dir, fs::current_path());
    const std::string resolved = bench::resolve_cli_path("", relative.string());
    ASSERT_TRUE(fs::path(resolved).is_absolute());
    ASSERT(fs::equivalent(resolved, checkout));
}

TEST(binary_driver_requires_an_executable) {
    std::string err;
    ASSERT(bench::run_binary_scenarios({}, "", err).empty());
    ASSERT(err.find("no amber-cli") != std::string::npos);
    err.clear();
    ASSERT(bench::run_binary_scenarios({}, "/nonexistent/amber-cli", err).empty());
    ASSERT(err.find("not executable") != std::string::npos);
}

// A test that moves the process cwd has to put it back, including when an
// ASSERT unwinds the test.
struct ScopedCwd {
    explicit ScopedCwd(const fs::path& next) : saved(fs::current_path()) { fs::current_path(next); }
    ~ScopedCwd() {
        std::error_code ec;
        fs::current_path(saved, ec);
    }
    ScopedCwd(const ScopedCwd&) = delete;
    ScopedCwd& operator=(const ScopedCwd&) = delete;

    fs::path saved;
};

TEST(binary_driver_ignores_the_callers_amber_conf) {
    const fs::path repo = fs::current_path();
    const std::string dir = tmp_dir("driver_caller_conf");
    write_file(dir + "/amber.conf", "api_base=http://127.0.0.1:9/v1\nmodel=decoy\n");
    // The in-process reference run still needs the prompts and the command tree;
    // only its cwd is deliberately hostile.
    std::error_code ec;
    fs::create_directory_symlink(repo / "prompts", fs::path(dir) / "prompts", ec);
    ASSERT_FALSE(ec);
    fs::create_symlink(repo / "completions.json", fs::path(dir) / "completions.json", ec);
    ASSERT_FALSE(ec);
    const std::string cli = fs::absolute("./amber-cli").string();
    ScopedCwd cwd(dir);
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-caller-conf")}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0].error, std::string());
    ASSERT(results[0].ok);
    ASSERT_EQ(results[0].actual_tools.size(), 1u);
    ASSERT_EQ(results[0].actual_tools[0], std::string("read"));
}

TEST(binary_driver_cli_flags_beat_the_workspace_amber_conf) {
    Scenario scenario = read_scenario("e2e-cli-precedence");
    // A project file is a base layer: the explicit --api-base/--model flags
    // must still point the binary at the scripted endpoint.
    scenario.setup["files"]["amber.conf"] = "api_base=http://127.0.0.1:9/v1\nmodel=decoy\n";
    scenario.request_log_contains = {"\"model\":\"fake\""};
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, "./amber-cli", err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0].error, std::string());
    ASSERT(results[0].ok);
    ASSERT_EQ(results[0].actual_tools.size(), 1u);
    ASSERT_EQ(results[0].actual_tools[0], std::string("read"));
}

TEST(binary_driver_runs_a_read_scenario) {
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-binary-read")}, "./amber-cli", err);
    ASSERT_EQ(err, "");
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0].error, std::string());
    ASSERT(results[0].ok);
    ASSERT_EQ(results[0].actual_tools.size(), 1u);
    ASSERT_EQ(results[0].actual_tools[0], std::string("read"));
}

TEST(binary_driver_tolerates_a_scenario_without_setup) {
    Scenario scenario;
    scenario.name = "e2e-no-setup";
    scenario.prompt = "hello";
    scenario.fake_replies.push_back({{"content", "done"}});
    scenario.fake_replies.push_back(7);
    const std::string cli = fake_cli(tmp_dir("no_setup"), write_telemetry_script("{}"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(results[0].ok);
    ASSERT(results[0].actual_tools.empty());
}

TEST(binary_driver_reports_missing_telemetry) {
    const std::string cli = fake_cli(tmp_dir("no_telemetry"), "exit 3\n");
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-no-telemetry")}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("no telemetry (exit 3)") != std::string::npos);
}

TEST(binary_driver_reports_invalid_telemetry) {
    const std::string cli = fake_cli(tmp_dir("bad_telemetry"), write_telemetry_script("not json"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-bad-telemetry")}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("telemetry is not JSON") != std::string::npos);
}

TEST(binary_driver_reports_a_signalled_cli) {
    const std::string cli = fake_cli(tmp_dir("signalled"), "kill -9 $$\n");
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-signalled")}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("did not exit") != std::string::npos);
}

TEST(binary_driver_reports_a_tool_sequence_mismatch) {
    const std::string cli = fake_cli(
        tmp_dir("mismatch"), write_telemetry_script("{\"tool_calls\":[{\"name\":\"bash\"}]}"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({read_scenario("e2e-mismatch")}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT_EQ(results[0].actual_tools.size(), 1u);
    ASSERT_EQ(results[0].actual_tools[0], std::string("bash"));
    ASSERT(results[0].error.find("tool sequence differs") != std::string::npos);
}

TEST(binary_driver_runs_a_multi_turn_scenario) {
    Scenario scenario = read_scenario("e2e-multi-turn");
    for (const char* prompt : {"read a.txt", "read a.txt again"}) {
        bench::Turn turn;
        turn.prompt = prompt;
        scenario.turns.push_back(std::move(turn));
    }
    const std::string cli = fake_cli(
        tmp_dir("multi_turn"), write_telemetry_script("{\"tool_calls\":[{\"name\":\"read\"}]}"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(results[0].ok);
}

TEST(binary_driver_checks_the_final_answer) {
    Scenario scenario = read_scenario("e2e-final-answer");
    scenario.checks.must_contain = {"done"};
    const std::string cli =
        fake_cli(tmp_dir("final_answer"),
                 write_telemetry_script(
                     R"({"final_text":"wrong","tool_calls":[{"name":"read","status":"ok"}]})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("final answer") != std::string::npos);
}

TEST(binary_driver_checks_the_workspace) {
    Scenario scenario = read_scenario("e2e-workspace");
    scenario.expected_workspace = {{"files", {{"answer.txt", "done"}}}};
    const std::string cli =
        fake_cli(tmp_dir("workspace_check"),
                 write_telemetry_script(
                     R"({"final_text":"done","tool_calls":[{"name":"read","status":"ok"}]})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("workspace: missing file answer.txt") != std::string::npos);
}

TEST(binary_driver_checks_the_exit_code) {
    Scenario scenario = read_scenario("e2e-exit-code");
    const std::string cli =
        fake_cli(tmp_dir("exit_code"),
                 write_telemetry_script(
                     R"({"final_text":"done","tool_calls":[{"name":"read","status":"ok"}]})") +
                     "exit 3\n");
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("exit code") != std::string::npos);
    ASSERT(results[0].error.find('3') != std::string::npos);
}

TEST(binary_driver_checks_the_usage_floor) {
    Scenario scenario = read_scenario("e2e-usage");
    scenario.min_prompt_tokens = 10;
    const std::string cli =
        fake_cli(tmp_dir("usage_floor"),
                 write_telemetry_script(
                     R"({"final_text":"done","tool_calls":[{"name":"read","status":"ok"}],)"
                     R"("usage":{"prompt_tokens":1,"completion_tokens":1}})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("prompt tokens") != std::string::npos);
}

TEST(binary_driver_checks_tool_statuses) {
    Scenario scenario = read_scenario("e2e-tool-status");
    const std::string cli =
        fake_cli(tmp_dir("tool_status"),
                 write_telemetry_script(
                     R"({"final_text":"done","tool_calls":[{"name":"read","status":"error"}]})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("tool status") != std::string::npos);
}

TEST(binary_driver_keeps_failure_artifacts) {
    Scenario scenario = read_scenario("e2e-artifacts");
    scenario.checks.must_contain = {"done"};
    const std::string cli =
        fake_cli(tmp_dir("artifacts"),
                 write_telemetry_script(
                     R"({"final_text":"wrong","tool_calls":[{"name":"read","status":"ok"}]})"));
    bench::BinaryE2eOptions options;
    options.keep_failures = true;
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, options, err);
    ASSERT(!results[0].ok);
    ASSERT(!results[0].workspace.empty());
    ASSERT(fs::exists(results[0].workspace + "/telemetry.json"));
    ASSERT(fs::exists(results[0].workspace + "/requests.json"));
    ASSERT(fs::exists(results[0].workspace + "/out.txt"));
    std::error_code ec;
    fs::remove_all(results[0].workspace, ec);
}

TEST(scenario_setup_expands_root_and_marks_executables) {
    const std::string ws = tmp_dir("setup_root");
    const agent::json setup = agent::json::parse(R"({
        "files": {
            "conf/server.conf": "command=@ROOT@/tests/fixtures/mcp_echo\n",
            ".amber/plugins/fake/run.py": "#!/bin/sh\n"
        },
        "executables": [".amber/plugins/fake/run.py"]
    })");
    bench::materialize_setup_files(ws, setup);
    std::ifstream in(ws + "/conf/server.conf");
    const std::string conf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ASSERT(conf.find(fs::current_path().string() + "/tests/fixtures/mcp_echo") !=
           std::string::npos);
    ASSERT(access((ws + "/.amber/plugins/fake/run.py").c_str(), X_OK) == 0);
}

TEST(request_log_contract_checks) {
    auto request = [](const char* system, const char* tool) {
        bench::EndpointRequest request;
        request.path = "/v1/chat/completions";
        request.json = agent::json::parse(
            std::string(R"({"messages":[{"role":"system","content":")") + system +
            R"("},{"role":"user","content":"go"}],"tools":[{"type":"function","function":{"name":")" +
            tool + R"("}}]})");
        request.messages = bench::endpoint_messages(request.json);
        request.tools = request.json["tools"];
        return request;
    };

    const std::vector<bench::EndpointRequest> stable = {request("stable", "read"),
                                                        request("stable", "read")};
    std::string err;
    ASSERT(bench::check_request_log(
        agent::json::parse(R"({"system_prefix_stable": true})", nullptr, false), stable, err));
    ASSERT(err.empty());

    const std::vector<bench::EndpointRequest> drift = {request("one", "read"),
                                                       request("two", "read")};
    ASSERT(!bench::check_request_log(
        agent::json::parse(R"({"system_prefix_stable": true})", nullptr, false), drift, err));
    ASSERT(err.find("system prefix") != std::string::npos);
    ASSERT(err.find("request 2") != std::string::npos);

    ASSERT(bench::check_request_log(
        agent::json::parse(R"({"path": "/v1/chat/completions"})", nullptr, false), stable, err));
    ASSERT(!bench::check_request_log(
        agent::json::parse(R"({"path": "/v1/messages"})", nullptr, false), stable, err));
    ASSERT(err.find("path expected") != std::string::npos);
    ASSERT(err.find("/v1/messages") != std::string::npos);

    const std::vector<bench::EndpointRequest> forbidden = {request("stable", "read")};
    ASSERT(!bench::check_request_log(
        agent::json::parse(R"({"tools_exclude": ["read"]})", nullptr, false), forbidden, err));
    ASSERT(err.find("request 1") != std::string::npos);
    ASSERT(err.find("read") != std::string::npos);

    bench::EndpointRequest late = request("stable", "read");
    late.json["messages"].push_back({{"role", "system"}, {"content", "late"}});
    late.messages = bench::endpoint_messages(late.json);
    const std::vector<bench::EndpointRequest> late_system = {late};
    ASSERT(!bench::check_request_log(
        agent::json::parse(R"({"no_system_after_first": true})", nullptr, false), late_system,
        err));
    ASSERT(err.find("system message") != std::string::npos);
}

static std::string read_file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static int count_substr(const std::string& haystack, const std::string& needle) {
    int count = 0;
    for (std::size_t pos = 0; (pos = haystack.find(needle, pos)) != std::string::npos;
         pos += needle.size())
        ++count;
    return count;
}

TEST(binary_driver_resumes_a_session_across_processes) {
    const std::string dir = tmp_dir("resume_driver");
    const std::string argv_log = dir + "/argv.log";
    const std::string cli = fake_cli(
        dir, "printf '%s\\n' \"$*\" >> " + argv_log + "\n" +
                 write_telemetry_script(R"({"final_text":"PINEAPPLE","tool_calls":[],)"
                                        R"("usage":{"prompt_tokens":10,"completion_tokens":1}})"));
    Scenario scenario = read_scenario("e2e-resume-driver");
    scenario.session = "driver-session";
    scenario.resume = true;
    scenario.checks.must_contain = {"PINEAPPLE"};
    for (const char* prompt : {"first turn", "second turn"}) {
        bench::Turn turn;
        turn.prompt = prompt;
        turn.fake_replies.push_back({{"content", "PINEAPPLE"}});
        scenario.turns.push_back(std::move(turn));
    }
    scenario.fake_replies =
        agent::json::array({{{"content", "PINEAPPLE"}}, {{"content", "PINEAPPLE"}}});
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(results[0].ok);
    const std::string argv = read_file_text(argv_log);
    ASSERT_EQ(count_substr(argv, "--session driver-session"), 2);
    ASSERT_EQ(count_substr(argv, "--prompt first turn"), 1);
    ASSERT_EQ(count_substr(argv, "--prompt second turn"), 1);
}

TEST(binary_driver_sends_sigint_on_the_cancel_marker) {
    const std::string dir = tmp_dir("cancel_driver");
    write_file(
        dir + "/payload.json",
        R"({"exit_code":130,"final_text":"","tool_calls":[{"name":"bash","status":"error"}]})");
    const std::string cli =
        fake_cli(dir, "out=\n"
                      "while [ $# -gt 0 ]; do\n"
                      "  if [ \"$1\" = \"--json-out\" ]; then shift; out=\"$1\"; fi\n"
                      "  shift\n"
                      "done\n"
                      "trap 'cp " +
                          dir +
                          "/payload.json \"$out\"; exit 130' INT\n"
                          "printf '[tool] bash\\n' >&2\n"
                          "sleep 10\n");
    Scenario scenario = read_scenario("e2e-cancel-driver");
    scenario.cancel_marker = "[tool] bash";
    scenario.expected_exit_code = 130;
    scenario.allow_tools = true;
    agent::json bash = {{"id", "c1"},
                        {"type", "function"},
                        {"function", {{"name", "bash"}, {"arguments", "{\"command\":\"true\"}"}}}};
    scenario.fake_replies =
        agent::json::array({{{"tool_calls", agent::json::array({bash})}}, {{"content", "done"}}});
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT_EQ(err, "");
    ASSERT(results[0].ok);
    ASSERT_EQ(results[0].exit_code, 130);
}

TEST(binary_driver_fails_when_the_request_log_lacks_a_marker) {
    Scenario scenario = read_scenario("e2e-log-missing");
    scenario.request_log_contains = {"never-sent"};
    const std::string cli =
        fake_cli(tmp_dir("log_missing"),
                 write_telemetry_script(R"({"final_text":"done","tool_calls":[],)"
                                        R"("usage":{"prompt_tokens":10,"completion_tokens":1}})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("request log does not contain") != std::string::npos);
}

TEST(binary_driver_fails_below_the_compaction_floor) {
    Scenario scenario = read_scenario("e2e-compactions");
    scenario.min_compactions = 1;
    const std::string cli =
        fake_cli(tmp_dir("compaction_floor"),
                 write_telemetry_script(R"({"final_text":"done","tool_calls":[],)"
                                        R"("compactions":0,"usage":{"prompt_tokens":10,)"
                                        R"("completion_tokens":1}})"));
    std::string err;
    const std::vector<bench::BinaryE2eResult> results =
        bench::run_binary_scenarios({scenario}, cli, err);
    ASSERT(!results[0].ok);
    ASSERT(results[0].error.find("compactions") != std::string::npos);
}

TEST(scenario_loader_accepts_the_expanded_e2e_journeys) {
    for (const char* path :
         {"bench/scenarios/e2e/approval-allowed.json", "bench/scenarios/e2e/cancel-slow-tool.json",
          "bench/scenarios/e2e/session-resume.json",
          "bench/scenarios/e2e/subagent-worker-report.json",
          "bench/scenarios/e2e/compression-mid-task.json"}) {
        std::string err;
        const auto scenario = bench::load_scenario(path, err);
        ASSERT(scenario);
        ASSERT(err.empty());
    }
    std::string err;
    const auto resume = bench::load_scenario("bench/scenarios/e2e/session-resume.json", err);
    ASSERT(resume);
    ASSERT_EQ(resume->session, std::string("e2e-resume"));
    ASSERT(resume->resume);
    ASSERT_EQ(resume->turns.size(), 2u);
    const auto cancel = bench::load_scenario("bench/scenarios/e2e/cancel-slow-tool.json", err);
    ASSERT(cancel);
    ASSERT_EQ(cancel->cancel_marker, std::string("[tool] bash"));
    ASSERT_EQ(cancel->expected_exit_code, 130);
    ASSERT(cancel->cli_expected_workspace.is_object());
    ASSERT(cancel->cli_expected_workspace.contains("absent"));
    const auto compression =
        bench::load_scenario("bench/scenarios/e2e/compression-mid-task.json", err);
    ASSERT(compression);
    ASSERT_EQ(compression->context_size, 4096);
    ASSERT_EQ(compression->min_compactions, 1);
}

TEST(scenario_loader_rejects_bad_journey_fields) {
    const std::string dir = tmp_dir("journey_fields");
    const std::pair<const char*, const char*> cases[] = {
        {"resume_without_turns.json", R"("session": "s", "resume": true)"},
        {"resume_without_session.json", R"("resume": true, "turns": [{"prompt": "go"}] )"},
        {"session_empty.json", R"("session": "")"},
        {"resume_not_bool.json",
         R"("session": "s", "resume": "yes", "turns": [{"prompt": "go"}] )"},
        {"cancel_not_string.json", R"("cancel_marker": 7)"},
        {"log_contains_not_array.json", R"("request_log_contains": "x")"},
        {"log_contains_bad_item.json", R"("request_log_contains": [7])"},
        {"expected_tools_bad_item.json", R"("expected_tools": [7])"},
        {"cli_workspace_not_object.json", R"("cli_expected_workspace": 7)"},
        {"cli_workspace_bad_file.json",
         R"("cli_expected_workspace": {"files": {"a.txt": {"exact": 7}}})"},
    };
    for (const auto& [name, field] : cases) {
        const std::string path = dir + "/" + name;
        write_file(path, std::string(R"({"name": "bad", "suite": "e2e", "prompt": "go", )") +
                             field + "}");
        std::string err;
        ASSERT(!bench::load_scenario(path, err));
        ASSERT(!err.empty());
    }
}

// ── Closed-loop policy ──

static agent::json policy_json(const char* text) {
    return agent::json::parse(text, nullptr, false);
}

TEST(policy_state_machine_emits_a_tool_call_then_final) {
    const agent::json spec = policy_json(R"({
        "initial": "read",
        "max_transitions": 8,
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "done"},
            "done": {"final": "done"}
        }
    })");
    ASSERT(!spec.is_discarded());
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);

    std::vector<agent::Message> messages;
    std::vector<std::shared_ptr<agent::Tool>> tools;
    bench::PolicyContext context;
    context.messages = &messages;
    context.tools = &tools;

    const bench::PolicyReply first = policy->next(context);
    ASSERT_EQ(first.tool_calls.size(), 1u);
    ASSERT_EQ(first.tool_calls[0]["function"]["name"].get<std::string>(), std::string("read"));

    context.step = 1;
    context.last_tool_status = "ok";
    const bench::PolicyReply second = policy->next(context);
    ASSERT_EQ(second.tool_calls.size(), 0u);
    ASSERT_EQ(second.content, std::string("done"));
}

TEST(policy_client_retries_after_a_tool_error) {
    const agent::json spec = policy_json(R"({
        "initial": "read",
        "max_transitions": 12,
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "check"},
            "check": {"when": {"last_tool_status": "ok"}, "final": "done"}
        },
        "on_error": {"retry": 1, "next": "read"}
    })");
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);
    bench::PolicyClient client(std::move(policy));

    const agent::Message first = client.chat({}, {});
    ASSERT_EQ(first.tool_calls.size(), 1u);

    agent::Message failed;
    failed.role = "tool";
    failed.name = "read";
    failed.content = "[tool=read status=error meta={}]\nERROR: missing\n[end]";
    const agent::Message retry = client.chat({failed}, {});
    ASSERT_EQ(retry.tool_calls.size(), 1u);

    agent::Message ok;
    ok.role = "tool";
    ok.name = "read";
    ok.content = "[tool=read status=ok meta={}]\nhello\n[end]";
    const agent::Message final_message = client.chat({failed, ok}, {});
    ASSERT_EQ(final_message.tool_calls.size(), 0u);
    ASSERT_EQ(final_message.content, std::string("done"));
}

TEST(policy_rejects_malformed_specs) {
    const std::pair<const char*, const char*> cases[] = {
        {R"([])", "policy must be an object"},
        {R"({"states": {}})", "non-empty 'initial'"},
        {R"({"initial": "a"})", "non-empty 'states'"},
        {R"({"initial": "a", "states": {"a": {"final": "ok"}}, "max_transitions": 0})",
         "max_transitions"},
        {R"({"initial": "a", "states": {"a": {"final": "ok"}}, "on_error": 7})", "on_error"},
        {R"({"initial": "a", "states": {"a": {"final": "ok"}},
             "on_error": {"retry": -1}})",
         "on_error.retry"},
        {R"({"initial": "a", "states": {"a": {"final": "ok"}},
             "on_error": {"next": ""}})",
         "on_error.next"},
        {R"({"initial": "a", "states": {"a": {"final": "ok"}},
             "on_error": {"retry": 1}})",
         "on_error.next"},
        {R"({"initial": "a", "states": {"a": 7}})", "each state"},
        {R"({"initial": "a", "states": {"a": {}}})", "exactly one"},
        {R"({"initial": "a", "states": {"a": {"call": {}}}})", "call.tool"},
        {R"({"initial": "a", "states": {"a": {"call": {"tool": "read", "args": 7}}}})",
         "call.args"},
        {R"({"initial": "a", "states": {"a": {"final": 7}}})", "final"},
        {R"({"initial": "a", "states": {"a": {"final": "ok", "next": "b"}},
             "b": {"final": "ok"}})",
         "terminal"},
        {R"({"initial": "a", "states": {"a": {"call": {"tool": "read"}}}})", "call state needs"},
        {R"({"initial": "a", "states": {"a": {"final": "ok", "when": {"mood": "x"}}}})",
         "unknown condition"},
        {R"({"initial": "a", "states": {"a": {"final": "ok", "when": {"step": "x"}}}})",
         "condition 'step'"},
        {R"({"initial": "a", "states": {"a": {"final": "ok", "when": {"always": 1}}}})",
         "condition 'always'"},
        {R"({"initial": "missing", "states": {"a": {"final": "ok"}}})", "unknown initial"},
        {R"({"initial": "a", "states": {"a": {"call": {"tool": "read"}, "next": "a"}},
             "on_error": {"next": "missing"}})",
         "on_error points"},
        {R"({"initial": "a", "states": {"a": {"call": {"tool": "read"}, "next": "a"}}})",
         "no reachable terminal"},
    };
    for (const auto& [text, expected] : cases) {
        const agent::json spec = policy_json(text);
        ASSERT(!spec.is_discarded());
        std::string err;
        const auto policy = bench::make_state_machine_policy(spec, err);
        ASSERT(!policy);
        ASSERT(err.find(expected) != std::string::npos);
    }
}

TEST(policy_fail_state_is_non_retryable) {
    const agent::json spec = policy_json(R"({
        "initial": "stop",
        "states": {"stop": {"fail": "deliberate stop"}}
    })");
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);
    std::vector<agent::Message> messages;
    std::vector<std::shared_ptr<agent::Tool>> tools;
    bench::PolicyContext context;
    context.messages = &messages;
    context.tools = &tools;
    const bench::PolicyReply reply = policy->next(context);
    ASSERT(reply.tool_calls.empty());
    ASSERT_EQ(reply.error, std::string("deliberate stop"));
    ASSERT(!reply.retryable);
}

TEST(policy_conditions_cover_name_result_and_step) {
    const agent::json spec = policy_json(R"({
        "initial": "check",
        "states": {
            "check": {
                "when": {"last_tool_name": "read", "last_result_contains": "hello", "step": 1},
                "final": "matched"
            }
        }
    })");
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);
    std::vector<agent::Message> messages;
    std::vector<std::shared_ptr<agent::Tool>> tools;
    bench::PolicyContext context;
    context.messages = &messages;
    context.tools = &tools;
    context.step = 1;
    context.last_tool_name = "read";
    context.last_tool_result = "hello world";
    ASSERT_EQ(policy->next(context).content, std::string("matched"));
}

TEST(policy_client_throws_a_policy_failure) {
    const agent::json spec = policy_json(R"({
        "initial": "stop",
        "states": {"stop": {"fail": "no plan"}}
    })");
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);
    bench::PolicyClient client(std::move(policy));
    bool threw = false;
    try {
        client.chat({}, {});
    } catch (const agent::ApiError& error) {
        threw = true;
        ASSERT(std::string(error.what()).find("no plan") != std::string::npos);
    }
    ASSERT(threw);
}

TEST(policy_client_stream_dropout_is_reported) {
    class DroppingPolicy : public bench::Policy {
    public:
        bench::PolicyReply next(const bench::PolicyContext&) override {
            bench::PolicyReply reply;
            reply.drop_after_chunks = 1;
            reply.chunk_delta = "x";
            return reply;
        }
    };
    bench::PolicyClient client(std::make_unique<DroppingPolicy>());
    bool threw = false;
    try {
        client.chat_stream({}, {}, [](const agent::StreamChunk&) {});
    } catch (const agent::ApiError& error) {
        threw = true;
        ASSERT(std::string(error.what()).find("dropout") != std::string::npos);
    }
    ASSERT(threw);
}

TEST(policy_rejects_an_unknown_next_state) {
    const agent::json spec = policy_json(R"({
        "initial": "read",
        "states": {
            "read": {"call": {"tool": "read", "args": {}}, "next": "missing"}
        }
    })");
    std::string err;
    const auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(!policy);
    ASSERT(err.find("unknown") != std::string::npos);
}

TEST(policy_rejects_an_unbounded_cycle) {
    const agent::json spec = policy_json(R"({
        "initial": "a",
        "states": {
            "a": {"call": {"tool": "read", "args": {}}, "next": "b"},
            "b": {"call": {"tool": "read", "args": {}}, "when": {"always": false}, "next": "a"},
            "done": {"final": "done"}
        },
        "on_error": {"next": "done"}
    })");
    std::string err;
    const auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(!policy);
    ASSERT(err.find("cycle") != std::string::npos);
}

TEST(policy_stops_at_the_transition_cap) {
    const agent::json spec = policy_json(R"({
        "initial": "a",
        "max_transitions": 2,
        "states": {
            "a": {"call": {"tool": "read", "args": {}}, "when": {"always": true}, "next": "a"},
            "done": {"final": "done"}
        },
        "on_error": {"next": "done"}
    })");
    std::string err;
    auto policy = bench::make_state_machine_policy(spec, err);
    ASSERT(policy);
    std::vector<agent::Message> messages;
    std::vector<std::shared_ptr<agent::Tool>> tools;
    bench::PolicyContext context;
    context.messages = &messages;
    context.tools = &tools;
    ASSERT_EQ(policy->next(context).tool_calls.size(), 1u);
    ASSERT_EQ(policy->next(context).tool_calls.size(), 1u);
    const bench::PolicyReply capped = policy->next(context);
    ASSERT(capped.tool_calls.empty());
    ASSERT(capped.error.find("transition") != std::string::npos);
}

TEST(policy_stream_and_buffered_agree) {
    const agent::json spec = policy_json(R"({
        "initial": "done",
        "states": {"done": {"final": "same"}}
    })");
    std::string err;
    auto buffered_policy = bench::make_state_machine_policy(spec, err);
    auto streamed_policy = bench::make_state_machine_policy(spec, err);
    ASSERT(buffered_policy);
    ASSERT(streamed_policy);
    bench::PolicyClient buffered(std::move(buffered_policy));
    bench::PolicyClient streamed(std::move(streamed_policy));

    const agent::Message a = buffered.chat({}, {});
    std::string seen;
    const agent::Message b = streamed.chat_stream(
        {}, {}, [&seen](const agent::StreamChunk& chunk) { seen += chunk.delta; });
    ASSERT_EQ(a.content, b.content);
    ASSERT_EQ(seen, b.content);
}

TEST(policy_scenario_recovers_from_a_missing_file) {
    Scenario scenario;
    scenario.name = "policy-recover";
    scenario.suite = "tools";
    scenario.prompt = "read a.txt";
    scenario.setup = {{"files", {{"a.txt", "hello"}}}};
    scenario.policy = policy_json(R"({
        "initial": "read_bad",
        "max_transitions": 12,
        "states": {
            "read_bad": {"call": {"tool": "read", "args": {"path": "missing.txt"}},
                          "next": "check"},
            "check": {"when": {"last_tool_status": "ok"}, "final": "done"},
            "read_good": {"call": {"tool": "read", "args": {"path": "a.txt"}},
                           "next": "check"}
        },
        "on_error": {"retry": 1, "next": "read_good"}
    })");
    scenario.oracle.push_back({"read", {{"path", "a.txt"}}});
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    const std::vector<bench::ScenarioReport> reports = bench::run_scenarios({scenario}, opts, meta);
    ASSERT_EQ(reports.size(), 1u);
    ASSERT(reports[0].kpi.success);
    ASSERT(reports[0].failures.empty());
}

TEST(workspace_check_matches_exact_contains_regex_absent_and_diff) {
    const std::string dir = tmp_dir("workspace_expectations");
    write_file(dir + "/answer.txt", "amber\n");
    write_file(dir + "/notes.txt", "hello world\n");
    write_file(dir + "/regex.txt", "world\n");

    Scenario scenario;
    scenario.setup = {{"files", {{"answer.txt", "old\n"}}}};
    scenario.expected_workspace = policy_json(R"({
        "files": {
            "answer.txt": {"exact": "amber\n"},
            "notes.txt": {"contains": "hello"},
            "regex.txt": {"regex": "wor.*"}
        },
        "absent": ["scratch.tmp"],
        "diff_contains": {"answer.txt": ["-old", "+amber"]}
    })");
    ASSERT(bench::check_expected_workspace(scenario, dir).empty());

    write_file(dir + "/answer.txt", "wrong\n");
    const std::vector<std::string> failures = bench::check_expected_workspace(scenario, dir);
    ASSERT(!failures.empty());
    ASSERT(std::find(failures.begin(), failures.end(),
                     "workspace: answer.txt does not match exact content") != failures.end());
}

TEST(long_horizon_wrong_edit_is_named_in_the_workspace_diff) {
    const std::string ws = tmp_dir("long_horizon_wrong");
    const std::string stub = "std::string upper_text(const std::string& text) { return text; }\n";
    write_file(ws + "/text.cpp", stub);
    const auto scenario = [&] {
        bench::Scenario s;
        s.setup = {{"files", {{"text.cpp", stub}}}};
        s.expected_workspace = {{"diff_contains", {{"text.cpp", {"std::toupper"}}}}};
        return s;
    }();
    const std::vector<std::string> failures = bench::check_expected_workspace(scenario, ws);
    ASSERT(!failures.empty());
    ASSERT(failures[0].find("text.cpp") != std::string::npos);
}

TEST(workspace_check_reports_missing_absent_and_diff_failures) {
    const std::string dir = tmp_dir("workspace_failures");
    write_file(dir + "/a.txt", "no match\n");
    write_file(dir + "/b.txt", "plain\n");
    write_file(dir + "/extra.txt", "unexpected\n");
    write_file(dir + "/c.txt", "old\n");
    Scenario scenario;
    scenario.setup = {{"files", {{"c.txt", "old\n"}}}};
    scenario.expected_workspace = policy_json(R"({
        "files": {
            "missing.txt": {"exact": "x"},
            "a.txt": {"contains": "needle"},
            "b.txt": {"regex": "z+"}
        },
        "absent": ["extra.txt"],
        "diff_contains": {"c.txt": ["+new"], "d.txt": ["+x"]}
    })");
    const std::vector<std::string> failures = bench::check_expected_workspace(scenario, dir);
    ASSERT(failures.size() >= 6);
}

TEST(workspace_failure_fails_the_scenario) {
    Scenario scenario;
    scenario.name = "workspace-failure";
    scenario.suite = "policy";
    scenario.prompt = "read a.txt";
    scenario.setup = {{"files", {{"a.txt", "hello\n"}}}};
    scenario.policy = policy_json(R"({
        "initial": "read",
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "done"},
            "done": {"final": "done"}
        }
    })");
    scenario.expected_workspace = policy_json(R"({"files": {"a.txt": {"exact": "wrong\n"}}})");
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    const std::vector<bench::ScenarioReport> reports = bench::run_scenarios({scenario}, opts, meta);
    ASSERT_EQ(reports.size(), 1u);
    ASSERT(!reports[0].kpi.success);
    ASSERT(std::find(reports[0].failures.begin(), reports[0].failures.end(),
                     "workspace: a.txt does not match exact content") != reports[0].failures.end());
}

TEST(scenario_fault_is_injected_through_the_agent_run) {
    Scenario scenario;
    scenario.name = "fault-run";
    scenario.suite = "policy";
    scenario.prompt = "read a.txt";
    scenario.setup = {{"files", {{"a.txt", "hello\n"}}}};
    scenario.policy = policy_json(R"({
        "initial": "read",
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "done"},
            "done": {"final": "done"}
        }
    })");
    scenario.faults.push_back(policy_json(R"({"at_request": 1, "kind": "http_500"})"));
    scenario.oracle.push_back({"read", {{"path", "a.txt"}}});
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    bench::RunMeta meta;
    const std::vector<bench::ScenarioReport> reports = bench::run_scenarios({scenario}, opts, meta);
    ASSERT_EQ(reports.size(), 1u);
    ASSERT(reports[0].kpi.success);
    ASSERT(reports[0].kpi.retries >= 1);
}

TEST(scenario_contract_failure_fails_the_run) {
    Scenario scenario;
    scenario.name = "contract-run";
    scenario.suite = "policy";
    scenario.prompt = "read a.txt";
    scenario.setup = {{"files", {{"a.txt", "hello\n"}}}};
    scenario.policy = policy_json(R"({
        "initial": "read",
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "done"},
            "done": {"final": "done"}
        }
    })");
    scenario.request_contract = policy_json(R"({"tools_exclude": ["read"]})");

    bench::RunOptions opts;
    bench::RunMeta meta;
    const std::vector<bench::ScenarioReport> reports = bench::run_scenarios({scenario}, opts, meta);
    std::cerr << "contract success=" << reports[0].kpi.success << " failures=";
    for (const auto& failure : reports[0].failures)
        std::cerr << "[" << failure << "]";
    std::cerr << "\n";
    ASSERT_EQ(reports.size(), 1u);
    ASSERT(!reports[0].kpi.success);
    bool found = false;
    for (const std::string& failure : reports[0].failures)
        if (failure.find("request contract") != std::string::npos)
            found = true;
    ASSERT(found);
}

TEST(scenario_loader_rejects_invalid_workspace_and_contract_fields) {
    const std::string dir = tmp_dir("scenario_assertions");
    write_file(dir + "/bad_workspace.json", R"({
        "name": "bad-workspace", "suite": "tools", "prompt": "go",
        "expected_workspace": {"files": {"../escape.txt": {"exact": "x"}}}
    })");
    write_file(dir + "/bad_contract.json", R"({
        "name": "bad-contract", "suite": "tools", "prompt": "go",
        "request_contract": {"tools_include": 7}
    })");
    write_file(dir + "/bad_fault.json", R"({
        "name": "bad-fault", "suite": "tools", "prompt": "go",
        "faults": [{"at_request": 1, "kind": "meteor"}]
    })");
    for (const char* name : {"bad_workspace.json", "bad_contract.json", "bad_fault.json"}) {
        std::string err;
        ASSERT(!bench::load_scenario(dir + "/" + name, err));
        ASSERT(!err.empty());
    }
}

TEST(contract_client_rejects_prefix_drift_and_missing_tools) {
    auto fake = std::make_unique<bench::FakeClient>();
    bench::BenchReply first;
    first.content = "one";
    bench::BenchReply second;
    second.content = "two";
    fake->script.push_back(std::move(first));
    fake->script.push_back(std::move(second));
    auto client = std::make_unique<bench::ContractClient>(
        std::move(fake),
        policy_json(R"({"system_prefix_stable": true, "tools_include": ["read"]})"));

    agent::Message system;
    system.role = "system";
    system.content = "stable";
    std::vector<std::shared_ptr<agent::Tool>> tools;
    tools.push_back(agent::make_read_tool());
    ASSERT_EQ(client->chat({system}, tools).content, std::string("one"));

    system.content = "drifted";
    bool threw = false;
    try {
        client->chat({system}, tools);
    } catch (const std::runtime_error& error) {
        threw = true;
        ASSERT(std::string(error.what()).find("prefix") != std::string::npos);
    }
    ASSERT(threw);

    auto missing = std::make_unique<bench::ContractClient>(
        std::make_unique<bench::FakeClient>(), policy_json(R"({"tools_include": ["read"]})"));
    threw = false;
    try {
        missing->chat({system}, {});
    } catch (const std::runtime_error& error) {
        threw = true;
        ASSERT(std::string(error.what()).find("missing required tool") != std::string::npos);
    }
    ASSERT(threw);
}

TEST(contract_client_rejects_a_system_message_after_the_first_block) {
    auto client = std::make_unique<bench::ContractClient>(
        std::make_unique<bench::FakeClient>(), policy_json(R"({"no_system_after_first": true})"));
    agent::Message system;
    system.role = "system";
    system.content = "first";
    agent::Message user;
    user.role = "user";
    user.content = "hello";
    agent::Message late = system;
    late.content = "late";
    bool threw = false;
    try {
        client->chat({system, user, late}, {});
    } catch (const std::runtime_error& error) {
        threw = true;
        ASSERT(std::string(error.what()).find("after the first") != std::string::npos);
    }
    ASSERT(threw);
}

TEST(fault_client_injects_retryable_and_empty_faults) {
    auto retry = std::make_unique<bench::FaultClient>(
        std::make_unique<bench::FakeClient>(),
        std::vector<agent::json>{policy_json(R"({"at_request": 1, "kind": "http_429"})")});
    bool threw = false;
    try {
        retry->chat({}, {});
    } catch (const agent::ApiError& error) {
        threw = true;
        ASSERT_EQ(error.status, 429);
        ASSERT(error.retryable);
    }
    ASSERT(threw);

    auto empty = std::make_unique<bench::FaultClient>(
        std::make_unique<bench::FakeClient>(),
        std::vector<agent::json>{policy_json(R"({"at_request": 1, "kind": "empty_reply"})")});
    ASSERT_EQ(empty->chat({}, {}).content, std::string());
}

TEST(fault_client_covers_status_disconnect_and_malformed) {
    const std::pair<const char*, long> cases[] = {
        {"http_429", 429}, {"http_500", 500}, {"disconnect", 0}, {"malformed_json", 0}};
    for (const auto& [kind, status] : cases) {
        auto client = std::make_unique<bench::FaultClient>(
            std::make_unique<bench::FakeClient>(),
            std::vector<agent::json>{agent::json::parse(
                std::string("{\"at_request\": 1, \"kind\": \"") + kind + "\"}", nullptr, false)});
        bool threw = false;
        try {
            client->chat({}, {});
        } catch (const agent::ApiError& error) {
            threw = true;
            ASSERT_EQ(error.status, status);
        }
        ASSERT(threw);
    }
}

TEST(fault_client_streams_then_drops) {
    auto client = std::make_unique<bench::FaultClient>(
        std::make_unique<bench::FakeClient>(),
        std::vector<agent::json>{
            policy_json(R"({"at_request": 1, "kind": "stream_drop", "after_chunks": 2})")});
    int chunks = 0;
    bool threw = false;
    try {
        client->chat_stream({}, {}, [&chunks](const agent::StreamChunk&) { ++chunks; });
    } catch (const agent::ApiError& error) {
        threw = true;
        ASSERT(error.retryable);
    }
    ASSERT(threw);
    ASSERT_EQ(chunks, 2);
}

TEST(scenario_loader_rejects_malformed_assertions) {
    const std::string dir = tmp_dir("malformed_assertions");
    const char* cases[] = {
        R"({"expected_workspace": 7})",
        R"({"expected_workspace": {"files": 7}})",
        R"({"expected_workspace": {"files": {"../escape.txt": "x"}}})",
        R"({"expected_workspace": {"files": {"a.txt": 7}}})",
        R"({"expected_workspace": {"files": {"a.txt": {"exact": 7}}}})",
        R"({"expected_workspace": {"files": {"a.txt": {"contains": 7}}}})",
        R"({"expected_workspace": {"files": {"a.txt": {"regex": 7}}}})",
        R"({"expected_workspace": {"files": {"a.txt": {"regex": "["}}}})",
        R"({"expected_workspace": {"files": {"a.txt": {}}}})",
        R"({"expected_workspace": {"files": {"a.txt": {"exact": "x", "contains": "y"}}}})",
        R"({"expected_workspace": {"absent": 7}})",
        R"({"expected_workspace": {"absent": [7]}})",
        R"({"expected_workspace": {"diff_contains": 7}})",
        R"({"expected_workspace": {"diff_contains": {"a.txt": "x"}}})",
        R"({"expected_workspace": {"diff_contains": {"a.txt": [7]}}})",
        R"({"expected_workspace": {"diff_contains": {"../a.txt": ["x"]}}})",
        R"({"expected_workspace": {"unknown": true}})",
        R"({"request_contract": 7})",
        R"({"request_contract": {"system_prefix_stable": "yes"}})",
        R"({"request_contract": {"tools_include": 7}})",
        R"({"request_contract": {"tools_include": [7]}})",
        R"({"request_contract": {"cache_breakpoints": -1}})",
        R"({"request_contract": {"mood": true}})",
        R"({"faults": 7})",
        R"({"faults": [7]})",
        R"({"faults": [{"at_request": 0, "kind": "http_500"}]})",
        R"({"faults": [{"at_request": 1, "kind": "meteor"}]})",
        R"({"faults": [{"at_request": 1, "kind": "stream_drop", "after_chunks": 0}]})",
        R"({"faults": [{"at_request": 1}]})",
    };
    int index = 0;
    for (const char* body : cases) {
        const std::string path = dir + "/case-" + std::to_string(index++) + ".json";
        write_file(path, std::string(R"({"name": "bad", "suite": "tools", "prompt": "go", )") +
                             std::string(body).substr(1));
        std::string err;
        ASSERT(!bench::load_scenario(path, err));
    }
}
TEST(policy_zoo_discriminates_and_matches_expectations) {
    std::string err;
    const auto scenario = bench::load_scenario("bench/scenarios/policy/zoo.json", err);
    ASSERT(scenario);

    std::vector<bench::PolicyMatrixRow> rows;
    for (const std::string& name : bench::policy_zoo_names()) {
        bench::RunOptions opts;
        opts.policy_name = name;
        bench::RunMeta meta;
        const std::vector<bench::ScenarioReport> reports =
            bench::run_scenarios({*scenario}, opts, meta);
        ASSERT_EQ(reports.size(), 1u);
        bench::PolicyMatrixRow row;
        row.scenario = reports[0].name;
        row.policy = name;
        row.success = reports[0].kpi.success;
        row.score = reports[0].score.total;
        row.recoveries = reports[0].kpi.recoveries;
        row.tool_failures = reports[0].kpi.tool_failures;
        row.failures = reports[0].failures;
        rows.push_back(std::move(row));
    }

    std::map<std::string, bench::PolicyMatrixRow> by_policy;
    for (const bench::PolicyMatrixRow& row : rows)
        by_policy[row.policy] = row;
    ASSERT(by_policy["planner"].success);
    ASSERT(by_policy["retrier"].success);
    ASSERT(by_policy["wrong_tool"].success);
    ASSERT(!by_policy["lazy"].success);
    ASSERT(!by_policy["hallucinator"].success);
    ASSERT(!by_policy["quitter"].success);
    ASSERT(!by_policy["over_eager"].success);
    ASSERT(by_policy["retrier"].tool_failures >= 1);
    ASSERT(by_policy["planner"].score > by_policy["lazy"].score);
    ASSERT(by_policy["wrong_tool"].score < by_policy["planner"].score);

    std::string check_err;
    ASSERT(bench::check_policy_expectations("bench/policies/expectations.json", rows, check_err));
    ASSERT(check_err.empty());
}

TEST(policy_zoo_rejects_unknown_members_and_bad_expectations) {
    const std::string dir = tmp_dir("policy_expectations");
    std::string err;
    Scenario scenario;
    ASSERT(!bench::make_policy_zoo_member("unknown", scenario, err));
    ASSERT(err.find("unknown") != std::string::npos);

    bench::PolicyMatrixRow row;
    row.scenario = "zoo";
    row.policy = "planner";
    row.success = true;
    row.score = 100.0;
    row.failures = {"oracle not matched"};
    const std::vector<bench::PolicyMatrixRow> rows = {row};

    const std::pair<const char*, const char*> cases[] = {
        {"missing.json", ""},
        {"bad.json", "not json"},
        {"no_scenario.json", R"({"scenarios": {}})"},
        {"no_policy.json", R"({"scenarios": {"zoo": {"policies": {}}}})"},
        {"success.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"success": false}}}}})"},
        {"min_score.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"min_score": 101}}}}})"},
        {"max_score.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"max_score": 99}}}}})"},
        {"recoveries.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"min_recoveries": 1}}}}})"},
        {"tool_failures.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"min_tool_failures": 1}}}}})"},
        {"reason.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"reason_contains": "checks"}}}}})"},
        {"reason_array.json",
         R"({"scenarios": {"zoo": {"policies": {"planner": {"reason_contains": ["checks"]}}}}})"},
    };
    for (const auto& [name, text] : cases) {
        const std::string path = dir + "/" + name;
        if (*text)
            write_file(path, text);
        std::string check_err;
        ASSERT(!bench::check_policy_expectations(path, rows, check_err));
        ASSERT(!check_err.empty());
    }

    write_file(dir + "/ok.json",
               R"({"scenarios": {"zoo": {"policies": {"planner": {"success": true,
               "min_score": 90, "max_score": 100, "reason_contains": "oracle"}}}}})");
    std::string check_err;
    ASSERT(bench::check_policy_expectations(dir + "/ok.json", rows, check_err));
    ASSERT(check_err.empty());
}

// ── Provider trace replay ──

TEST(trace_loader_accepts_the_committed_traces) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator("bench/traces")) {
        if (entry.path().extension() != ".json")
            continue;
        const std::string path = entry.path().string();
        std::string err;
        const auto trace = bench::load_trace(path, err);
        ASSERT(trace);
        ASSERT(err.empty());
        ASSERT_EQ(trace->schema, 1);
        ASSERT(!trace->exchanges.empty());
        ASSERT(!trace->source.empty());
        ASSERT(trace->redaction == "clean" || trace->redaction == "redacted");
        ++count;
    }
    ASSERT(count >= 20u);
}

// Every committed fixture is replayed through the responder, not just loaded:
// a body the loader accepts but the wire layer cannot serve is still a broken
// fixture. Requests are synthesized per dialect from the match spec, so the
// corpus does not need twenty hand-written scenarios.
agent::json synthesize_trace_request(const bench::Trace& trace,
                                     const bench::TraceExchange& exchange) {
    const bool anthropic = trace.dialect == "anthropic";
    const bool gemini = trace.dialect == "gemini";
    std::vector<std::string> roles = exchange.match.roles;
    agent::json body = agent::json::object();
    if (!roles.empty() && roles.front() == "system" && (anthropic || gemini)) {
        if (anthropic) {
            body["system"] = exchange.match.system;
        } else {
            agent::json part = agent::json::object();
            part["text"] = exchange.match.system;
            agent::json parts = agent::json::array();
            parts.push_back(std::move(part));
            body["systemInstruction"] = agent::json{{"parts", std::move(parts)}};
        }
        roles.erase(roles.begin());
    }
    agent::json turns = agent::json::array();
    for (const std::string& role : roles) {
        agent::json turn = agent::json::object();
        if (gemini) {
            agent::json part = agent::json::object();
            part["text"] = "go";
            agent::json parts = agent::json::array();
            parts.push_back(std::move(part));
            turn["role"] = role;
            turn["parts"] = std::move(parts);
        } else {
            turn["role"] = role;
            turn["content"] = role == "system" ? exchange.match.system : "go";
        }
        turns.push_back(std::move(turn));
    }
    body[gemini ? "contents" : "messages"] = std::move(turns);
    if (!exchange.match.tools.empty()) {
        agent::json tools = agent::json::array();
        for (const std::string& name : exchange.match.tools) {
            agent::json tool = agent::json::object();
            if (anthropic) {
                tool["name"] = name;
            } else if (gemini) {
                agent::json declaration = agent::json{{"name", name}};
                agent::json declarations = agent::json::array();
                declarations.push_back(std::move(declaration));
                tool["functionDeclarations"] = std::move(declarations);
            } else {
                tool["type"] = "function";
                tool["function"] = agent::json{{"name", name}};
            }
            tools.push_back(std::move(tool));
        }
        body["tools"] = std::move(tools);
    }
    return body;
}

TEST(trace_corpus_replays_every_fixture) {
    std::size_t exchanges = 0;
    for (const auto& entry : fs::directory_iterator("bench/traces")) {
        if (entry.path().extension() != ".json")
            continue;
        const std::string path = entry.path().string();
        std::string err;
        const auto trace = bench::load_trace(path, err);
        ASSERT(trace);
        bench::TraceResponder responder(*trace, bench::TraceMode::Shape, path);
        for (const bench::TraceExchange& exchange : trace->exchanges) {
            bench::EndpointRequest request;
            request.path = exchange.match.path;
            request.stream = exchange.match.stream;
            request.json = synthesize_trace_request(*trace, exchange);
            request.messages = bench::endpoint_messages(request.json);
            const bench::EndpointReply reply = responder.respond(request);
            ASSERT_EQ(reply.status, exchange.response.status);
            ASSERT_EQ(reply.content_type, exchange.response.content_type);
            ASSERT_EQ(reply.body, exchange.response.body);
            ASSERT(!responder.failed());
            ++exchanges;
        }
        ASSERT(responder.finish(err));
        ASSERT(err.empty());
    }
    ASSERT(exchanges >= 20u);
}

TEST(trace_loader_rejects_malformed_traces) {
    const std::string dir = tmp_dir("trace_loader");
    const std::pair<const char*, const char*> cases[] = {
        {"empty.json", R"({})"},
        {"schema_string.json", R"({"schema": "1"})"},
        {"schema_version.json", R"({"schema": 2, "dialect": "openai"})"},
        {"unknown_dialect.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "carrier-pigeon", "exchanges": []})"},
        {"no_exchanges.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": []})"},
        {"exchanges_object.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": {}})"},
        {"missing_response.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"match": {}}]})"},
        {"missing_body.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {}}]})"},
        {"body_not_string.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {"body": 7}}]})"},
        {"empty_body.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {"body": ""}}]})"},
        {"bad_status.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {"body": "{}", "status": 42}}]})"},
        {"unknown_match.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"match": {"mood": "happy"}, "response": {"body": "{}"}}]})"},
        {"bad_roles.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"match": {"roles": [7]}, "response": {"body": "{}"}}]})"},
        {"bad_tools.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"match": {"tools": 7}, "response": {"body": "{}"}}]})"},
        {"bad_stream.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"match": {"stream": "yes"}, "response": {"body": "{}"}}]})"},
        {"bad_request.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"request": 7, "response": {"body": "{}"}}]})"},
        {"duplicate_id.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [
              {"id": "same", "response": {"body": "{}"}},
              {"id": "same", "response": {"body": "{}"}}]})"},
        {"invalid_json_body.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {"body": "{bad"}}]})"},
        {"unknown_response.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response": {"body": "{}", "mood": 1}}]})"},
        {"sse_no_data.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response":
              {"content_type": "text/event-stream", "body": "event: ping\n\n"}}]})"},
        {"sse_unterminated.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response":
              {"content_type": "text/event-stream", "body": "data: {}\n"}}]})"},
        {"sse_bad_field.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response":
              {"content_type": "text/event-stream", "body": "nonsense\n\ndata: {}\n\n"}}]})"},
        {"sse_bad_json.json",
         R"({"schema": 1, "source": "test", "redaction": "clean", "dialect": "openai", "exchanges": [{"response":
              {"content_type": "text/event-stream", "body": "data: {bad\n\n"}}]})"},
        {"missing_source.json",
         R"({"schema": 1, "dialect": "openai", "redaction": "clean",
              "exchanges": [{"response": {"body": "{}"}}]})"},
        {"empty_source.json",
         R"({"schema": 1, "dialect": "openai", "source": "", "redaction": "clean",
              "exchanges": [{"response": {"body": "{}"}}]})"},
        {"source_not_string.json",
         R"({"schema": 1, "dialect": "openai", "source": 7, "redaction": "clean",
              "exchanges": [{"response": {"body": "{}"}}]})"},
        {"missing_redaction.json",
         R"({"schema": 1, "dialect": "openai", "source": "test",
              "exchanges": [{"response": {"body": "{}"}}]})"},
        {"bad_redaction.json",
         R"({"schema": 1, "dialect": "openai", "source": "test", "redaction": "maybe",
              "exchanges": [{"response": {"body": "{}"}}]})"},
        {"redaction_not_string.json",
         R"({"schema": 1, "dialect": "openai", "source": "test", "redaction": true,
              "exchanges": [{"response": {"body": "{}"}}]})"},
    };
    for (const auto& [name, body] : cases) {
        const std::string path = dir + "/" + name;
        write_file(path, body);
        std::string err;
        ASSERT(!bench::load_trace(path, err));
        ASSERT(!err.empty());
        ASSERT(err.find(name) != std::string::npos);
    }
}

TEST(trace_strict_reports_the_first_drifted_field) {
    bench::Trace trace;
    trace.schema = 1;
    trace.provider = "openai";
    trace.dialect = "openai";
    bench::TraceExchange exchange;
    exchange.id = "strict";
    exchange.match.path = "/v1/chat/completions";
    exchange.match.roles = {"system", "user"};
    exchange.match.tools = {"read"};
    exchange.match.system = "You are amber.";
    exchange.request = agent::json::parse(R"({
        "model": "fake",
        "messages": [
            {"role": "system", "content": "You are amber."},
            {"role": "user", "content": "Read a.txt."}
        ],
        "tools": [{"type": "function", "function": {"name": "read"}}]
    })");
    exchange.response.body = R"({"ok":true})";
    trace.exchanges.push_back(exchange);
    exchange.id = "strict-2";
    trace.exchanges.push_back(exchange);

    bench::TraceResponder responder(trace, bench::TraceMode::Strict, "strict.json");
    bench::EndpointRequest request;
    request.path = "/v1/chat/completions";
    request.json = exchange.request;
    request.messages = bench::endpoint_messages(request.json);
    request.tools = request.json["tools"];
    ASSERT_EQ(responder.respond(request).body, std::string(R"({"ok":true})"));
    ASSERT(!responder.failed());

    request.json["messages"][1]["content"] = "Read b.txt.";
    request.messages = bench::endpoint_messages(request.json);
    responder.respond(request);
    ASSERT(responder.failed());
    ASSERT(responder.error().find("messages[1].content") != std::string::npos);
    ASSERT(responder.error().find("strict.json") != std::string::npos);
    ASSERT(responder.error().find("exchange 1") != std::string::npos);
}

TEST(trace_strict_rejects_a_tampered_system_prompt) {
    bench::Trace trace;
    trace.schema = 1;
    trace.dialect = "openai";
    bench::TraceExchange exchange;
    exchange.match.path = "/v1/chat/completions";
    exchange.match.system = "You are amber.";
    exchange.response.body = R"({"ok":true})";
    trace.exchanges.push_back(exchange);

    bench::TraceResponder responder(trace, bench::TraceMode::Strict, "system.json");
    bench::EndpointRequest request;
    request.path = "/v1/chat/completions";
    request.json = agent::json::parse(R"({
        "messages": [
            {"role": "system", "content": "You are a different assistant."},
            {"role": "user", "content": "go"}
        ]
    })");
    request.messages = bench::endpoint_messages(request.json);
    responder.respond(request);
    ASSERT(responder.failed());
    ASSERT(responder.error().find("system") != std::string::npos);
    ASSERT(responder.error().find("system.json") != std::string::npos);
}

TEST(trace_shape_tolerates_a_prompt_edit_but_asserts_roles_and_tools) {
    std::string err;
    const auto trace = bench::load_trace("bench/traces/openai-read.json", err);
    ASSERT(trace);
    bench::TraceResponder responder(*trace, bench::TraceMode::Shape,
                                    "bench/traces/openai-read.json");
    bench::EndpointRequest request;
    request.path = "/v1/chat/completions";
    request.json = agent::json::parse(R"({
        "messages": [
            {"role": "system", "content": "Your name is **Amber** — rewritten tail."},
            {"role": "user", "content": "a completely rewritten prompt"}
        ],
        "tools": [{"type": "function", "function": {"name": "read"}}]
    })");
    request.messages = bench::endpoint_messages(request.json);
    request.tools = request.json["tools"];
    ASSERT_EQ(responder.respond(request).status, 200);
    ASSERT(!responder.failed());

    bench::EndpointRequest no_tools = request;
    no_tools.tools = agent::json::array();
    responder.respond(no_tools);
    ASSERT(responder.failed());
    ASSERT(responder.error().find("tool") != std::string::npos);
}

TEST(trace_shape_rejects_a_changed_role_sequence) {
    std::string err;
    const auto trace = bench::load_trace("bench/traces/openai-read.json", err);
    ASSERT(trace);
    bench::TraceResponder responder(*trace, bench::TraceMode::Shape,
                                    "bench/traces/openai-read.json");
    bench::EndpointRequest request;
    request.path = "/v1/chat/completions";
    request.json = agent::json::parse(R"({
        "messages": [{"role": "user", "content": "no system block"}],
        "tools": [{"type": "function", "function": {"name": "read"}}]
    })");
    request.messages = bench::endpoint_messages(request.json);
    request.tools = request.json["tools"];
    responder.respond(request);
    ASSERT(responder.failed());
    ASSERT(responder.error().find("roles") != std::string::npos);
}

TEST(trace_fails_closed_on_an_extra_request) {
    std::string err;
    const auto trace = bench::load_trace("bench/traces/openai-stream.json", err);
    ASSERT(trace);
    bench::TraceResponder responder(*trace, bench::TraceMode::Shape,
                                    "bench/traces/openai-stream.json");
    bench::EndpointRequest request;
    request.path = "/v1/chat/completions";
    request.json = agent::json::parse(R"({
        "stream": true,
        "messages": [
            {"role": "system", "content": "Your name is **Amber**"},
            {"role": "user", "content": "go"}
        ]
    })");
    request.messages = bench::endpoint_messages(request.json);
    request.stream = true;
    ASSERT_EQ(responder.respond(request).status, 200);
    const bench::EndpointReply extra = responder.respond(request);
    ASSERT_EQ(extra.status, 500);
    ASSERT(responder.failed());
    ASSERT(responder.error().find("request 2") != std::string::npos);
    ASSERT(responder.error().find("openai-stream.json") != std::string::npos);
}

TEST(trace_finish_reports_an_unused_exchange) {
    bench::Trace trace;
    trace.schema = 1;
    trace.dialect = "openai";
    bench::TraceExchange exchange;
    exchange.response.body = "{}";
    trace.exchanges.push_back(exchange);
    bench::TraceResponder responder(trace, bench::TraceMode::Shape, "unused.json");
    std::string err;
    ASSERT(!responder.finish(err));
    ASSERT(err.find("unused") != std::string::npos);
    ASSERT(err.find("unused.json") != std::string::npos);
}

TEST(trace_replays_anthropic_json_through_the_real_client) {
    std::string err;
    const auto trace = bench::load_trace("bench/traces/anthropic-cache.json", err);
    ASSERT(trace);
    bench::TraceResponder responder(*trace, bench::TraceMode::Strict,
                                    "bench/traces/anthropic-cache.json");
    bench::ScriptedEndpoint endpoint(
        [&responder](const bench::EndpointRequest& request) { return responder.respond(request); });
    ASSERT(endpoint.start());

    agent::Config cfg;
    cfg.api_base = endpoint.base_url();
    cfg.api_key = "trace";
    cfg.model = "claude-trace";
    cfg.stream = false;
    agent::HttpLLMClient client(cfg, agent::make_anthropic_dialect());

    agent::Message system;
    system.role = "system";
    system.content = "You are amber.";
    agent::Message user;
    user.role = "user";
    user.content = "Read a.txt and reply done.";
    agent::Stats stats;
    const agent::Message reply = client.chat({system, user}, {}, &stats);
    ASSERT_EQ(reply.content, std::string("done"));
    ASSERT_EQ(stats.prompt_tokens, 1200);
    ASSERT_EQ(stats.cache_read_tokens, 800);
    ASSERT_EQ(stats.cache_write_tokens, 200);

    std::string finish_err;
    ASSERT(responder.finish(finish_err));
    ASSERT(finish_err.empty());
    endpoint.stop();
}

TEST(trace_replays_sse_through_the_real_client) {
    std::string err;
    const auto trace = bench::load_trace("bench/traces/openai-stream.json", err);
    ASSERT(trace);
    bench::TraceResponder responder(*trace, bench::TraceMode::Shape,
                                    "bench/traces/openai-stream.json");
    bench::ScriptedEndpoint endpoint(
        [&responder](const bench::EndpointRequest& request) { return responder.respond(request); });
    ASSERT(endpoint.start());

    agent::Config cfg;
    cfg.api_base = endpoint.base_url();
    cfg.model = "fake";
    cfg.stream = true;
    agent::HttpLLMClient client(cfg, agent::make_openai_dialect());

    agent::Message system;
    system.role = "system";
    system.content = "Your name is **Amber**";
    agent::Message user;
    user.role = "user";
    user.content = "go";
    std::string streamed;
    agent::Stats stats;
    const agent::Message reply = client.chat_stream(
        {system, user}, {},
        [&streamed](const agent::StreamChunk& chunk) { streamed += chunk.delta; }, &stats);
    ASSERT_EQ(reply.content, std::string("streamed answer"));
    ASSERT_EQ(streamed, std::string("streamed answer"));
    ASSERT_EQ(stats.prompt_tokens, 42);
    ASSERT_EQ(stats.completion_tokens, 3);

    std::string finish_err;
    ASSERT(responder.finish(finish_err));
    ASSERT(finish_err.empty());
    endpoint.stop();
}

TEST(trace_scenario_runs_through_the_real_client) {
    Scenario scenario;
    scenario.name = "trace-run";
    scenario.suite = "policy";
    scenario.prompt = "Read a.txt and reply done.";
    scenario.setup = {{"files", {{"a.txt", "hello\n"}}}};
    scenario.policy = policy_json(R"({
        "initial": "read",
        "states": {
            "read": {"call": {"tool": "read", "args": {"path": "a.txt"}}, "next": "done"},
            "done": {"final": "done"}
        }
    })");
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    opts.trace_path = "bench/traces/openai-read.json";
    opts.trace_mode = "shape";
    bench::RunMeta meta;
    std::string err;
    const bench::ScenarioReport report = bench::run_one_scenario(scenario, opts, meta, err);
    ASSERT(err.empty());
    ASSERT(report.kpi.success);
    ASSERT_EQ(report.final_text, std::string("done"));
}

TEST(trace_scenario_fails_when_an_exchange_never_replays) {
    const std::string dir = tmp_dir("trace_unused");
    write_file(dir + "/unused.json", R"({
        "schema": 1,
        "source": "test",
        "redaction": "clean",
        "dialect": "openai",
        "exchanges": [
            {"match": {"path": "/v1/chat/completions"},
             "response": {"body": "{\"id\":\"1\",\"object\":\"chat.completion\",\"created\":1,\"model\":\"fake\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"done\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":1,\"total_tokens\":11}}"}},
            {"match": {"path": "/v1/chat/completions"},
             "response": {"body": "{\"choices\":[]}"}}
        ]
    })");

    Scenario scenario;
    scenario.name = "trace-unused";
    scenario.suite = "policy";
    scenario.prompt = "Reply done.";
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    opts.trace_path = dir + "/unused.json";
    opts.trace_mode = "shape";
    bench::RunMeta meta;
    std::string err;
    const bench::ScenarioReport report = bench::run_one_scenario(scenario, opts, meta, err);
    ASSERT(err.empty());
    ASSERT(!report.kpi.success);
    bool found = false;
    for (const std::string& failure : report.failures)
        if (failure.find("unused") != std::string::npos &&
            failure.find("unused.json") != std::string::npos)
            found = true;
    ASSERT(found);
}

// ── Provider trace capture ──

TEST(trace_replays_a_gemini_fixture_through_the_real_client) {
    Scenario scenario;
    scenario.name = "trace-gemini";
    scenario.suite = "policy";
    scenario.prompt = "Reply done.";
    scenario.checks.must_contain = {"done"};

    bench::RunOptions opts;
    opts.trace_path = "bench/traces/gemini-usage-metadata.json";
    opts.trace_mode = "shape";
    bench::RunMeta meta;
    std::string err;
    const bench::ScenarioReport report = bench::run_one_scenario(scenario, opts, meta, err);
    ASSERT(err.empty());
    ASSERT(report.kpi.success);
    ASSERT_EQ(report.final_text, std::string("done"));
}

// Restore the process environment when a test leaves scope, including on an
// ASSERT return: a live-run test must not leak its fake endpoint into the rest
// of the suite.
struct ScopedEnvironment {
    std::vector<std::pair<std::string, std::optional<std::string>>> saved;

    explicit ScopedEnvironment(std::initializer_list<const char*> names) {
        for (const char* name : names) {
            const char* value = std::getenv(name);
            saved.emplace_back(name, value ? std::optional<std::string>(value) : std::nullopt);
        }
    }
    ~ScopedEnvironment() {
        for (const auto& [name, value] : saved) {
            if (value)
                setenv(name.c_str(), value->c_str(), 1);
            else
                unsetenv(name.c_str());
        }
    }
    ScopedEnvironment(const ScopedEnvironment&) = delete;
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;
};

TEST(trace_capture_records_through_the_runner) {
    bench::ScriptedEndpoint upstream([](const bench::EndpointRequest&) {
        bench::EndpointReply reply;
        reply.content = "done";
        return reply;
    });
    ASSERT(upstream.start());
    const std::string config_home = tmp_dir("trace_runner_home");
    ScopedEnvironment environment({"AMBER_API_BASE", "AMBER_API_KEY", "AMBER_MODEL",
                                   "AMBER_CONTEXT", "AMBER_STREAM", "HOME", "XDG_CONFIG_HOME",
                                   "XDG_STATE_HOME", "XDG_CACHE_HOME"});
    setenv("AMBER_API_BASE", upstream.base_url().c_str(), 1);
    setenv("AMBER_API_KEY", "test-key", 1);
    setenv("AMBER_MODEL", "fake", 1);
    setenv("AMBER_CONTEXT", "8192", 1);
    setenv("AMBER_STREAM", "0", 1);
    setenv("HOME", config_home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (config_home + "/config").c_str(), 1);
    setenv("XDG_STATE_HOME", (config_home + "/state").c_str(), 1);
    setenv("XDG_CACHE_HOME", (config_home + "/cache").c_str(), 1);

    const std::string path = tmp_dir("trace_runner") + "/recorded.json";
    Scenario scenario;
    scenario.name = "trace-record";
    scenario.suite = "policy";
    scenario.prompt = "say done";
    scenario.checks.must_contain = {"done"};
    bench::RunOptions opts;
    opts.live = true;
    opts.trace_out = path;
    opts.trace_source = "runner record test";
    opts.trace_dialect = "openai";
    bench::RunMeta meta;
    std::string err;
    const bench::ScenarioReport report = bench::run_one_scenario(scenario, opts, meta, err);
    ASSERT(err.empty());
    ASSERT(report.kpi.success);
    const auto trace = bench::load_trace(path, err);
    ASSERT(trace);
    ASSERT_EQ(trace->source, std::string("runner record test"));
    ASSERT_EQ(trace->redaction, std::string("clean"));
    ASSERT_EQ(trace->exchanges.size(), 1u);
    ASSERT(trace->exchanges[0].response.body.find("\"done\"") != std::string::npos);

    // The recording is replayable: shape mode checks the wire shape and the
    // stable system marker, not the environment card of the recording session.
    bench::RunOptions replay;
    replay.trace_path = path;
    replay.trace_mode = "shape";
    bench::RunMeta replay_meta;
    std::string replay_err;
    const bench::ScenarioReport replayed =
        bench::run_one_scenario(scenario, replay, replay_meta, replay_err);
    ASSERT(replay_err.empty());
    ASSERT(replayed.kpi.success);
}

TEST(trace_capture_scans_and_redacts_credentials) {
    ASSERT_EQ(bench::find_secret("sk-abcdefghijklmnopqrstuvwxyz"), std::string("openai-key"));
    ASSERT_EQ(bench::find_secret("AKIAIOSFODNN7EXAMPLE"), std::string("aws-access-key"));
    ASSERT_EQ(bench::find_secret("AIza" + std::string(35, 'a')), std::string("google-api-key"));
    ASSERT_EQ(bench::find_secret("ghp_abcdefghijklmnopqrstuvwxyz0123456789"),
              std::string("github-token"));
    ASSERT_EQ(bench::find_secret("xoxb-1234567890-abcdef"), std::string("slack-token"));
    ASSERT_EQ(bench::find_secret("-----BEGIN RSA PRIVATE KEY-----"), std::string("private-key"));
    ASSERT_EQ(bench::find_secret("Authorization: Bearer abcdefghijklmnopqrstuvwxyz"),
              std::string("bearer-token"));
    ASSERT(bench::find_secret("the agent read a.txt and answered done").empty());

    std::string text = "key=sk-abcdefghijklmnopqrstuvwxyz end";
    ASSERT(bench::redact_text_secrets(text));
    ASSERT_EQ(text, std::string("key=[redacted] end"));
    ASSERT(bench::find_secret(text).empty());

    agent::json body = agent::json::parse(
        R"({"api_key":"anything","nested":{"authorization":"Bearer x"},"keep":"ok"})");
    ASSERT(bench::redact_json_secrets(body));
    ASSERT_EQ(body["api_key"], std::string("[redacted]"));
    ASSERT_EQ(body["nested"]["authorization"], std::string("[redacted]"));
    ASSERT_EQ(body["keep"], std::string("ok"));
}

TEST(trace_capture_records_a_live_exchange_without_credentials) {
    bench::ScriptedEndpoint upstream([](const bench::EndpointRequest&) {
        bench::EndpointReply reply;
        reply.content = "done";
        return reply;
    });
    ASSERT(upstream.start());

    bench::TraceCaptureOptions options;
    options.upstream_base = upstream.base_url();
    options.dialect = "openai";
    options.source = "unit test recording";
    bench::TraceCapture capture(std::move(options));
    ASSERT(capture.start());

    agent::Config cfg;
    cfg.api_base = capture.base_url();
    cfg.api_key = "test-key";
    cfg.model = "fake";
    agent::HttpLLMClient client(cfg, agent::make_openai_dialect());
    const agent::ServerInfo probe = client.probe_server();
    (void)probe;
    agent::Message ask;
    ask.role = "user";
    ask.content = "say done";
    const agent::Message reply = client.chat({ask}, {});
    ASSERT_EQ(reply.content, std::string("done"));
    capture.stop();

    const std::string path = tmp_dir("trace_capture") + "/recorded.json";
    std::string err;
    ASSERT(capture.write(path, err));
    ASSERT(err.empty());
    const auto trace = bench::load_trace(path, err);
    ASSERT(trace);
    ASSERT_EQ(trace->provider, std::string("openai"));
    ASSERT_EQ(trace->source, std::string("unit test recording"));
    ASSERT_EQ(trace->redaction, std::string("clean"));
    ASSERT_EQ(trace->exchanges.size(), 1u);
    ASSERT_EQ(trace->exchanges[0].match.path, std::string("/v1/chat/completions"));
    ASSERT(trace->exchanges[0].response.body.find("\"done\"") != std::string::npos);
    ASSERT_EQ(trace->exchanges[0].request["model"], std::string("fake"));

    // The provider saw the real credential; the committed bytes never do.
    const auto forwarded = upstream.requests();
    ASSERT(!forwarded.empty());
    bool saw_models = false;
    for (const auto& request : forwarded)
        if (request.path == "/v1/models")
            saw_models = request.method == "GET";
    ASSERT(saw_models);
    ASSERT_EQ(forwarded.back().headers.at("authorization"), std::string("Bearer test-key"));
    ASSERT(bench::find_secret(read_file_text(path)).empty());
}

TEST(trace_capture_records_a_streamed_exchange) {
    bench::ScriptedEndpoint upstream([](const bench::EndpointRequest&) {
        bench::EndpointReply reply;
        reply.content = "streamed";
        return reply;
    });
    ASSERT(upstream.start());
    bench::TraceCaptureOptions options;
    options.upstream_base = upstream.base_url();
    options.dialect = "openai";
    bench::TraceCapture capture(std::move(options));
    ASSERT(capture.start());

    agent::Config cfg;
    cfg.api_base = capture.base_url();
    cfg.api_key = "test-key";
    cfg.model = "fake";
    agent::HttpLLMClient client(cfg, agent::make_openai_dialect());
    agent::Message ask;
    ask.role = "user";
    ask.content = "say it";
    const agent::Message reply = client.chat_stream({ask}, {}, [](const agent::StreamChunk&) {});
    ASSERT_EQ(reply.content, std::string("streamed"));
    capture.stop();

    const std::string path = tmp_dir("trace_capture_stream") + "/recorded.json";
    std::string err;
    ASSERT(capture.write(path, err));
    const auto trace = bench::load_trace(path, err);
    ASSERT(trace);
    ASSERT_EQ(trace->exchanges.size(), 1u);
    ASSERT_EQ(trace->exchanges[0].response.content_type, std::string("text/event-stream"));
    ASSERT(trace->exchanges[0].match.stream);
}

TEST(trace_capture_redacts_a_secret_in_the_response) {
    bench::ScriptedEndpoint upstream([](const bench::EndpointRequest&) {
        bench::EndpointReply reply;
        reply.content = "the key is sk-abcdefghijklmnopqrstuvwxyz";
        return reply;
    });
    ASSERT(upstream.start());
    bench::TraceCaptureOptions options;
    options.upstream_base = upstream.base_url();
    options.dialect = "openai";
    bench::TraceCapture capture(std::move(options));
    ASSERT(capture.start());

    agent::Config cfg;
    cfg.api_base = capture.base_url();
    cfg.model = "fake";
    agent::HttpLLMClient client(cfg, agent::make_openai_dialect());
    agent::Message ask;
    ask.role = "user";
    ask.content = "leak it";
    client.chat({ask}, {});
    capture.stop();

    const std::string path = tmp_dir("trace_capture_secret") + "/recorded.json";
    std::string err;
    ASSERT(capture.write(path, err));
    const auto trace = bench::load_trace(path, err);
    ASSERT(trace);
    ASSERT_EQ(trace->redaction, std::string("redacted"));
    ASSERT(bench::find_secret(read_file_text(path)).empty());
    ASSERT(trace->exchanges[0].response.body.find("sk-abcdefghijklmnopqrstuvwxyz") ==
           std::string::npos);
}

TEST(trace_capture_refuses_a_credential_it_cannot_redact) {
    bench::ScriptedEndpoint upstream([](const bench::EndpointRequest&) {
        bench::EndpointReply reply;
        reply.content = "done";
        return reply;
    });
    ASSERT(upstream.start());
    bench::TraceCaptureOptions options;
    options.upstream_base = upstream.base_url();
    options.dialect = "openai";
    options.source = "captured with sk-abcdefghijklmnopqrstuvwxyz";
    bench::TraceCapture capture(std::move(options));
    ASSERT(capture.start());

    agent::Config cfg;
    cfg.api_base = capture.base_url();
    cfg.model = "fake";
    agent::HttpLLMClient client(cfg, agent::make_openai_dialect());
    agent::Message ask;
    ask.role = "user";
    ask.content = "done";
    client.chat({ask}, {});
    capture.stop();

    const std::string path = tmp_dir("trace_capture_refuse") + "/recorded.json";
    std::string err;
    ASSERT(!capture.write(path, err));
    ASSERT(err.find("refusing to write") != std::string::npos);
    ASSERT(err.find("openai-key") != std::string::npos);
    ASSERT(!fs::exists(path));
}

TEST(scenario_loader_rejects_bad_e2e_expectations) {
    const std::string dir = tmp_dir("e2e_expectations");
    const std::pair<const char*, const char*> cases[] = {
        {"exit_string.json", R"("expected_exit_code": "zero")"},
        {"exit_negative.json", R"("expected_exit_code": -1)"},
        {"exit_high.json", R"("expected_exit_code": 256)"},
        {"prompt_negative.json", R"("min_prompt_tokens": -1)"},
        {"completion_negative.json", R"("min_completion_tokens": -1)"},
    };
    for (const auto& [name, field] : cases) {
        const std::string path = dir + "/" + name;
        write_file(path, std::string(R"({"name": "e2e", "suite": "e2e", "prompt": "go", )") +
                             field + "}");
        std::string err;
        ASSERT(!bench::load_scenario(path, err));
        ASSERT(!err.empty());
    }
    write_file(dir + "/ok.json",
               R"({"name": "e2e-ok", "suite": "e2e", "prompt": "go",
                   "expected_exit_code": 0, "min_prompt_tokens": 10,
                   "min_completion_tokens": 1})");
    std::string err;
    const auto scenario = bench::load_scenario(dir + "/ok.json", err);
    ASSERT(scenario);
    ASSERT_EQ(scenario->min_prompt_tokens, 10);
    ASSERT_EQ(scenario->min_completion_tokens, 1);
}

// ---------------------------------------------------------------------------
// Exact corpus identity and provenance (schema 3 release evidence)
// ---------------------------------------------------------------------------

static bench::CorpusOptions corpus_opts(const std::string& suite = "") {
    bench::CorpusOptions o;
    o.suite = suite;
    o.live = true; // release selection is a live corpus
    return o;
}

static std::string corpus_fixture(const std::string& tag) {
    const std::string root = tmp_dir(tag);
    fs::create_directories(root + "/tools");
    fs::create_directories(root + "/e2e");
    return root;
}

TEST(corpus_selection_ids_digests_and_order_are_stable) {
    const std::string root = corpus_fixture("corpus_stable");
    write_file(root + "/tools/one.json", R"({"name":"one","suite":"tools","prompt":"a"})");
    write_file(root + "/tools/two.json", R"({"name":"two","suite":"tools","prompt":"b"})");
    const bench::CorpusSelection first = bench::select_corpus(root, corpus_opts());
    ASSERT(first.ok());
    ASSERT_EQ(first.entries.size(), 2u);
    ASSERT_EQ(first.entries[0].id, std::string("tools/one"));
    ASSERT_EQ(first.entries[1].id, std::string("tools/two"));
    ASSERT_EQ(first.entries[0].source, std::string("tools/one.json"));
    ASSERT_EQ(first.entries[0].source_sha256.size(), 64u);
    ASSERT_EQ(first.entries[0].inputs_sha256.size(), 64u);
    ASSERT_EQ(first.corpus_sha256.size(), 64u);
    const bench::CorpusSelection second = bench::select_corpus(root, corpus_opts());
    ASSERT_EQ(second.corpus_sha256, first.corpus_sha256);
    ASSERT_EQ(second.entries[0].inputs_sha256, first.entries[0].inputs_sha256);
}

TEST(corpus_selection_expands_variants_into_distinct_ids) {
    const std::string root = corpus_fixture("corpus_variants");
    write_file(root + "/tools/v.json",
               R"({"name":"v","suite":"tools","prompt":"p","variants":{"stream":[true,false]}})");
    bench::CorpusOptions opts = corpus_opts();
    opts.matrix = true;
    const bench::CorpusSelection sel = bench::select_corpus(root, opts);
    ASSERT(sel.ok());
    ASSERT_EQ(sel.entries.size(), 2u);
    ASSERT_EQ(sel.entries[0].id, std::string("tools/v@stream=on"));
    ASSERT_EQ(sel.entries[1].id, std::string("tools/v@stream=off"));
    ASSERT(sel.entries[0].inputs_sha256 != sel.entries[1].inputs_sha256);
    ASSERT(sel.entries[0].variant != sel.entries[1].variant);
}

TEST(corpus_selection_excludes_platform_profile_and_live_hermetic) {
    const std::string root = corpus_fixture("corpus_applicability");
    write_file(root + "/tools/ok.json", R"({"name":"ok","suite":"tools","prompt":"p"})");
#ifdef __APPLE__
    write_file(root + "/tools/other_plat.json",
               R"({"name":"other_plat","suite":"tools","prompt":"p","platforms":["linux"]})");
#else
    write_file(root + "/tools/other_plat.json",
               R"({"name":"other_plat","suite":"tools","prompt":"p","platforms":["darwin"]})");
#endif
    write_file(root + "/tools/prof.json",
               R"({"name":"prof","suite":"tools","prompt":"p","model_profiles":["other"]})");
    write_file(root + "/tools/hermetic.json",
               R"({"name":"hermetic","suite":"tools","prompt":"p","hermetic_only":true})");
    bench::CorpusOptions opts = corpus_opts();
    opts.profile = "mine";
    const bench::CorpusSelection sel = bench::select_corpus(root, opts);
    ASSERT(sel.ok());
    ASSERT_EQ(sel.entries.size(), 1u);
    ASSERT_EQ(sel.entries[0].id, std::string("tools/ok"));
    ASSERT_EQ(sel.excluded.size(), 3u);
    bool platform = false;
    bool profile = false;
    bool hermetic = false;
    for (const auto& e : sel.excluded) {
        platform = platform || e.reason.find("platform") != std::string::npos;
        profile = profile || e.reason.find("profile") != std::string::npos;
        hermetic = hermetic || e.reason.find("hermetic") != std::string::npos;
    }
    ASSERT(platform);
    ASSERT(profile);
    ASSERT(hermetic);
}

TEST(corpus_selection_model_axis_drops_journeys_and_rejects_duplicates) {
    const std::string root = corpus_fixture("corpus_axis");
    write_file(root + "/tools/one.json", R"({"name":"one","suite":"tools","prompt":"p"})");
    write_file(root + "/e2e/journey.json", R"({"name":"journey","suite":"e2e","prompt":"p"})");
    const bench::CorpusSelection model = bench::select_corpus(root, corpus_opts());
    ASSERT(model.ok());
    ASSERT_EQ(model.entries.size(), 1u);
    ASSERT_EQ(model.entries[0].id, std::string("tools/one"));
    const bench::CorpusSelection explicit_suite = bench::select_corpus(root, corpus_opts("e2e"));
    ASSERT(explicit_suite.ok());
    ASSERT_EQ(explicit_suite.entries.size(), 1u);
    ASSERT_EQ(explicit_suite.entries[0].id, std::string("e2e/journey"));

    write_file(root + "/tools/duplicate.json", R"({"name":"one","suite":"tools","prompt":"x"})");
    const bench::CorpusSelection duplicate = bench::select_corpus(root, corpus_opts());
    ASSERT(!duplicate.ok());
    bool collision = false;
    for (const auto& e : duplicate.errors)
        collision = collision || e.find("duplicate") != std::string::npos;
    ASSERT(collision);
}

TEST(corpus_input_digest_tracks_prompt_template_and_referenced_files) {
    const std::string root = corpus_fixture("corpus_digest");
    write_file(root + "/tools/t.json",
               R"({"name":"t","suite":"tools","prompt":"a","template":"tools/tpl"})");
    fs::create_directories(root + "/tools/tpl");
    write_file(root + "/tools/tpl/checks.json", R"({"must_contain":["a"]})");
    const bench::CorpusSelection before = bench::select_corpus(root, corpus_opts());
    ASSERT(before.ok());
    const std::string source_before = before.entries[0].source_sha256;
    const std::string inputs_before = before.entries[0].inputs_sha256;

    write_file(root + "/tools/t.json",
               R"({"name":"t","suite":"tools","prompt":"b","template":"tools/tpl"})");
    const bench::CorpusSelection prompt_changed = bench::select_corpus(root, corpus_opts());
    ASSERT(prompt_changed.entries[0].source_sha256 != source_before);
    ASSERT(prompt_changed.entries[0].inputs_sha256 != inputs_before);

    write_file(root + "/tools/tpl/checks.json", R"({"must_contain":["b"]})");
    const bench::CorpusSelection template_changed = bench::select_corpus(root, corpus_opts());
    ASSERT_EQ(template_changed.entries[0].source_sha256, prompt_changed.entries[0].source_sha256);
    ASSERT(template_changed.entries[0].inputs_sha256 != prompt_changed.entries[0].inputs_sha256);
}

TEST(corpus_manifest_is_versioned_deterministic_and_complete) {
    const std::string root = corpus_fixture("corpus_manifest");
    write_file(root + "/tools/one.json", R"({"name":"one","suite":"tools","prompt":"a"})");
    const bench::CorpusSelection sel = bench::select_corpus(root, corpus_opts());
    ASSERT(sel.ok());
    const agent::json first = bench::corpus_manifest(sel, "0.9.0", std::string(64, 'a'));
    ASSERT_EQ(first["manifest_version"], 1);
    ASSERT_EQ(first["kind"], std::string("bench-corpus-manifest"));
    ASSERT_EQ(first["engine_version"], std::string("0.9.0"));
    ASSERT_EQ(first["binary_sha256"], std::string(64, 'a'));
    ASSERT_EQ(first["corpus_sha256"], sel.corpus_sha256);
    ASSERT_EQ(first["entries"].size(), 1u);
    ASSERT_EQ(first["entries"][0]["id"], std::string("tools/one"));
    ASSERT_EQ(first["entries"][0]["source_sha256"], sel.entries[0].source_sha256);
    ASSERT_EQ(first["entries"][0]["inputs_sha256"], sel.entries[0].inputs_sha256);
    const agent::json second = bench::corpus_manifest(sel, "0.9.0", std::string(64, 'a'));
    ASSERT_EQ(bench::canonical_json(first), bench::canonical_json(second));
}

TEST(report_json_carries_build_and_corpus_identity) {
    bench::ScenarioReport rep = score_report("one", 90.0);
    rep.id = "tools/one";
    rep.variant = "";
    rep.source_sha256 = std::string(64, 'b');
    rep.inputs_sha256 = std::string(64, 'c');
    bench::RunMeta meta;
    meta.mode = "live";
    meta.model = "fake";
    meta.provider = "custom";
    meta.api_base = "http://127.0.0.1:8081/v1";
    meta.temperature = "0.2";
    meta.build.engine_version = "0.9.0";
    meta.build.build_date = "2026-12-01";
    meta.build.binary_sha256 = std::string(64, 'd');
    meta.build.source_revision = std::string(40, 'e');
    meta.build.source_observed = true;
    meta.build.attestation = "binary-digest";
    meta.corpus = {{"manifest_version", 1},
                   {"kind", "bench-corpus-manifest"},
                   {"corpus_sha256", std::string(64, 'f')},
                   {"entries", agent::json::array({{{"id", "tools/one"}}})}};
    const std::string json = bench::render_json({rep}, meta);
    bench::RunMeta back_meta;
    std::vector<bench::ScenarioReport> back;
    ASSERT(bench::parse_report_json(agent::json::parse(json), back_meta, back));
    ASSERT_EQ(back.size(), 1u);
    ASSERT_EQ(back[0].id, std::string("tools/one"));
    ASSERT_EQ(back[0].source_sha256, rep.source_sha256);
    ASSERT_EQ(back[0].inputs_sha256, rep.inputs_sha256);
    ASSERT_EQ(back_meta.provider, std::string("custom"));
    ASSERT_EQ(back_meta.build.binary_sha256, std::string(64, 'd'));
    ASSERT(back_meta.build.source_observed);
    ASSERT_EQ(back_meta.corpus["corpus_sha256"], std::string(64, 'f'));
}

TEST(build_provenance_reads_the_running_binary) {
    const bench::BuildProvenance b = bench::observe_build(fs::current_path().string());
    ASSERT_EQ(b.engine_version, std::string(agent::kVersion));
    ASSERT_EQ(b.binary_sha256.size(), 64u);
    ASSERT_EQ(b.attestation, std::string("binary-digest"));
    ASSERT(b.source_observed);
    ASSERT(!b.source_revision.empty());
}

TEST(build_provenance_keeps_a_stale_binary_distinct_from_a_clean_checkout) {
    bench::BuildProvenance match;
    match.source_observed = true;
    match.source_dirty = false;
    match.source_revision = "abc";
    bench::bind_binary_provenance(match, "abc");
    ASSERT(match.binary_matches_checkout);
    ASSERT_EQ(match.compiled_revision, std::string("abc"));

    bench::BuildProvenance stale;
    stale.source_observed = true;
    stale.source_dirty = false;
    stale.source_revision = "def";
    stale.attestation = "reproducible";
    bench::bind_binary_provenance(stale, "abc");
    ASSERT(!stale.binary_matches_checkout);
    ASSERT_EQ(stale.source_revision, std::string("def"));
    ASSERT_EQ(stale.compiled_revision, std::string("abc"));
    ASSERT(stale.attestation != "reproducible");

    bench::BuildProvenance dirty;
    dirty.source_observed = true;
    dirty.source_dirty = true;
    dirty.source_revision = "abc";
    bench::bind_binary_provenance(dirty, "abc");
    ASSERT(!dirty.binary_matches_checkout);

    bench::BuildProvenance unknown;
    bench::bind_binary_provenance(unknown, "abc");
    ASSERT(!unknown.binary_matches_checkout);
    ASSERT_EQ(unknown.compiled_revision, std::string("abc"));
}

TEST(compiled_source_revision_names_a_clean_build) {
    const std::string revision = agent::kSourceRevision;
    ASSERT_EQ(revision.size(), 40u);
    for (const char c : revision)
        ASSERT((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    const bench::BuildProvenance built = bench::observe_build(fs::current_path().string());
    ASSERT_EQ(built.compiled_revision, revision);
}

TEST(bench_report_omits_an_endpoint_that_carries_a_secret) {
    ASSERT_EQ(bench::public_endpoint("http://127.0.0.1:8081/v1"),
              std::string("http://127.0.0.1:8081/v1"));
    ASSERT(bench::public_endpoint("http://127.0.0.1:8081/v1?token=secret").empty());
    ASSERT(bench::public_endpoint("http://127.0.0.1:8081/v1#token").empty());
    ASSERT(bench::public_endpoint("http://token@127.0.0.1:8081/v1").empty());
    bench::RunMeta meta;
    meta.api_base = "http://127.0.0.1:8081/v1?token=secret";
    const std::string json = bench::render_json({}, meta);
    ASSERT(json.find("token=secret") == std::string::npos);
}

TEST(report_effective_config_records_observed_nonsecret_parameters) {
    agent::Config cfg;
    cfg.provider_name = "local-gateway";
    cfg.model = "qwen-test";
    cfg.temperature = 0.35;
    cfg.thinking = "on";
    cfg.thinking_budget = 4096;
    cfg.reasoning_effort = "high";
    cfg.api_base = "https://user:secret@gateway.invalid/v1?token=leak#frag";
    cfg.api_key = "sk-secret";
    bench::RunMeta meta;
    meta.mode = "live";
    meta.profile = "release-prof";
    meta.task_policy = "join 30000ms";
    bench::record_effective_config(meta, cfg);
    const std::string json = bench::render_json({}, meta);
    ASSERT(json.find("sk-secret") == std::string::npos);
    ASSERT(json.find("user:secret") == std::string::npos);
    ASSERT(json.find("token=leak") == std::string::npos);
    ASSERT(json.find("api_key") == std::string::npos);
    agent::json j = agent::json::parse(json, nullptr, false);
    ASSERT(!j.is_discarded());
    ASSERT(j.contains("effective_config"));
    const agent::json& ec = j["effective_config"];
    ASSERT_EQ(ec.value("provider", ""), std::string("local-gateway"));
    ASSERT_EQ(ec.value("model", ""), std::string("qwen-test"));
    ASSERT_EQ(ec.value("profile", ""), std::string("release-prof"));
    const agent::json& p = ec["parameters"];
    ASSERT_NEAR(p.value("temperature", 0.0), 0.35, 0.0001);
    ASSERT_EQ(p.value("thinking", ""), std::string("on"));
    ASSERT_EQ(p.value("thinking_budget", -1), 4096);
    ASSERT_EQ(p.value("reasoning_effort", ""), std::string("high"));
    ASSERT_EQ(p.value("task_policy", ""), std::string("join 30000ms"));
    ASSERT_EQ(j.value("provider", ""), std::string("local-gateway"));
    ASSERT_EQ(j.value("model", ""), std::string("qwen-test"));
    ASSERT_EQ(j.value("reasoning", ""), std::string("on"));
    ASSERT_EQ(j.value("api_base", "missing"), std::string(""));
    ASSERT(!j["effective_config"].contains("api_base"));
    ASSERT(!j["effective_config"].contains("api_key"));
}

TEST(report_effective_config_serializes_unset_budget_as_null) {
    agent::Config cfg;
    cfg.model = "m";
    cfg.thinking_budget = -1;
    bench::RunMeta meta;
    meta.mode = "live";
    bench::record_effective_config(meta, cfg);
    const agent::json j = agent::json::parse(bench::render_json({}, meta), nullptr, false);
    ASSERT(!j.is_discarded());
    ASSERT(j["effective_config"]["parameters"]["thinking_budget"].is_null());
}

TEST(report_effective_config_roundtrip_preserves_values) {
    agent::Config cfg;
    cfg.provider_name = "local-gateway";
    cfg.model = "qwen-test";
    cfg.temperature = 0.25;
    cfg.thinking = "off";
    cfg.thinking_budget = 2048;
    cfg.reasoning_effort = "medium";
    bench::RunMeta meta;
    meta.mode = "live";
    meta.profile = "release-prof";
    meta.task_policy = "join 100ms";
    bench::record_effective_config(meta, cfg);
    const agent::json first = agent::json::parse(bench::render_json({}, meta), nullptr, false);
    bench::RunMeta back;
    std::vector<bench::ScenarioReport> reports;
    ASSERT(bench::parse_report_json(first, back, reports));
    ASSERT_EQ(back.provider, std::string("local-gateway"));
    ASSERT_EQ(back.model, std::string("qwen-test"));
    ASSERT_EQ(back.reasoning, std::string("off"));
    ASSERT_EQ(back.thinking_budget, 2048);
    ASSERT_EQ(back.reasoning_effort, std::string("medium"));
    const agent::json second =
        agent::json::parse(bench::render_json(reports, back), nullptr, false);
    ASSERT_EQ(second["effective_config"].dump(), first["effective_config"].dump());
}

TEST(manifest_command_records_effective_config) {
    const fs::path binary = fs::path(agent::exe_path()).parent_path() / "amber-bench";
    ASSERT(fs::exists(binary));
    agent::test::XdgGuard xdg("bench_manifest_effective");
    const std::string dir = tmp_dir("manifest_effective");
    const std::string out = dir + "/manifest.json";
    const std::string gcov_dir = dir + "/gcov";
    fs::create_directories(gcov_dir);
    ScopedEnvironment environment({"AMBER_BENCH_JOIN_MS", "GCOV_PREFIX"});
    // The child links the same coverage-instrumented objects as this test
    // binary. Give its gcov runtime a private prefix so it cannot rewrite the
    // .gcda files this process writes at exit (GCC gcov bug 68080).
    setenv("AMBER_BENCH_JOIN_MS", "4321", 1);
    setenv("GCOV_PREFIX", gcov_dir.c_str(), 1);
    const std::string cmd = "\"" + binary.string() +
                            "\" manifest --live --cat model --profile qwen38-27b-mtp > \"" + out +
                            "\"";
    const int rc = std::system(cmd.c_str());
    ASSERT_EQ(rc, 0);
    agent::json j = agent::json::parse(read_file_text(out), nullptr, false);
    ASSERT(!j.is_discarded());
    ASSERT(j.contains("effective_config"));
    const agent::json& ec = j["effective_config"];
    ASSERT(!ec.value("provider", "").empty());
    ASSERT_EQ(ec.value("model", ""), std::string("qwen38-27b-mtp"));
    ASSERT_EQ(ec.value("profile", ""), std::string("qwen38-27b-mtp"));
    const agent::json& p = ec["parameters"];
    ASSERT_NEAR(p.value("temperature", 0.0), 0.2, 0.0001);
    ASSERT_EQ(p.value("thinking", ""), std::string("on"));
    ASSERT_EQ(p.value("thinking_budget", -1), 16384);
    ASSERT(!p.value("reasoning_effort", "").empty());
    ASSERT_EQ(p.value("task_policy", ""), std::string("join 4321ms"));
    ASSERT(!ec.contains("api_base"));
    ASSERT(!ec.contains("api_key"));
}

TEST(scenario_loader_rejects_an_invalid_policy) {
    const std::string dir = tmp_dir("invalid_policy");
    write_file(dir + "/s.json", R"({
        "name": "bad-policy",
        "suite": "tools",
        "prompt": "go",
        "policy": {
            "initial": "read",
            "states": {"read": {"call": {"tool": "read", "args": {}}, "next": "missing"}}
        }
    })");
    std::string err;
    const auto scenario = bench::load_scenario(dir + "/s.json", err);
    ASSERT(!scenario);
    ASSERT(err.find("unknown") != std::string::npos);
}
