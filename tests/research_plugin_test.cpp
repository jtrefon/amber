// R5 research plugin: the command namespace, panel and status segment. The
// plugin takes an injected root so the handlers can be driven without touching
// the user's state, and every branch of the surface is exercised here.

#include "plugins/research/research_plugin.h"
#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_service.h"
#include "test_util.h"
#include "fake_llm.h"

#include "agent/event_bus.h"
#include "agent/host_admission.h"
#include "agent/plugin_runtime.h"
#include "agent/run_scope.h"
#include "agent/sha256.h"
#include "agent/subagent.h"
#include "agent/task.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace agent;
using namespace agent::plugins;
using agent::plugins::research::AttemptLedger;
using agent::plugins::research::AttemptScan;
using agent::plugins::research::ResearchService;
namespace fs = std::filesystem;

namespace {

class TempRoot {
public:
    TempRoot() : root(fs::temp_directory_path() / "amber-research-plugin-test") {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempRoot() { fs::remove_all(root); }

    fs::path write(const std::string& name, const nlohmann::json& document) {
        const fs::path path = root / name;
        std::ofstream file(path);
        file << document.dump(2);
        return path;
    }

    fs::path root;
};

nlohmann::json charter_document() {
    return {{"id", "res-cache-prefill"},
            {"revision", 1},
            {"question", "Does prefix caching reduce prefill cost?"},
            {"objective", "Compare cached and uncached prefill."},
            {"methodology", "Run a deterministic fake endpoint against both configurations."},
            {"scope", "Read the fixture project. No shell."},
            {"evidence_inclusion", "Measured token counters."},
            {"evidence_exclusion", "Unobserved provider usage."},
            {"stopping_criteria", "Stop after one matched comparison."},
            {"evaluator", "fixture-evaluator"},
            {"baseline", "fixture-baseline"},
            {"deliverables", {"A comparison report."}}};
}

nlohmann::json plan_document() {
    nlohmann::json legs = nlohmann::json::array();
    legs.push_back({{"id", "leg-baseline"}, {"strategy", "fixture"}});
    legs.push_back({});
    nlohmann::json second = {{"id", "leg-candidate"}, {"strategy", "fixture"}};
    second["depends_on"] = {"leg-baseline"};
    legs[1] = second;
    return {{"revision", 1}, {"base_charter_revision", 1}, {"legs", legs}};
}

nlohmann::json proposal_document() {
    nlohmann::json charter = charter_document();
    charter["revision"] = 2;
    charter["scope"] = "Read the fixture only.";
    return {{"revision", 1},
            {"base_charter_revision", 1},
            {"summary", "Narrow the scope"},
            {"charter", charter},
            {"impact", "Fewer runs to compare."},
            {"alternatives", {"Keep the current scope"}},
            {"objections", {"None observed"}}};
}

class PluginFakeHostPort : public agent::HostAdmissionPort {
public:
    agent::HostAdmissionResult next = agent::HostAdmissionResult::ok("task_1");
    std::vector<agent::HostWorkRequest> requests;
    std::map<std::string, agent::HostWorkSnapshot> snapshots;
    int cancel_calls = 0;

    agent::HostAdmissionResult submit(const agent::HostWorkRequest& request) override {
        requests.push_back(request);
        const agent::HostAdmissionResult result = next;
        if (result.accepted && snapshots.count(result.task_id) == 0) {
            agent::HostWorkSnapshot snapshot;
            snapshot.found = true;
            snapshot.task_id = result.task_id;
            snapshot.owner_id = request.owner_id;
            snapshot.correlation_id = request.correlation_id;
            snapshot.state = agent::HostWorkState::Running;
            snapshots[result.task_id] = std::move(snapshot);
        }
        return result;
    }

    agent::HostWorkSnapshot snapshot(const std::string& task_id,
                                     const std::string& owner_id) const override {
        const auto found = snapshots.find(task_id);
        if (found == snapshots.end() || found->second.owner_id != owner_id)
            return {};
        return found->second;
    }

