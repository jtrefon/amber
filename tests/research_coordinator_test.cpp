#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_host.h"
#include "tests/test_util.h"
#include "fake_llm.h"

#include "agent/event_bus.h"
#include "agent/host_admission.h"
#include "agent/sha256.h"
#include "agent/subagent.h"
#include "agent/task.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <vector>

using agent::plugins::research::AttemptIntent;
using agent::plugins::research::AttemptLedger;
using agent::plugins::research::AttemptReservation;
using agent::plugins::research::classify_measurement;
using agent::plugins::research::confine_candidate;
using agent::plugins::research::DomainStatus;
using agent::plugins::research::MeasurementClass;
using agent::plugins::research::ResearchCharter;
using agent::plugins::research::ResearchCoordinator;
using agent::plugins::research::ResearchLeg;
using agent::plugins::research::ResearchPhase;
using agent::plugins::research::ResearchPlan;
using agent::plugins::research::ResearchSession;
namespace fs = std::filesystem;

namespace {

ResearchCharter coordinator_charter() {
    ResearchCharter charter;
    charter.id = "res-cache-prefill";
    charter.revision = 1;
    charter.question = "Does the prefix stay cached when the brief moves?";
    charter.objective = "Measure cache reads before and after the move.";
    charter.methodology = "Compare one cached session against the same prompt.";
    charter.scope = "The prompt-cache prefix only.";
    charter.evidence_inclusion = "Measured cache reads from the fixture.";
    charter.evidence_exclusion = "Live provider calls.";
    charter.stopping_criteria = "Both arms recorded, or the budget exhausted.";
    charter.evaluator = "The recorded read count is unchanged.";
    charter.baseline = "The brief rides the user channel.";
    charter.deliverables = {"A recorded comparison."};
    return charter;
}

ResearchPlan two_leg_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs.push_back(ResearchLeg{"leg-baseline", {}, "Record the cached prefix."});
    plan.legs.push_back(
        ResearchLeg{"leg-candidate", {"leg-baseline"}, "Record the prefix after the move."});
    return plan;
}

std::optional<ResearchSession> executing_session(ResearchCharter charter = coordinator_charter()) {
    std::optional<ResearchSession> session = ResearchSession::create(std::move(charter));
    if (!session || !session->submit_for_approval().ok())
        return std::nullopt;
    if (!session->approve({session->charter().revision, session->digest()}).ok())
        return std::nullopt;
    if (!session->adopt_plan(two_leg_plan(), 0).ok() || !session->start_execution().ok())
        return std::nullopt;
    return session;
}

std::optional<ResearchSession> planned_session() {
    std::optional<ResearchSession> session = ResearchSession::create(coordinator_charter());
    if (!session || !session->submit_for_approval().ok())
        return std::nullopt;
    if (!session->approve({session->charter().revision, session->digest()}).ok())
        return std::nullopt;
    if (!session->adopt_plan(two_leg_plan(), 0).ok())
        return std::nullopt;
    return session;
}

AttemptIntent candidate_intent(const ResearchSession& session) {
    AttemptIntent intent;
    intent.research_id = session.charter().id;
    intent.leg_id = "leg-candidate";
    intent.attempt_id = "attempt-1";
    intent.charter_revision = session.charter().revision;
    return intent;
}

} // namespace

TEST(research_coordinator_refuses_a_leg_until_its_dependency_is_done) {
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->phase() == ResearchPhase::Execute);
    ResearchCoordinator coordinator;
    const AttemptIntent intent = candidate_intent(*session);

    const auto blocked = coordinator.admit(*session, intent, {}, 0);
    ASSERT_TRUE(blocked.status == DomainStatus::Refused);

    const auto open = coordinator.admit(*session, intent, {"leg-baseline"}, 0);
    ASSERT_TRUE(open.ok());

    const auto capped = coordinator.admit(*session, intent, {"leg-baseline"}, 1);
    ASSERT_TRUE(capped.status == DomainStatus::Refused);

    AttemptIntent stale = intent;
    stale.charter_revision = intent.charter_revision + 1;
    const auto behind = coordinator.admit(*session, stale, {"leg-baseline"}, 0);
    ASSERT_TRUE(behind.status == DomainStatus::Stale);
}

TEST(research_coordinator_refuses_a_leg_outside_the_plan) {
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    ResearchCoordinator coordinator;
    const AttemptIntent intent = candidate_intent(*session);
    AttemptIntent foreign = intent;
    foreign.research_id = "other-research";
    ASSERT_TRUE(coordinator.admit(*session, foreign, {"leg-baseline"}, 0).status ==
                DomainStatus::Invalid);

    AttemptIntent unknown = intent;
    unknown.leg_id = "leg-missing";
    ASSERT_TRUE(coordinator.admit(*session, unknown, {"leg-baseline"}, 0).status ==
                DomainStatus::Invalid);

    AttemptIntent baseline = intent;
    baseline.leg_id = "leg-baseline";
    baseline.attempt_id = "attempt-base";
    ASSERT_TRUE(coordinator.admit(*session, baseline, {}, 0).ok());

    AttemptIntent malformed = intent;
    malformed.attempt_id = "Attempt";
    ASSERT_TRUE(coordinator.admit(*session, malformed, {"leg-baseline"}, 0).status ==
                DomainStatus::Invalid);
}

TEST(research_attempt_stays_reserved_until_a_result_is_recorded) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempts";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    const AttemptIntent intent = candidate_intent(*session);
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {"leg-baseline"}, 0).ok());

    AttemptLedger restarted(root);
    const std::vector<AttemptReservation> pending = restarted.open(session->charter().id);
    ASSERT_TRUE(pending.size() == 1);
    ASSERT_TRUE(pending[0].intent.attempt_id == intent.attempt_id);
    ASSERT_TRUE(!pending[0].settled);

    AttemptIntent second = intent;
    second.attempt_id = "attempt-2";
    second.leg_id = "leg-baseline";
    ASSERT_TRUE(restarted.reserve(*session, second, {}, 0).status == DomainStatus::Refused);
    ASSERT_TRUE(restarted.reserve(*session, intent, {"leg-baseline"}, 0).status ==
                DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_attempt_settles_once) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-settle";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    const AttemptIntent intent = candidate_intent(*session);
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {"leg-baseline"}, 0).ok());
    ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, true).ok());
    ASSERT_TRUE(ledger.open(session->charter().id).empty());
    ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, false).status ==
                DomainStatus::Refused);
    ASSERT_TRUE(ledger.settle(session->charter().id, "attempt-missing", false).status ==
                DomainStatus::Invalid);
    fs::remove_all(root);
}