    agent::HostCancelOutcome cancel(const std::string& task_id,
                                    const std::string& owner_id) override {
        ++cancel_calls;
        const auto found = snapshots.find(task_id);
        if (found == snapshots.end())
            return agent::HostCancelOutcome::NotFound;
        if (found->second.owner_id != owner_id)
            return agent::HostCancelOutcome::NotOwner;
        found->second.state = agent::HostWorkState::Cancelled;
        return agent::HostCancelOutcome::Cancelled;
    }
};

void write_research_envelope(const fs::path& path, const nlohmann::json& payload) {
    nlohmann::json body;
    body["schema"] = 1;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = payload;
    std::ofstream(path) << body.dump();
}

void prepare_executing_research(ResearchPlugin& plugin, const fs::path& root) {
    CommandSpec spec = plugin.command_spec();
    const std::string charter = (root / "charter.json").string();
    ASSERT_TRUE(spec.handlers.at("start")(charter).find("awaiting approval") != std::string::npos);
    ResearchService service(root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("plan")((root / "plan.json").string()).find("adopted") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("run")("").find("executing") != std::string::npos);
}

class PluginOwnerScope {
public:
    PluginOwnerScope(const std::string& owner, const std::string& project)
        : owner_(owner), project_(project) {
        scope_.owner_id = &owner_;
        scope_.project_root = &project_;
        guard_ = std::make_unique<agent::ScopedRunScope>(scope_);
    }

private:
    std::string owner_;
    std::string project_;
    agent::RunScope scope_;
    std::unique_ptr<agent::ScopedRunScope> guard_;
};

} // namespace

TEST(research_plugin_capabilities_are_commands_panel_and_segment) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    std::vector<std::unique_ptr<Capability>> caps = plugin.capabilities();
    ASSERT_EQ(caps.size(), 3u);
    ASSERT_EQ(caps[0]->name(), "research");
    ASSERT_EQ(caps[1]->name(), "research");
    ASSERT_EQ(caps[2]->name(), "research");
}

TEST(research_plugin_command_spec_binds_every_leaf) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_EQ(spec.name, "research");
    ASSERT_EQ(spec.handlers.size(), 15u);
    ASSERT_TRUE(spec.subtree.contains("status"));
    ASSERT_TRUE(spec.subtree.contains("propose"));
    ASSERT_TRUE(spec.subtree.contains("decide"));
    ASSERT_TRUE(spec.subtree.contains("launch"));
    ASSERT_TRUE(spec.subtree.contains("reconcile"));
    ASSERT_TRUE(spec.handlers.count("export") == 1);
}

TEST(research_plugin_launch_and_reconcile_use_the_host_port) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    PluginFakeHostPort port;
    ResearchPlugin plugin(temp.root, &port);
    prepare_executing_research(plugin, temp.root);
    CommandSpec spec = plugin.command_spec();
    const std::string project = temp.root.string();
    PluginOwnerScope scope("window-1", project);
    const std::string launched = spec.handlers.at("launch")("leg-baseline attempt-1");
    ASSERT_TRUE(launched.find("launched leg-baseline attempt-1 as task task_1") !=
                std::string::npos);
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_EQ(port.requests[0].owner_id, std::string("window-1"));
    ASSERT_TRUE(AttemptLedger(temp.root).binding("res-cache-prefill", "attempt-1").has_value());
    port.snapshots["task_1"].state = agent::HostWorkState::Succeeded;
    port.snapshots["task_1"].usage_measured = true;
    port.snapshots["task_1"].prompt_tokens = 5;
    port.snapshots["task_1"].completion_tokens = 2;
    plugin.close_owner("different-window");
    plugin.tick();
    const AttemptScan scan = AttemptLedger(temp.root).scan("res-cache-prefill");
    ASSERT_EQ(scan.records.size(), 1u);
    ASSERT_TRUE(scan.records[0].outcome == agent::plugins::research::AttemptOutcome::Succeeded);
    ASSERT_TRUE(spec.handlers.at("legs")("").find("leg-baseline: succeeded") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("reconcile")("").find("reconciled") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("reconcile")("res-cache-prefill").find("reconciled") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("reconcile")("a b").rfind("error:", 0) == 0);
    ASSERT_TRUE(spec.handlers.at("reconcile")("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(spec.handlers.at("launch")("one-token").rfind("error:", 0) == 0);
    port.next = agent::HostAdmissionResult::refused(agent::HostAdmissionFailure::Invalid, false,
                                                    "bad request");
    ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-2").rfind("error:", 0) == 0);
    ASSERT_TRUE(plugin.panel_spec().lines(80).size() >= 2);
    plugin.tick();
    ASSERT_EQ(port.requests.size(), 2u);
    fs::remove(temp.root / "res-cache-prefill" / "snapshot.json");
    ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-3").rfind("error:", 0) == 0);
}

TEST(research_plugin_launch_falls_back_to_workspace_project_root) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    PluginFakeHostPort port;
    ResearchPlugin plugin(temp.root, &port);
    prepare_executing_research(plugin, temp.root);
    CommandSpec spec = plugin.command_spec();
    PluginOwnerScope scope("window-1", "");
    ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-1").find("launched") !=
                std::string::npos);
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_FALSE(port.requests[0].project_root.empty());
}

TEST(research_plugin_default_root_resolves_from_workspace_state) {
    agent::test::XdgGuard xdg("research-plugin-default-root");
    ResearchPlugin plugin;
    ASSERT_TRUE(plugin.status_text().empty());
    CommandSpec spec = plugin.command_spec();
    ASSERT_TRUE(spec.handlers.at("status")("").rfind("error:", 0) == 0);
    ASSERT_TRUE(std::filesystem::is_directory(std::filesystem::path(agent::Workspace::state_dir()) /
                                              "research"));
}

TEST(research_plugin_reconcile_reports_host_failure) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    PluginFakeHostPort port;
    ResearchPlugin plugin(temp.root, &port);
    prepare_executing_research(plugin, temp.root);
    CommandSpec spec = plugin.command_spec();
    const fs::path attempts = temp.root / "res-cache-prefill" / "attempts";
    fs::create_directories(attempts);
    write_research_envelope(attempts / "attempt-stale.json", {{"research_id", "res-cache-prefill"},
                                                              {"attempt_id", "attempt-stale"},
                                                              {"leg_id", "leg-baseline"},
                                                              {"charter_revision", 99},
                                                              {"token_reserve", 10},
                                                              {"owner_id", "window-1"}});
    ASSERT_TRUE(spec.handlers.at("reconcile")("").rfind("error:", 0) == 0);
}

TEST(research_plugin_launch_without_host_port_is_unavailable) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    ResearchPlugin plugin(temp.root);
    prepare_executing_research(plugin, temp.root);
    CommandSpec spec = plugin.command_spec();
    const std::string project = temp.root.string();
    PluginOwnerScope scope("window-1", project);
    const std::string out = spec.handlers.at("launch")("leg-baseline attempt-1");
    ASSERT_TRUE(out.rfind("error:", 0) == 0);
    ASSERT_TRUE(out.find("unavailable") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("reconcile")("").rfind("error:", 0) == 0);
    ASSERT_TRUE(AttemptLedger(temp.root).open("res-cache-prefill").empty());
    ASSERT_TRUE(AttemptLedger(temp.root).binding("res-cache-prefill", "attempt-1") == std::nullopt);
    plugin.tick();
    plugin.shutdown();
    ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-1").rfind("error:", 0) == 0);
    plugin.tick();
}

TEST(research_plugin_close_owner_cancels_and_stops_admission) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    PluginFakeHostPort port;
    ResearchPlugin plugin(temp.root, &port);
    prepare_executing_research(plugin, temp.root);
    CommandSpec spec = plugin.command_spec();
    const std::string project = temp.root.string();
    {
        PluginOwnerScope scope("window-1", project);
        ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-1").find("launched") !=
                    std::string::npos);
        plugin.close_owner("");
        plugin.close_owner("window-1");
        plugin.close_owner("window-1");
        const AttemptScan scan = AttemptLedger(temp.root).scan("res-cache-prefill");
        ASSERT_EQ(scan.records.size(), 1u);
        ASSERT_TRUE(scan.records[0].outcome == agent::plugins::research::AttemptOutcome::Cancelled);
        ASSERT_EQ(port.cancel_calls, 1);
        const std::string again = spec.handlers.at("launch")("leg-baseline attempt-2");
        ASSERT_TRUE(again.rfind("error:", 0) == 0);
        ASSERT_EQ(port.requests.size(), 1u);
    }
}