TEST(research_attempt_does_not_refund_an_unknown_token_spend) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-budget";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 10;
    charter.limits.max_concurrent_legs = 2;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptIntent spent = candidate_intent(*session);
    spent.leg_id = "leg-baseline";
    spent.attempt_id = "attempt-spend";
    spent.token_reserve = 10;
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, spent, {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session->charter().id, spent.attempt_id, false).ok());

    AttemptIntent retry = spent;
    retry.attempt_id = "attempt-retry";
    retry.token_reserve = 1;
    ASSERT_TRUE(ledger.reserve(*session, retry, {}, 0).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_leg_stops_after_three_attempts) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-retries";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.max_concurrent_legs = 1;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    for (int n = 1; n <= 3; ++n) {
        AttemptIntent intent = candidate_intent(*session);
        intent.leg_id = "leg-baseline";
        intent.attempt_id = "attempt-" + std::to_string(n);
        ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());
        ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, false).ok());
    }
    AttemptIntent fourth = candidate_intent(*session);
    fourth.leg_id = "leg-baseline";
    fourth.attempt_id = "attempt-4";
    ASSERT_TRUE(ledger.reserve(*session, fourth, {}, 0).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_reconcile_does_not_replay_an_unknown_attempt) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-reconcile";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    const AttemptIntent intent = candidate_intent(*session);
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {"leg-baseline"}, 0).ok());
    ASSERT_TRUE(ledger.reconcile(session->charter().id, intent.attempt_id).status ==
                DomainStatus::Refused);
    const fs::path result =
        root / session->charter().id / "attempts" / (intent.attempt_id + ".result.json");
    ASSERT_TRUE(!fs::exists(result));
    ASSERT_TRUE(ledger.open(session->charter().id).size() == 1);
    ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, false).ok());
    ASSERT_TRUE(ledger.reconcile(session->charter().id, intent.attempt_id).ok());
    ASSERT_TRUE(ledger.open(session->charter().id).empty());
    fs::remove_all(root);
}

TEST(research_conclusion_waits_until_every_leg_is_settled) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-conclude";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.conclude(*session).status == DomainStatus::Refused);

    AttemptIntent baseline = candidate_intent(*session);
    baseline.leg_id = "leg-baseline";
    baseline.attempt_id = "attempt-base";
    ASSERT_TRUE(ledger.reserve(*session, baseline, {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session->charter().id, baseline.attempt_id, true).ok());
    ASSERT_TRUE(ledger.conclude(*session).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_conclusion_accepts_a_session_whose_legs_are_settled) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-conclude-done";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    AttemptIntent baseline = candidate_intent(*session);
    baseline.leg_id = "leg-baseline";
    baseline.attempt_id = "attempt-base";
    ASSERT_TRUE(ledger.reserve(*session, baseline, {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session->charter().id, baseline.attempt_id, true).ok());
    const AttemptIntent candidate = candidate_intent(*session);
    ASSERT_TRUE(ledger.reserve(*session, candidate, {"leg-baseline"}, 0).ok());
    ASSERT_TRUE(ledger.conclude(*session).status == DomainStatus::Refused);
    ASSERT_TRUE(ledger.settle(session->charter().id, candidate.attempt_id, true).ok());
    ASSERT_TRUE(ledger.conclude(*session).ok());
    fs::remove_all(root);
}

TEST(research_attempt_stops_when_wall_time_is_spent_or_unknown) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-wall";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.wall_seconds = 10;
    charter.limits.max_concurrent_legs = 2;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptIntent over = candidate_intent(*session);
    over.leg_id = "leg-baseline";
    over.attempt_id = "attempt-over";
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, over, {}, 11).status == DomainStatus::Refused);
    AttemptIntent unknown = over;
    unknown.attempt_id = "attempt-unknown";
    ASSERT_TRUE(ledger.reserve(*session, unknown, {}, std::nullopt).status ==
                DomainStatus::Refused);
    AttemptIntent inside = over;
    inside.attempt_id = "attempt-inside";
    ASSERT_TRUE(ledger.reserve(*session, inside, {}, 10).ok());
    fs::remove_all(root);
}

TEST(research_attempt_stops_when_the_storage_budget_is_spent) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-storage";
    fs::remove_all(root);
    ResearchCharter tight = coordinator_charter();
    tight.limits.storage_bytes = 1;
    const std::optional<ResearchSession> session = executing_session(tight);
    ASSERT_TRUE(session.has_value());
    AttemptIntent intent = candidate_intent(*session);
    intent.leg_id = "leg-baseline";
    intent.attempt_id = "attempt-store";
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).status == DomainStatus::Refused);

    ResearchCharter roomy = coordinator_charter();
    roomy.limits.storage_bytes = 64ull * 1024;
    const std::optional<ResearchSession> wide = executing_session(roomy);
    ASSERT_TRUE(wide.has_value());
    AttemptIntent fits = candidate_intent(*wide);
    fits.leg_id = "leg-baseline";
    fits.attempt_id = "attempt-fits";
    ASSERT_TRUE(ledger.reserve(*wide, fits, {}, 0).ok());
    fs::remove_all(root);
}

TEST(research_candidate_cannot_reach_the_evaluator_or_leave_the_worktree) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-candidate-confine";
    fs::remove_all(root);
    const fs::path worktree = root / "worktree";
    const fs::path evaluator = worktree / "evaluator";
    const fs::path candidate = worktree / "candidate";
    const fs::path outside = root / "outside";
    fs::create_directories(evaluator);
    fs::create_directories(candidate);
    fs::create_directories(outside);
    fs::create_symlink(outside, worktree / "leak");
    fs::create_symlink(worktree / "loop", worktree / "loop");

    ASSERT_TRUE(confine_candidate(worktree, evaluator, candidate).ok());
    ASSERT_TRUE(confine_candidate(worktree, evaluator, evaluator).status == DomainStatus::Refused);
    ASSERT_TRUE(confine_candidate(worktree, evaluator, evaluator / "score").status ==
                DomainStatus::Refused);
    ASSERT_TRUE(confine_candidate(worktree, evaluator, outside).status == DomainStatus::Refused);
    ASSERT_TRUE(
        confine_candidate(worktree, evaluator, candidate / ".." / ".." / "outside").status ==
        DomainStatus::Refused);
    ASSERT_TRUE(confine_candidate(worktree, evaluator, worktree / "leak").status ==
                DomainStatus::Refused);
    ASSERT_TRUE(confine_candidate(worktree, evaluator, worktree / "loop").status ==
                DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_measurement_classifies_a_matched_baseline) {
    ASSERT_TRUE(classify_measurement(10, 8, 1, true) == MeasurementClass::Regression);
    ASSERT_TRUE(classify_measurement(8, 10, 1, true) == MeasurementClass::Improvement);
    ASSERT_TRUE(classify_measurement(8, 8.5, 1, true) == MeasurementClass::Inconclusive);
    ASSERT_TRUE(classify_measurement(8, 5, 1, false) == MeasurementClass::Improvement);
    ASSERT_TRUE(classify_measurement(5, 8, 1, false) == MeasurementClass::Regression);
    ASSERT_TRUE(classify_measurement(0, 0, -1, true) == MeasurementClass::Invalid);
    const double missing = std::numeric_limits<double>::quiet_NaN();
    ASSERT_TRUE(classify_measurement(missing, 1, 1, true) == MeasurementClass::Invalid);
}

TEST(research_measurement_rejects_a_non_finite_candidate_or_tolerance) {
    const double missing = std::numeric_limits<double>::quiet_NaN();
    ASSERT_TRUE(classify_measurement(1, missing, 1, true) == MeasurementClass::Invalid);
    ASSERT_TRUE(classify_measurement(1, 1, missing, true) == MeasurementClass::Invalid);
}

TEST(research_coordinator_refuses_work_before_execution) {
    const std::optional<ResearchSession> drafted = ResearchSession::create(coordinator_charter());
    ASSERT_TRUE(drafted.has_value());
    ResearchCoordinator coordinator;
    const AttemptIntent drafted_intent = candidate_intent(*drafted);
    ASSERT_TRUE(coordinator.admit(*drafted, drafted_intent, {}, 0).status == DomainStatus::Refused);
    AttemptLedger ledger(std::filesystem::temp_directory_path() /
                         "amber-research-before-execution");
    ASSERT_TRUE(ledger.conclude(*drafted).status == DomainStatus::Refused);

    const std::optional<ResearchSession> planned = planned_session();
    ASSERT_TRUE(planned.has_value());
    const AttemptIntent intent = candidate_intent(*planned);
    ASSERT_TRUE(coordinator.admit(*planned, intent, {"leg-baseline"}, 0).status ==
                DomainStatus::Refused);
    ASSERT_TRUE(ledger.conclude(*planned).status == DomainStatus::Refused);
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "amber-research-before-execution");
}

TEST(research_attempt_rejects_a_malformed_id_and_an_oversized_reserve) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-malformed";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 10;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    AttemptIntent foreign = candidate_intent(*session);
    foreign.leg_id = "leg-baseline";
    foreign.research_id = "Nope";
    ASSERT_TRUE(ledger.reserve(*session, foreign, {}, 0).status == DomainStatus::Invalid);
    AttemptIntent malformed = candidate_intent(*session);
    malformed.leg_id = "leg-baseline";
    malformed.attempt_id = "Nope";
    ASSERT_TRUE(ledger.reserve(*session, malformed, {}, 0).status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.settle(session->charter().id, "Nope", true).status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.reconcile("Nope", "attempt-1").status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.open("Nope").empty());
    ASSERT_TRUE(ledger.reconcile(session->charter().id, "attempt-missing").status ==
                DomainStatus::Invalid);
    AttemptIntent oversized = candidate_intent(*session);
    oversized.leg_id = "leg-baseline";
    oversized.attempt_id = "attempt-huge";
    oversized.token_reserve = 11;
    ASSERT_TRUE(ledger.reserve(*session, oversized, {}, 0).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_attempt_ignores_a_file_that_is_not_a_reservation) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-junk";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.max_concurrent_legs = 2;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptIntent intent = candidate_intent(*session);
    intent.leg_id = "leg-baseline";
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());

    const fs::path dir = root / session->charter().id / "attempts";
    std::ofstream(dir / "notes.txt") << "note";
    std::ofstream(dir / "x") << "x";
    fs::create_directory(dir / "nested");
    std::ofstream(dir / "broken.json") << "{";
    std::ofstream(dir / "schema.json") << R"({"schema":2})";
    std::ofstream(dir / "nocheck.json") << R"({"schema":1})";
    std::ofstream(dir / "badcheck.json") << R"({"schema":1,"checksum":1})";
    std::ofstream(dir / "nopayload.json") << R"({"schema":1,"checksum":"abc"})";
    std::ofstream(dir / "badpayload.json") << R"({"schema":1,"checksum":"abc","payload":1})";
    nlohmann::json payload = {{"note", "kept"}};
    nlohmann::json body;
    body["schema"] = 1;
    body["payload"] = payload;
    body["checksum"] = agent::sha256_hex(payload.dump());
    std::ofstream(dir / "notoken.json") << body.dump();
    payload = {{"token_reserve", "many"}};
    body["payload"] = payload;
    body["checksum"] = agent::sha256_hex(payload.dump());
    std::ofstream(dir / "texttoken.json") << body.dump();
    body["checksum"] = std::string(64, '0');
    std::ofstream(dir / "mismatch.json") << body.dump();
    std::ofstream(dir / "locked.json") << "{}";
    ::chmod((dir / "locked.json").c_str(), 0000);

    ASSERT_TRUE(ledger.open(session->charter().id).size() == 1);
    AttemptIntent second = intent;
    second.attempt_id = "attempt-2";
    ASSERT_TRUE(ledger.reserve(*session, second, {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, true).ok());
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).status == DomainStatus::Refused);
    ASSERT_TRUE(ledger.settle(session->charter().id, intent.attempt_id, true).status ==
                DomainStatus::Refused);
    ASSERT_TRUE(ledger.settle(session->charter().id, "attempt-missing", false).status ==
                DomainStatus::Invalid);
    ::chmod((dir / "locked.json").c_str(), 0644);
    fs::remove_all(root);
}

namespace {

class HostAdmissionWorkspace {
public:
    HostAdmissionWorkspace() : dir(fs::temp_directory_path() / "amber-research-host-admission") {
        fs::remove_all(dir);
        fs::create_directories(dir);
        previous = agent::Workspace::project_root();
        agent::Workspace::set_root(dir.string());
    }
    ~HostAdmissionWorkspace() {
        agent::Workspace::set_root(previous);
        fs::remove_all(dir);
    }
    HostAdmissionWorkspace(const HostAdmissionWorkspace&) = delete;
    HostAdmissionWorkspace& operator=(const HostAdmissionWorkspace&) = delete;