TEST(research_plugin_disable_and_reenable_preserves_state_and_cancels) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    PluginFakeHostPort port;
    agent::ToolRegistry tools;
    agent::Config cfg;
    cfg.max_tokens = 0;
    cfg.max_tool_iterations = 0;
    agent::Workspace workspace;
    agent::PluginRuntime runtime(tools, cfg, workspace);
    auto plugin = std::make_shared<ResearchPlugin>(temp.root, &port);
    ResearchPlugin* raw = plugin.get();
    runtime.add(plugin, true);
    runtime.start(/*use_persisted_state=*/false);
    const std::string project = temp.root.string();
    PluginOwnerScope scope("window-1", project);
    CommandSpec spec = raw->command_spec();
    ASSERT_TRUE(spec.handlers.at("start")((temp.root / "charter.json").string())
                    .find("awaiting approval") != std::string::npos);
    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("plan")((temp.root / "plan.json").string()).find("adopted") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("run")("").find("executing") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("launch")("leg-baseline attempt-1").find("launched") !=
                std::string::npos);
    port.snapshots["task_1"].artifact_path = "artifacts/leg-baseline.txt";
    ASSERT_TRUE(runtime.apply_state("research", false));
    const AttemptScan stopped = AttemptLedger(temp.root).scan("res-cache-prefill");
    ASSERT_EQ(stopped.records.size(), 1u);
    ASSERT_TRUE(stopped.records[0].settled);
    ASSERT_TRUE(stopped.records[0].outcome == agent::plugins::research::AttemptOutcome::Cancelled);
    ASSERT_EQ(stopped.records[0].artifact_path, std::string("artifacts/leg-baseline.txt"));
    ASSERT_TRUE(std::filesystem::exists(temp.root / "res-cache-prefill" / "snapshot.json"));
    ASSERT_TRUE(runtime.commands().all().empty());
    ASSERT_TRUE(runtime.apply_state("research", true));
    CommandSpec after = raw->command_spec();
    ASSERT_TRUE(after.handlers.at("status")("res-cache-prefill").find("active") !=
                std::string::npos);
    ASSERT_EQ(port.requests.size(), 1u);
    runtime.shutdown();
}

namespace {

class FixtureReadTool : public agent::Tool {
public:
    std::string name() const noexcept override { return "read"; }
    std::string description() const noexcept override { return "fixture read"; }
    agent::json parameters_schema() const override { return {{"type", "object"}}; }
    bool is_read_only() const noexcept override { return true; }
    agent::ToolResult execute(const agent::json&) const override {
        return agent::ToolResult{true, "fixture", "", agent::json::object()};
    }
};

} // namespace