    fs::path dir;
    std::string previous;
};

class ProbeReadTool : public agent::Tool {
public:
    explicit ProbeReadTool(std::atomic<int>* ran) : ran_(ran) {}
    std::string name() const noexcept override { return "probe_read"; }
    std::string description() const noexcept override { return "read-only probe"; }
    agent::json parameters_schema() const override { return {{"type", "object"}}; }
    bool is_read_only() const noexcept override { return true; }
    bool requires_approval(const agent::json&) const noexcept override { return true; }
    std::string summarize(const agent::json&) const override { return "read the probe"; }
    agent::ToolResult execute(const agent::json&) const override {
        ran_->fetch_add(1);
        return agent::ToolResult{true, "probe ok", "", agent::json::object()};
    }

private:
    std::atomic<int>* ran_;
};

class ProbeWriteTool : public agent::Tool {
public:
    std::string name() const noexcept override { return "probe_write"; }
    std::string description() const noexcept override { return "write probe"; }
    agent::json parameters_schema() const override { return {{"type", "object"}}; }
    bool is_read_only() const noexcept override { return false; }
    agent::ToolResult execute(const agent::json&) const override {
        return agent::ToolResult{false, "", "must not run", agent::json::object()};
    }
};

agent::HostWorkRequest base_host_request(const std::string& dir) {
    agent::HostWorkRequest request;
    request.correlation_id = "res-cache-prefill:leg-baseline:attempt-1";
    request.owner_id = "window-1";
    request.project_root = dir;
    request.label = "research baseline";
    request.goal = "Inspect the controlled fixture and report what you found.";
    request.context = "Charter fixture context. No shell, no network.";
    request.expect = "Report the observed fixture result.";
    request.max_turns = 2;
    return request;
}

} // namespace

TEST(research_host_admission_clamps_yolo_and_restricts_tools) {
    HostAdmissionWorkspace workspace;
    agent::ToolRegistry host_tools;
    std::atomic<int> ran{0};
    std::atomic<int> approvals{0};
    host_tools.register_tool(std::make_unique<ProbeReadTool>(&ran), "host",
                             agent::ToolMeta{"reading", agent::ToolRole::Read});
    host_tools.register_tool(std::make_unique<ProbeWriteTool>(), "host",
                             agent::ToolMeta{"writing", agent::ToolRole::Write});

    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    agent::Config cfg;
    cfg.mode = agent::AgentMode::Yolo;
    cfg.stream = false;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    cfg.log_path = (workspace.dir / "agent.log").string();
    executor.set_config(cfg);
    executor.set_max(1);
    executor.set_tasks(&tasks);
    agent::AgentHooks hooks;
    hooks.on_approval = [&approvals](const std::string&, const agent::json&, const std::string&) {
        approvals.fetch_add(1);
        return agent::Approval::Deny;
    };
    executor.set_hooks(hooks);
    std::atomic<int> seen_mode{-1};
    executor.set_factory([&seen_mode](const agent::Config& child_cfg) {
        seen_mode.store(static_cast<int>(child_cfg.mode));
        auto fake = std::make_unique<agent_test::FakeLLMClient>();
        agent_test::FakeReply call;
        call.tool_calls =
            agent::json::array({{{"id", "call_1"},
                                 {"type", "function"},
                                 {"function", {{"name", "probe_read"}, {"arguments", "{}"}}}}});
        fake->script.push_back(std::move(call));
        agent_test::FakeReply reply;
        reply.content = "fixture report";
        reply.prompt_tokens = 7;
        reply.completion_tokens = 3;
        fake->script.push_back(std::move(reply));
        return fake;
    });

    agent::HostAdmission admission;
    admission.attach(tasks, executor, host_tools);
    agent::HostWorkRequest request = base_host_request(workspace.dir.string());
    request.tools = {"probe_read"};
    const agent::HostAdmissionResult accepted = admission.submit(request);
    ASSERT_TRUE(accepted.accepted);
    ASSERT_FALSE(accepted.task_id.empty());
    const bool terminal = agent::test::wait_until([&] {
        const auto record = tasks.get(accepted.task_id);
        return record && agent::task_state_terminal(record->state);
    });
    ASSERT_TRUE(terminal);

    const agent::HostWorkSnapshot snapshot = admission.snapshot(accepted.task_id, "window-1");
    ASSERT_TRUE(snapshot.found);
    ASSERT_TRUE(snapshot.state == agent::HostWorkState::Succeeded);
    ASSERT_EQ(snapshot.owner_id, std::string("window-1"));
    ASSERT_TRUE(snapshot.usage_measured);
    ASSERT_EQ(snapshot.prompt_tokens, 7L);
    ASSERT_EQ(snapshot.completion_tokens, 3L);
    ASSERT_TRUE(snapshot.summary.find("fixture report") != std::string::npos);
    // The host is configured Yolo, but admission clamps the child to Write and
    // runs the inherited approval hook instead of auto-allowing the probe. The
    // restricted registry carries only the read-only tool.
    ASSERT_TRUE(seen_mode.load() == static_cast<int>(agent::AgentMode::Write));
    ASSERT_EQ(approvals.load(), 1);
    ASSERT_EQ(ran.load(), 0);
    const agent::TaskRecord record = *tasks.get(accepted.task_id);
    ASSERT_TRUE(record.kind == agent::TaskKind::Worker);
    ASSERT_EQ(record.owner.owner_id, std::string("window-1"));

    ASSERT_FALSE(admission.snapshot(accepted.task_id, "other-owner").found);
    ASSERT_TRUE(admission.cancel(accepted.task_id, "other-owner") ==
                agent::HostCancelOutcome::NotOwner);
}

TEST(research_host_admission_refuses_unsupported_scope_and_caps) {
    HostAdmissionWorkspace workspace;
    agent::ToolRegistry host_tools;
    std::atomic<int> ran{0};
    host_tools.register_tool(std::make_unique<ProbeReadTool>(&ran), "host",
                             agent::ToolMeta{"reading", agent::ToolRole::Read});
    host_tools.register_tool(std::make_unique<ProbeWriteTool>(), "host",
                             agent::ToolMeta{"writing", agent::ToolRole::Write});

    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    executor.set_tasks(&tasks);
    agent::HostAdmission admission;
    admission.attach(tasks, executor, host_tools);
    agent::HostAdmission unattached;
    ASSERT_TRUE(unattached.submit(base_host_request(workspace.dir.string())).failure ==
                agent::HostAdmissionFailure::Unavailable);
    ASSERT_FALSE(unattached.snapshot("task", "owner").found);
    ASSERT_TRUE(unattached.cancel("task", "owner") == agent::HostCancelOutcome::NotFound);
    ASSERT_TRUE(admission.cancel("missing-task", "window-1") == agent::HostCancelOutcome::NotFound);

    agent::HostWorkRequest write = base_host_request(workspace.dir.string());
    write.tools = {"probe_write"};
    const agent::HostAdmissionResult refused_write = admission.submit(write);
    ASSERT_FALSE(refused_write.accepted);
    ASSERT_TRUE(refused_write.failure == agent::HostAdmissionFailure::UnsupportedScope);
    ASSERT_FALSE(refused_write.retryable);

    agent::HostWorkRequest missing = base_host_request(workspace.dir.string());
    missing.tools = {"probe_missing"};
    ASSERT_TRUE(admission.submit(missing).failure == agent::HostAdmissionFailure::UnsupportedScope);

    agent::HostWorkRequest worktree = base_host_request(workspace.dir.string());
    worktree.worktree = (workspace.dir / "isolated").string();
    ASSERT_TRUE(admission.submit(worktree).failure ==
                agent::HostAdmissionFailure::UnsupportedScope);

    agent::HostWorkRequest ownerless = base_host_request(workspace.dir.string());
    ownerless.owner_id.clear();
    ASSERT_TRUE(admission.submit(ownerless).failure == agent::HostAdmissionFailure::Invalid);

    agent::TaskService capped(bus, agent::TaskLimits{0, 0, 0, 0, 1, 0, 1, 0});
    agent::TaskRecord occupied;
    occupied.kind = agent::TaskKind::Worker;
    occupied.owner.owner_id = "window-1";
    occupied.label = "already queued";
    ASSERT_FALSE(capped.create(occupied).empty());
    agent::SubAgentExecutor capped_executor;
    capped_executor.set_tasks(&capped);
    agent::HostAdmission capped_admission;
    capped_admission.attach(capped, capped_executor, host_tools);
    const agent::HostAdmissionResult capped_result =
        capped_admission.submit(base_host_request(workspace.dir.string()));
    ASSERT_FALSE(capped_result.accepted);
    ASSERT_TRUE(capped_result.failure == agent::HostAdmissionFailure::LimitReached);
    ASSERT_FALSE(capped_result.retryable);
    ASSERT_TRUE(capped_result.error.find("do not retry") != std::string::npos);
}

namespace {

using agent::plugins::research::AttemptAccounting;
using agent::plugins::research::AttemptBinding;
using agent::plugins::research::AttemptOutcome;
using agent::plugins::research::AttemptRecord;
using agent::plugins::research::AttemptScan;
using agent::plugins::research::HostLaunchContext;
using agent::plugins::research::HostLaunchReport;
using agent::plugins::research::ResearchHostEngine;

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

class FakeHostPort : public agent::HostAdmissionPort {
public:
    agent::HostAdmissionResult next = agent::HostAdmissionResult::ok("task_1");
    std::vector<agent::HostWorkRequest> requests;
    std::map<std::string, agent::HostWorkSnapshot> snapshots;
    std::map<std::string, agent::HostCancelOutcome> cancel_results;
    std::function<void(const agent::HostWorkRequest&)> on_submit;
    mutable int snapshot_calls = 0;
    int cancel_calls = 0;
    std::vector<std::string> cancels;

    agent::HostAdmissionResult submit(const agent::HostWorkRequest& request) override {
        requests.push_back(request);
        if (on_submit)
            on_submit(request);
        const agent::HostAdmissionResult result = next;
        if (result.accepted && snapshots.count(result.task_id) == 0) {
            agent::HostWorkSnapshot snapshot;
            snapshot.found = true;
            snapshot.task_id = result.task_id;
            snapshot.owner_id = request.owner_id;
            snapshot.state = agent::HostWorkState::Running;
            snapshots[result.task_id] = std::move(snapshot);
        }
        return result;
    }

    agent::HostWorkSnapshot snapshot(const std::string& task_id,
                                     const std::string& owner_id) const override {
        ++snapshot_calls;
        const auto found = snapshots.find(task_id);
        if (found == snapshots.end() || found->second.owner_id != owner_id)
            return {};
        return found->second;
    }

    agent::HostCancelOutcome cancel(const std::string& task_id,
                                    const std::string& owner_id) override {
        ++cancel_calls;
        cancels.push_back(task_id);
        const auto found = snapshots.find(task_id);
        if (found == snapshots.end())
            return agent::HostCancelOutcome::NotFound;
        if (found->second.owner_id != owner_id)
            return agent::HostCancelOutcome::NotOwner;
        const auto configured = cancel_results.find(task_id);
        const agent::HostCancelOutcome outcome = configured == cancel_results.end()
                                                     ? agent::HostCancelOutcome::Cancelled
                                                     : configured->second;
        if (outcome == agent::HostCancelOutcome::Cancelled)
            found->second.state = agent::HostWorkState::Cancelled;
        if (outcome == agent::HostCancelOutcome::Unknown)
            found->second.state = agent::HostWorkState::Unknown;
        return outcome;
    }
};

ResearchPlan fixture_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs.push_back(ResearchLeg{"leg-baseline", {}, "fixture"});
    plan.legs.push_back(ResearchLeg{"leg-candidate", {"leg-baseline"}, "fixture"});
    return plan;
}

std::optional<ResearchSession>
executing_fixture(const ResearchCharter& charter = coordinator_charter()) {
    std::optional<ResearchSession> session = ResearchSession::create(charter);
    if (!session || !session->submit_for_approval().ok())
        return std::nullopt;
    if (!session->approve({session->charter().revision, session->digest()}).ok())
        return std::nullopt;
    if (!session->adopt_plan(fixture_plan(), 0).ok() || !session->start_execution().ok())
        return std::nullopt;
    return session;
}

HostLaunchContext host_context(const std::string& owner, const std::string& project,
                               std::uint64_t reserve = 10) {
    HostLaunchContext context;
    context.owner_id = owner;
    context.project_root = project;
    context.token_reserve = reserve;
    context.max_turns = 2;
    context.tools = {"probe_read"};
    return context;
}