TEST(research_plugin_end_to_end_through_host_admission) {
    TempRoot temp;
    temp.write("charter.json", charter_document());
    temp.write("plan.json", plan_document());
    agent::test::XdgGuard xdg("research-plugin-host-e2e");
    agent::ToolRegistry tools;
    tools.register_tool(std::make_unique<FixtureReadTool>(), "host",
                        agent::ToolMeta{"reading", agent::ToolRole::Read});
    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    agent::Config cfg;
    cfg.mode = agent::AgentMode::Yolo;
    cfg.stream = false;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    cfg.log_path = (temp.root / "agent.log").string();
    executor.set_config(cfg);
    executor.set_max(1);
    executor.set_tasks(&tasks);
    executor.set_factory([](const agent::Config&) {
        auto fake = std::make_unique<agent_test::FakeLLMClient>();
        agent_test::FakeReply reply;
        reply.content = "fixture report";
        reply.prompt_tokens = 5;
        reply.completion_tokens = 2;
        fake->script.push_back(std::move(reply));
        return fake;
    });
    agent::HostAdmission admission;
    admission.attach(tasks, executor, tools);
    agent::HostServices host;
    host.tasks = &tasks;
    host.subagents = &executor;
    host.admission = &admission;
    agent::Workspace workspace;
    agent::PluginRuntime runtime(tools, cfg, workspace);
    runtime.attach_host_services(host);
    auto plugin = std::make_shared<ResearchPlugin>(temp.root);
    ResearchPlugin* raw = plugin.get();
    runtime.add(plugin, true);
    runtime.start(/*use_persisted_state=*/false);
    const std::string project = temp.root.string();
    PluginOwnerScope scope("window-1", project);
    CommandSpec spec = raw->command_spec();
    ASSERT_TRUE(spec.handlers.at("start")((temp.root / "charter.json").string())
                    .find("awaiting approval") != std::string::npos);
    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("plan")((temp.root / "plan.json").string()).find("adopted") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("run")("").find("executing") != std::string::npos);
    const std::string launched = spec.handlers.at("launch")("leg-baseline attempt-1");
    ASSERT_TRUE(launched.find("launched leg-baseline attempt-1 as task") != std::string::npos);
    const bool terminal = agent::test::wait_until([&] {
        raw->tick();
        const AttemptScan scan = AttemptLedger(temp.root).scan("res-cache-prefill");
        return !scan.records.empty() && scan.records[0].settled;
    });
    ASSERT_TRUE(terminal);
    raw->tick();
    (void)runtime.status().render(agent::StatusSnapshot{});
    const AttemptScan scan = AttemptLedger(temp.root).scan("res-cache-prefill");
    ASSERT_EQ(scan.records.size(), 1u);
    ASSERT_TRUE(scan.records[0].outcome == agent::plugins::research::AttemptOutcome::Succeeded);
    ASSERT_TRUE(scan.records[0].usage_known);
    ASSERT_EQ(scan.records[0].prompt_tokens, 5u);
    ASSERT_EQ(scan.records[0].completion_tokens, 2u);
    runtime.shutdown();
}

TEST(research_plugin_drives_a_session_and_renders_it) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_TRUE(plugin.status_text().empty());
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("no research session yet") !=
                std::string::npos);

    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_TRUE(spec.handlers.at("start")(charter).find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(plugin.status_text().find("res-cache-prefill") != std::string::npos);
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("research res-cache-prefill") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("status")("").find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("inspect")("").find("question:") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("legs")("").find("no plan adopted") != std::string::npos);

    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    const std::string plan = temp.write("plan.json", plan_document()).string();
    ASSERT_TRUE(spec.handlers.at("plan")(plan).find("adopted") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("run")("").find("executing") != std::string::npos);
    ASSERT_TRUE(plugin.panel_spec().lines(80).size() >= 2);
    ASSERT_TRUE(spec.handlers.at("pause")("").find("paused") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("resume")("").find("resumed") != std::string::npos);
    const std::string proposal = temp.write("proposal.json", proposal_document()).string();
    ASSERT_TRUE(spec.handlers.at("propose")(proposal).find("proposed") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("decide")("1 accept narrowed").find("accepted") !=
                std::string::npos);
    const fs::path dir = temp.root / "export";
    fs::create_directories(dir);
    ASSERT_TRUE(spec.handlers.at("export")(dir.string()).find("exported") != std::string::npos);
    plugin.tick();
    ASSERT_TRUE(spec.handlers.at("cancel")("stop").find("cancelled") != std::string::npos);

    plugin.shutdown();
    ASSERT_TRUE(plugin.status_text().empty());
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("no research session yet") !=
                std::string::npos);
}

TEST(research_plugin_renders_a_proposal_and_recreates_after_shutdown) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_TRUE(spec.handlers.at("start")(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    ASSERT_TRUE(
        spec.handlers.at("propose")(temp.write("proposal.json", proposal_document()).string())
            .find("proposed") != std::string::npos);

    const std::vector<std::string> lines = plugin.panel_spec().lines(80);
    bool has_proposal = false;
    for (const std::string& line : lines)
        has_proposal = has_proposal || line.rfind("proposal rev", 0) == 0;
    ASSERT_TRUE(has_proposal);
    ASSERT_TRUE(plugin.status_text().find("res-cache-prefill") != std::string::npos);

    plugin.shutdown();
    plugin.tick();
    ASSERT_TRUE(spec.handlers.at("status")("").rfind("error:", 0) == 0);
}