fs::path host_root(const std::string& name) {
    const fs::path root = fs::temp_directory_path() / ("amber-research-host-" + name);
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

AttemptIntent host_intent(const std::string& leg, const std::string& attempt,
                          const std::string& owner = "window-1", std::uint64_t reserve = 10) {
    AttemptIntent intent;
    intent.research_id = "res-cache-prefill";
    intent.leg_id = leg;
    intent.attempt_id = attempt;
    intent.charter_revision = 1;
    intent.token_reserve = reserve;
    intent.owner_id = owner;
    return intent;
}

std::optional<AttemptRecord> record_of(const fs::path& root, const std::string& attempt) {
    const AttemptScan scan = AttemptLedger(root).scan("res-cache-prefill");
    for (const AttemptRecord& record : scan.records)
        if (record.attempt_id == attempt)
            return record;
    return std::nullopt;
}

} // namespace

TEST(research_host_launch_reserves_before_submit_and_binds_task) {
    const fs::path root = host_root("launch");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    bool saw_reservation = false;
    port.on_submit = [&](const agent::HostWorkRequest& request) {
        const auto open = AttemptLedger(root).open("res-cache-prefill");
        saw_reservation = open.size() == 1 && open[0].intent.attempt_id == "attempt-1" &&
                          open[0].intent.owner_id == "window-1";
        ASSERT_TRUE(request.correlation_id.find("attempt-1") != std::string::npos);
        ASSERT_EQ(request.owner_id, std::string("window-1"));
    };
    ResearchHostEngine engine(root);
    const HostLaunchContext context = host_context("window-1", root.string());
    const HostLaunchReport report =
        engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
    ASSERT_TRUE(report.result.ok());
    ASSERT_TRUE(saw_reservation);
    ASSERT_EQ(report.task_id, std::string("task_1"));
    const auto binding = AttemptLedger(root).binding("res-cache-prefill", "attempt-1");
    ASSERT_TRUE(binding.has_value());
    ASSERT_EQ(binding->task_id, std::string("task_1"));
    ASSERT_EQ(binding->owner_id, std::string("window-1"));
    ASSERT_EQ(binding->leg_id, std::string("leg-baseline"));
    ASSERT_EQ(binding->charter_revision, 1u);
    ASSERT_EQ(AttemptLedger(root).open("res-cache-prefill").size(), 1u);
    fs::remove_all(root);
}

TEST(research_host_reconcile_settles_once_and_accounts_budget) {
    const fs::path root = host_root("reconcile");
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 10;
    const std::optional<ResearchSession> session = executing_fixture(charter);
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    const HostLaunchReport report =
        engine.launch(*session, "leg-baseline", "attempt-1",
                      host_context("window-1", root.string(), /*reserve=*/10), &port);
    ASSERT_TRUE(report.result.ok());
    port.snapshots["task_1"].state = agent::HostWorkState::Succeeded;
    port.snapshots["task_1"].usage_measured = true;
    port.snapshots["task_1"].prompt_tokens = 3;
    port.snapshots["task_1"].completion_tokens = 2;
    port.snapshots["task_1"].artifact_path = "artifacts/report.txt";
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->settled);
    ASSERT_TRUE(record->succeeded);
    ASSERT_TRUE(record->outcome == AttemptOutcome::Succeeded);
    ASSERT_EQ(record->task_id, std::string("task_1"));
    ASSERT_TRUE(record->usage_known);
    ASSERT_EQ(record->prompt_tokens, 3u);
    ASSERT_EQ(record->completion_tokens, 2u);
    ASSERT_EQ(record->artifact_path, std::string("artifacts/report.txt"));
    const fs::path result_file = root / "res-cache-prefill" / "attempts" / "attempt-1.result.json";
    const std::string bytes = read_text(result_file);
    ASSERT_FALSE(bytes.empty());
    const int snapshots_before = port.snapshot_calls;
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    ASSERT_TRUE(engine.reconcile_all(&port).ok());
    ASSERT_EQ(port.snapshot_calls, snapshots_before);
    ASSERT_EQ(read_text(result_file), bytes);
    ASSERT_EQ(AttemptLedger(root).scan("res-cache-prefill").records.size(), 1u);
    // Measured usage released the unused reservation: 5 tokens fit, 6 do not.
    AttemptLedger ledger(root);
    const AttemptIntent retry = host_intent("leg-baseline", "attempt-2", "window-1", 5);
    ASSERT_TRUE(ledger.reserve(*session, retry, {}, 0).ok());
    fs::remove_all(root);
}

TEST(research_host_reconcile_keeps_unknown_usage_charged_and_idempotent) {
    const fs::path root = host_root("unknown-usage");
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 10;
    const std::optional<ResearchSession> session = executing_fixture(charter);
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", root.string(), 10), &port)
                    .result.ok());
    port.snapshots["task_1"].state = agent::HostWorkState::Failed;
    port.snapshots["task_1"].usage_measured = false;
    port.snapshots["task_1"].error = "fixture failed";
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->outcome == AttemptOutcome::Failed);
    ASSERT_TRUE(record->retryable);
    ASSERT_FALSE(record->usage_known);
    AttemptIntent candidate = host_intent("leg-candidate", "attempt-c", "window-1", 1);
    candidate.research_id = "res-cache-prefill";
    // The failed attempt's unknown usage keeps its full reservation charged.
    ASSERT_TRUE(AttemptLedger(root).reserve(*session, candidate, {"leg-baseline"}, 0).status ==
                DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_host_reconcile_records_crash_gaps_without_replay) {
    const fs::path root = host_root("crash-gaps");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    FakeHostPort port;
    port.next = agent::HostAdmissionResult::ok("task_orphan");
    agent::HostWorkSnapshot orphan;
    orphan.found = true;
    orphan.task_id = "task_orphan";
    orphan.owner_id = "window-1";
    orphan.state = agent::HostWorkState::Succeeded;
    port.snapshots["task_orphan"] = orphan;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine.reconcile_all(&port).ok());
    const auto boundary = record_of(root, "attempt-1");
    ASSERT_TRUE(boundary.has_value());
    ASSERT_TRUE(boundary->settled);
    ASSERT_FALSE(boundary->succeeded);
    ASSERT_TRUE(boundary->outcome == AttemptOutcome::Unknown);
    ASSERT_FALSE(boundary->retryable);
    ASSERT_TRUE(port.requests.empty());
    ASSERT_EQ(port.cancel_calls, 0);
    // A recorded unknown gap is never replayed by reconcile and blocks a retry.
    ASSERT_TRUE(engine.reconcile_all(&port).ok());
    ASSERT_TRUE(port.requests.empty());
    AttemptIntent retry = host_intent("leg-baseline", "attempt-2");
    ASSERT_TRUE(ledger.reserve(*session, retry, {}, 0).status == DomainStatus::Refused);
    ASSERT_EQ(ledger.scan("res-cache-prefill").records.size(), 1u);
    fs::remove_all(root);
}

TEST(research_host_reconcile_rejects_owner_and_revision_mismatch) {
    const fs::path root = host_root("mismatch");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", root.string()), &port)
                    .result.ok());
    port.snapshots["task_1"].owner_id = "other-window";
    port.snapshots["task_1"].state = agent::HostWorkState::Succeeded;
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    const auto owner_mismatch = record_of(root, "attempt-1");
    ASSERT_TRUE(owner_mismatch.has_value());
    ASSERT_TRUE(owner_mismatch->outcome == AttemptOutcome::Unknown);
    ASSERT_FALSE(owner_mismatch->retryable);
    fs::remove_all(root);

    const fs::path revision_root = host_root("revision-mismatch");
    AttemptLedger ledger(revision_root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-2"), {}, 0).ok());
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-2", "task_2", "window-1").ok());
    agent::HostWorkSnapshot task2;
    task2.found = true;
    task2.task_id = "task_2";
    task2.owner_id = "window-1";
    task2.state = agent::HostWorkState::Succeeded;
    port.snapshots["task_2"] = task2;
    ResearchCharter revised_charter = coordinator_charter();
    revised_charter.revision = 2;
    std::optional<ResearchSession> revised = ResearchSession::create(revised_charter);
    ASSERT_TRUE(revised.has_value());
    ASSERT_TRUE(revised->submit_for_approval().ok());
    ASSERT_TRUE(revised->approve({revised->charter().revision, revised->digest()}).ok());
    ResearchPlan revised_plan = fixture_plan();
    revised_plan.base_charter_revision = 2;
    ASSERT_TRUE(revised->adopt_plan(revised_plan, 0).ok());
    ASSERT_TRUE(revised->start_execution().ok());
    ResearchHostEngine revision_engine(revision_root);
    ASSERT_TRUE(revision_engine.reconcile_attempt(*revised, "attempt-2", &port).status ==
                DomainStatus::Stale);
    const auto stale_record = record_of(revision_root, "attempt-2");
    ASSERT_TRUE(stale_record.has_value());
    ASSERT_FALSE(stale_record->settled);
    fs::remove_all(revision_root);
}

TEST(research_host_launch_refuses_caps_nonretryably_and_releases_confirmed_no_effect) {
    const fs::path root = host_root("cap");
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 10;
    const std::optional<ResearchSession> session = executing_fixture(charter);
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    port.next =
        agent::HostAdmissionResult::refused(agent::HostAdmissionFailure::LimitReached, false,
                                            "task limit reached (worker); do not retry");
    ResearchHostEngine engine(root);
    const HostLaunchReport report = engine.launch(
        *session, "leg-baseline", "attempt-1", host_context("window-1", root.string(), 10), &port);
    ASSERT_TRUE(report.result.status == DomainStatus::Refused);
    ASSERT_TRUE(report.nonretryable);
    const auto refused = record_of(root, "attempt-1");
    ASSERT_TRUE(refused.has_value());
    ASSERT_TRUE(refused->settled);
    ASSERT_TRUE(refused->outcome == AttemptOutcome::Refused);
    ASSERT_FALSE(refused->retryable);
    ASSERT_EQ(refused->task_id, std::string());
    ASSERT_TRUE(refused->usage_known);
    ASSERT_EQ(port.requests.size(), 1u);
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger
                    .reserve(*session, host_intent("leg-candidate", "attempt-c", "window-1", 10),
                             {"leg-baseline"}, 0)
                    .ok());
    // The refused leg cannot be retried, and no second submit is attempted.
    const HostLaunchReport again = engine.launch(*session, "leg-baseline", "attempt-2",
                                                 host_context("window-1", root.string(), 1), &port);
    ASSERT_TRUE(again.result.status == DomainStatus::Refused);
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_FALSE(record_of(root, "attempt-2").has_value());
    ASSERT_EQ(ledger.scan("res-cache-prefill").records.size(), 2u);
    fs::remove_all(root);
}

TEST(research_host_launch_rejects_unsupported_scope_without_reserving) {
    const fs::path root = host_root("scope");
    ResearchPlan unsupported = fixture_plan();
    unsupported.legs[0].strategy = "shell";
    std::optional<ResearchSession> session = ResearchSession::create(coordinator_charter());
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->submit_for_approval().ok());
    ASSERT_TRUE(session->approve({session->charter().revision, session->digest()}).ok());
    ASSERT_TRUE(session->adopt_plan(unsupported, 0).ok());
    ASSERT_TRUE(session->start_execution().ok());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    HostLaunchContext context = host_context("window-1", root.string());
    const HostLaunchReport strategy =
        engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
    ASSERT_TRUE(strategy.result.status == DomainStatus::Refused);
    ASSERT_TRUE(port.requests.empty());
    ASSERT_TRUE(AttemptLedger(root).open("res-cache-prefill").empty());
    fs::remove_all(root);
}

TEST(research_host_launch_refuses_worktree_scope_and_closed_owner) {
    const fs::path root = host_root("closed");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    HostLaunchContext isolated = host_context("window-1", root.string());
    isolated.worktree = (root / "isolated").string();
    ASSERT_TRUE(
        engine.launch(*session, "leg-baseline", "attempt-1", isolated, &port).result.status ==
        DomainStatus::Refused);
    HostLaunchContext closed = host_context("window-1", root.string());
    closed.owner_closed = true;
    ASSERT_TRUE(engine.launch(*session, "leg-baseline", "attempt-1", closed, &port).result.status ==
                DomainStatus::Refused);
    ASSERT_TRUE(port.requests.empty());
    ASSERT_TRUE(AttemptLedger(root).open("res-cache-prefill").empty());
    HostLaunchContext missing_port = host_context("window-1", root.string());
    ASSERT_TRUE(
        engine.launch(*session, "leg-baseline", "attempt-1", missing_port, nullptr).result.status ==
        DomainStatus::Unavailable);
    fs::remove_all(root);
}

TEST(research_host_close_owner_and_shutdown_cancel_or_record_unknown) {
    const fs::path root = host_root("owner-close");
    ResearchCharter charter = coordinator_charter();
    charter.limits.max_concurrent_legs = 2;
    std::optional<ResearchSession> session = ResearchSession::create(charter);
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->submit_for_approval().ok());
    ASSERT_TRUE(session->approve({session->charter().revision, session->digest()}).ok());
    ResearchPlan parallel;
    parallel.revision = 1;
    parallel.base_charter_revision = 1;
    parallel.legs.push_back(ResearchLeg{"leg-a", {}, "fixture"});
    parallel.legs.push_back(ResearchLeg{"leg-b", {}, "fixture"});
    ASSERT_TRUE(session->adopt_plan(parallel, 0).ok());
    ASSERT_TRUE(session->start_execution().ok());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    port.next = agent::HostAdmissionResult::ok("task_1");
    ASSERT_TRUE(
        engine
            .launch(*session, "leg-a", "attempt-1", host_context("window-1", root.string()), &port)
            .result.ok());
    port.next = agent::HostAdmissionResult::ok("task_2");
    ASSERT_TRUE(
        engine
            .launch(*session, "leg-b", "attempt-2", host_context("window-2", root.string()), &port)
            .result.ok());
    ASSERT_TRUE(engine.close_owner("window-1", &port).ok());
    const auto first = record_of(root, "attempt-1");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(first->settled);
    ASSERT_TRUE(first->outcome == AttemptOutcome::Cancelled);
    ASSERT_TRUE(first->retryable);
    ASSERT_TRUE(port.cancels.size() == 1u && port.cancels[0] == "task_1");
    ASSERT_TRUE(AttemptLedger(root).open("res-cache-prefill").size() == 1u);
    port.cancel_results["task_2"] = agent::HostCancelOutcome::Unknown;
    ASSERT_TRUE(engine.shutdown(&port).ok());
    const auto second = record_of(root, "attempt-2");
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(second->settled);
    ASSERT_TRUE(second->outcome == AttemptOutcome::Unknown);
    ASSERT_FALSE(second->retryable);
    ASSERT_TRUE(AttemptLedger(root).open("res-cache-prefill").empty());
    fs::remove_all(root);
}

TEST(research_host_launch_defaults_to_serial_concurrency) {
    const fs::path root = host_root("serial");
    std::optional<ResearchSession> session = ResearchSession::create(coordinator_charter());
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->submit_for_approval().ok());
    ASSERT_TRUE(session->approve({session->charter().revision, session->digest()}).ok());
    ResearchPlan parallel;
    parallel.revision = 1;
    parallel.base_charter_revision = 1;
    parallel.legs.push_back(ResearchLeg{"leg-a", {}, "fixture"});
    parallel.legs.push_back(ResearchLeg{"leg-b", {}, "fixture"});
    ASSERT_TRUE(session->adopt_plan(parallel, 0).ok());
    ASSERT_TRUE(session->start_execution().ok());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(
        engine
            .launch(*session, "leg-a", "attempt-1", host_context("window-1", root.string()), &port)
            .result.ok());
    const HostLaunchReport second = engine.launch(*session, "leg-b", "attempt-2",
                                                  host_context("window-1", root.string()), &port);
    ASSERT_TRUE(second.result.status == DomainStatus::Refused);
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_EQ(AttemptLedger(root).open("res-cache-prefill").size(), 1u);
    fs::remove_all(root);
}

TEST(research_host_reconcile_rejects_a_tampered_binding) {
    const fs::path root = host_root("tampered-binding");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    nlohmann::json payload = {{"research_id", "res-cache-prefill"},
                              {"attempt_id", "attempt-1"},
                              {"leg_id", "leg-other"},
                              {"charter_revision", 1},
                              {"task_id", "task_1"},
                              {"owner_id", "window-1"}};
    nlohmann::json body;
    body["schema"] = 1;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = payload;
    std::ofstream(root / "res-cache-prefill" / "attempts" / "attempt-1.binding.json")
        << body.dump();
    FakeHostPort port;
    agent::HostWorkSnapshot snapshot;
    snapshot.found = true;
    snapshot.task_id = "task_1";
    snapshot.owner_id = "window-1";
    snapshot.state = agent::HostWorkState::Succeeded;
    port.snapshots["task_1"] = snapshot;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->settled);
    ASSERT_TRUE(record->outcome == AttemptOutcome::Unknown);
    ASSERT_FALSE(record->retryable);
    ASSERT_TRUE(record->reason.find("does not match") != std::string::npos);
    fs::remove_all(root);
}

TEST(research_host_reconcile_maps_interrupted_and_timed_out_outcomes) {
    for (const agent::HostWorkState state :
         {agent::HostWorkState::Interrupted, agent::HostWorkState::TimedOut}) {
        const fs::path root =
            host_root(state == agent::HostWorkState::Interrupted ? "interrupted" : "timedout");
        const std::optional<ResearchSession> session = executing_fixture();
        ASSERT_TRUE(session.has_value());
        FakeHostPort port;
        ResearchHostEngine engine(root);
        ASSERT_TRUE(engine
                        .launch(*session, "leg-baseline", "attempt-1",
                                host_context("window-1", root.string()), &port)
                        .result.ok());
        port.snapshots["task_1"].state = state;
        ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
        const auto record = record_of(root, "attempt-1");
        ASSERT_TRUE(record.has_value());
        if (state == agent::HostWorkState::Interrupted) {
            ASSERT_TRUE(record->outcome == AttemptOutcome::Interrupted);
            ASSERT_FALSE(record->retryable);
        } else {
            ASSERT_TRUE(record->outcome == AttemptOutcome::TimedOut);
            ASSERT_TRUE(record->retryable);
        }
        fs::remove_all(root);
    }
}

TEST(research_host_shutdown_records_unknown_without_a_port) {
    const fs::path root = host_root("no-port");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", root.string()), &port)
                    .result.ok());
    port.snapshots["task_1"].state = agent::HostWorkState::Interrupted;
    ASSERT_TRUE(engine.shutdown(nullptr).ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->settled);
    ASSERT_TRUE(record->outcome == AttemptOutcome::Interrupted ||
                record->outcome == AttemptOutcome::Unknown);
    ASSERT_FALSE(record->retryable);
    fs::remove_all(root);
}

TEST(research_attempt_refuses_a_directory_it_cannot_create) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-blocked";
    fs::remove_all(root);
    const std::optional<ResearchSession> session = executing_session();
    ASSERT_TRUE(session.has_value());
    fs::create_directories(root);
    std::ofstream(root / session->charter().id) << "not a directory";
    AttemptIntent intent = candidate_intent(*session);
    intent.leg_id = "leg-baseline";
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).status == DomainStatus::Refused);
    fs::remove_all(root);
}
