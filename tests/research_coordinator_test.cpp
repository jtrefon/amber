#include "plugins/research/research_sources.h"
#include "plugins/research/research_files.h"
#include <sys/file.h>
#include <unistd.h>
#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_host.h"
#include "plugins/research/research_service.h"
#include "tests/test_util.h"
#include "fake_llm.h"

#include "agent/event_bus.h"
#include "agent/host_admission.h"
#include "agent/sha256.h"
#include "agent/subagent.h"
#include "agent/task.h"
#include "agent/task_store.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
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
    ASSERT_FALSE(ledger.reserve(*session, inside, {}, 10).ok());
    ASSERT_TRUE(ledger.reserve(*session, inside, {}, 9).ok());
    fs::remove_all(root);
}

TEST(research_attempt_stops_when_existing_files_consume_the_storage_budget) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-research-attempt-storage-used";
    fs::remove_all(root);
    ResearchCharter charter = coordinator_charter();
    charter.limits.storage_bytes = 4096;
    charter.limits.max_concurrent_legs = 2;
    const std::optional<ResearchSession> session = executing_session(charter);
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    AttemptIntent first = candidate_intent(*session);
    first.leg_id = "leg-baseline";
    first.attempt_id = "attempt-1";
    ASSERT_TRUE(ledger.reserve(*session, first, {}, 0).ok());
    std::ofstream(root / "res-cache-prefill" / "attempts" / "ballast.bin")
        << std::string(4096, 'x');
    AttemptIntent second = first;
    second.attempt_id = "attempt-2";
    ASSERT_TRUE(ledger.reserve(*session, second, {}, 0).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_candidate_confine_refuses_empty_roots) {
    ASSERT_TRUE(confine_candidate({}, {}, {}).status == DomainStatus::Refused);
    const fs::path root = fs::temp_directory_path() / "amber-research-confine-empty-root";
    fs::remove_all(root);
    fs::create_directories(root);
    std::ofstream(root / "candidate.txt") << "x";
    ASSERT_TRUE(confine_candidate({}, {}, root / "candidate.txt").status == DomainStatus::Refused);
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

class ProbeSearchTool : public agent::Tool {
public:
    std::string name() const noexcept override { return "probe_search"; }
    std::string description() const noexcept override { return "search probe"; }
    agent::json parameters_schema() const override { return {{"type", "object"}}; }
    bool is_read_only() const noexcept override { return true; }
    agent::ToolResult execute(const agent::json&) const override {
        return agent::ToolResult{true, "found", "", agent::json::object()};
    }
};

class ProbeFakeReadTool : public agent::Tool {
public:
    std::string name() const noexcept override { return "probe_fake_read"; }
    std::string description() const noexcept override { return "not read-only"; }
    agent::json parameters_schema() const override { return {{"type", "object"}}; }
    bool is_read_only() const noexcept override { return false; }
    agent::ToolResult execute(const agent::json&) const override { return {}; }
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

class NestedAdmissionClient : public agent_test::FakeLLMClient {
public:
    NestedAdmissionClient(agent::HostAdmission* admission, std::string project,
                          std::atomic<int>* failure, std::atomic<bool>* retryable,
                          std::atomic<bool>* accepted)
        : admission_(admission), project_(std::move(project)), failure_(failure),
          retryable_(retryable), accepted_(accepted) {}
    agent::Message chat(const std::vector<agent::Message>& messages,
                        const std::vector<std::shared_ptr<agent::Tool>>& tools,
                        agent::Stats* stats = nullptr) override {
        if (!sent_) {
            sent_ = true;
            agent::HostWorkRequest request;
            request.correlation_id = "nested:attempt-1";
            request.owner_id = "window-1";
            request.project_root = project_;
            request.label = "nested";
            request.goal = "nested goal";
            request.context = "nested context";
            request.expect = "nested expect";
            const agent::HostAdmissionResult result = admission_->submit(request);
            accepted_->store(result.accepted);
            failure_->store(static_cast<int>(result.failure));
            retryable_->store(result.retryable);
        }
        return agent_test::FakeLLMClient::chat(messages, tools, stats);
    }

private:
    agent::HostAdmission* admission_;
    std::string project_;
    std::atomic<int>* failure_;
    std::atomic<bool>* retryable_;
    std::atomic<bool>* accepted_;
    bool sent_ = false;
};

agent::HostWorkRequest host_request_with(const std::string& dir, std::string owner,
                                         std::string correlation, std::string project) {
    agent::HostWorkRequest request = base_host_request(dir);
    request.owner_id = std::move(owner);
    request.correlation_id = std::move(correlation);
    request.project_root = std::move(project);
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

TEST(research_host_admission_validates_inputs_and_prunes_registries) {
    HostAdmissionWorkspace workspace;
    agent::ToolRegistry host_tools;
    std::atomic<int> ran{0};
    host_tools.register_tool(std::make_unique<ProbeReadTool>(&ran), "host",
                             agent::ToolMeta{"reading", agent::ToolRole::Read});
    host_tools.register_tool(std::make_unique<ProbeSearchTool>(), "host",
                             agent::ToolMeta{"searching", agent::ToolRole::Search});
    host_tools.register_tool(std::make_unique<ProbeFakeReadTool>(), "host",
                             agent::ToolMeta{"reading", agent::ToolRole::Read});
    host_tools.register_tool(std::make_unique<ProbeWriteTool>(), "host",
                             agent::ToolMeta{"writing", agent::ToolRole::Write});
    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    agent::Config cfg;
    cfg.mode = agent::AgentMode::Write;
    cfg.stream = false;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    cfg.log_path = (workspace.dir / "agent.log").string();
    executor.set_config(cfg);
    executor.set_max(1);
    executor.set_tasks(&tasks);
    executor.set_factory([](const agent::Config&) {
        auto fake = std::make_unique<agent_test::FakeLLMClient>();
        agent_test::FakeReply reply;
        reply.content = "fixture report";
        reply.prompt_tokens = 2;
        reply.completion_tokens = 1;
        fake->script.push_back(std::move(reply));
        return fake;
    });
    agent::HostAdmission admission;
    admission.attach(tasks, executor, host_tools);
    host_tools.register_shared_tool(nullptr);
    const std::string dir = workspace.dir.string();
    const std::string good = "res-cache-prefill:leg-baseline:attempt-1";

    ASSERT_TRUE(admission.submit(host_request_with(dir, "bad\n", good, dir)).failure ==
                agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(admission.submit(host_request_with(dir, std::string("bad") + char(0x7f), good, dir))
                    .failure == agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(admission.submit(host_request_with(dir, "window-1", "", dir)).failure ==
                agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(
        admission.submit(host_request_with(dir, "window-1", std::string(257, 'a'), dir)).failure ==
        agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(admission.submit(host_request_with(dir, "window-1", "bad\nid", dir)).failure ==
                agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(admission.submit(host_request_with(dir, "window-1", good, "")).failure ==
                agent::HostAdmissionFailure::Invalid);

    agent::HostWorkRequest bad_tool = base_host_request(dir);
    bad_tool.tools = {"probe_fake_read"};
    ASSERT_TRUE(admission.submit(bad_tool).failure ==
                agent::HostAdmissionFailure::UnsupportedScope);
    agent::HostWorkRequest empty_goal = base_host_request(dir);
    empty_goal.goal.clear();
    const agent::HostAdmissionResult invalid_goal = admission.submit(empty_goal);
    ASSERT_TRUE(invalid_goal.failure == agent::HostAdmissionFailure::Invalid);
    ASSERT_TRUE(invalid_goal.error.find("goal") != std::string::npos);

    agent::HostWorkRequest accepted = base_host_request(dir);
    accepted.worktree = dir;
    accepted.tools = {"probe_read", "probe_search"};
    const agent::HostAdmissionResult first = admission.submit(accepted);
    ASSERT_TRUE(first.accepted);
    ASSERT_EQ(admission.active_registries(), 1u);
    ASSERT_TRUE(agent::test::wait_until([&] {
        const auto record = tasks.get(first.task_id);
        return record && agent::task_state_terminal(record->state);
    }));
    agent::HostWorkRequest empty_tools = base_host_request(dir);
    empty_tools.tools.clear();
    empty_tools.correlation_id = "res-cache-prefill:leg-candidate:attempt-2";
    empty_tools.label = "second";
    const agent::HostAdmissionResult second = admission.submit(empty_tools);
    ASSERT_TRUE(second.accepted);
    ASSERT_EQ(admission.active_registries(), 1u);
    ASSERT_TRUE(agent::test::wait_until([&] {
        const auto record = tasks.get(second.task_id);
        return record && agent::task_state_terminal(record->state);
    }));
    agent::HostWorkRequest third = empty_tools;
    third.correlation_id = "res-cache-prefill:leg-candidate:attempt-3";
    const agent::HostAdmissionResult third_result = admission.submit(third);
    ASSERT_TRUE(third_result.accepted);
    ASSERT_TRUE(agent::test::wait_until([&] {
        const auto record = tasks.get(third_result.task_id);
        return record && agent::task_state_terminal(record->state);
    }));
}

TEST(research_host_admission_classifies_nested_spawn_as_unavailable) {
    HostAdmissionWorkspace workspace;
    agent::HostAdmission admission;
    std::atomic<int> failure{-1};
    std::atomic<bool> retryable{false};
    std::atomic<bool> accepted{true};
    agent::ToolRegistry host_tools;
    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    agent::Config cfg;
    cfg.stream = false;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    cfg.log_path = (workspace.dir / "agent.log").string();
    executor.set_config(cfg);
    executor.set_max(1);
    executor.set_tasks(&tasks);
    executor.set_factory([&](const agent::Config&) {
        auto fake = std::make_unique<NestedAdmissionClient>(&admission, workspace.dir.string(),
                                                            &failure, &retryable, &accepted);
        agent_test::FakeReply reply;
        reply.content = "done";
        fake->script.push_back(std::move(reply));
        return fake;
    });
    admission.attach(tasks, executor, host_tools);
    const agent::HostAdmissionResult outer =
        admission.submit(base_host_request(workspace.dir.string()));
    ASSERT_TRUE(outer.accepted);
    ASSERT_TRUE(agent::test::wait_until([&] {
        const auto record = tasks.get(outer.task_id);
        return record && agent::task_state_terminal(record->state);
    }));
    ASSERT_FALSE(accepted.load());
    ASSERT_TRUE(failure.load() == static_cast<int>(agent::HostAdmissionFailure::Unavailable));
    ASSERT_TRUE(retryable.load());
}

TEST(research_host_admission_maps_states_and_owner_checked_cancel) {
    HostAdmissionWorkspace workspace;
    agent::ToolRegistry host_tools;
    agent::EventBus bus;
    agent::TaskService tasks(bus);
    agent::SubAgentExecutor executor;
    executor.set_tasks(&tasks);
    agent::HostAdmission admission;
    admission.attach(tasks, executor, host_tools);
    auto add_record = [&](const std::string& owner, const std::string& label) {
        agent::TaskRecord record;
        record.kind = agent::TaskKind::Worker;
        record.owner.owner_id = owner;
        record.label = label;
        return tasks.create(record);
    };
    const auto check_terminal = [&](const std::string& id, agent::HostWorkState expected,
                                    bool terminal) {
        const agent::HostWorkSnapshot snapshot = admission.snapshot(id, "states");
        ASSERT_TRUE(snapshot.found);
        ASSERT_TRUE(snapshot.state == expected);
        ASSERT_EQ(snapshot.terminal(), terminal);
    };

    const std::string queued = add_record("states", "queued");
    check_terminal(queued, agent::HostWorkState::Queued, false);
    const std::string running = add_record("states", "running");
    ASSERT_TRUE(tasks.started(running, 1));
    check_terminal(running, agent::HostWorkState::Running, false);
    const std::array<std::pair<agent::TaskState, agent::HostWorkState>, 5> terminals = {{
        {agent::TaskState::Succeeded, agent::HostWorkState::Succeeded},
        {agent::TaskState::Failed, agent::HostWorkState::Failed},
        {agent::TaskState::TimedOut, agent::HostWorkState::TimedOut},
        {agent::TaskState::Interrupted, agent::HostWorkState::Interrupted},
        {agent::TaskState::Unknown, agent::HostWorkState::Unknown},
    }};
    for (const auto& entry : terminals) {
        const std::string id = add_record("states", "terminal");
        ASSERT_TRUE(tasks.started(id, 1));
        ASSERT_TRUE(tasks.finish(id, entry.first, agent::TaskResult{}, "reason"));
        check_terminal(id, entry.second, true);
    }
    const std::string cancelled = add_record("states", "cancelled");
    ASSERT_TRUE(
        tasks.attach_cancel(cancelled, [](const agent::CancellationToken&) { return true; }));
    ASSERT_TRUE(tasks.cancel(cancelled, "stop", agent::CancellationToken{}));
    check_terminal(cancelled, agent::HostWorkState::Cancelled, true);
    ASSERT_TRUE(admission.cancel(cancelled, "states") == agent::HostCancelOutcome::Cancelled);
    const std::string failed = add_record("states", "failed");
    ASSERT_TRUE(tasks.started(failed, 1));
    ASSERT_TRUE(tasks.finish(failed, agent::TaskState::Failed, agent::TaskResult{}, "bad"));
    ASSERT_TRUE(admission.cancel(failed, "states") == agent::HostCancelOutcome::NotFound);

    const std::string cancellable = add_record("states", "cancellable");
    ASSERT_TRUE(
        tasks.attach_cancel(cancellable, [](const agent::CancellationToken&) { return true; }));
    ASSERT_TRUE(admission.cancel(cancellable, "states") == agent::HostCancelOutcome::Cancelled);
    const std::string uncancellable = add_record("states", "uncancellable");
    ASSERT_TRUE(admission.cancel(uncancellable, "states") == agent::HostCancelOutcome::Unknown);
    ASSERT_FALSE(admission.snapshot(queued, "").found);
    ASSERT_FALSE(admission.snapshot("missing", "states").found);
    agent::HostAdmission unattached;
    ASSERT_TRUE(unattached.cancel("x", "y") == agent::HostCancelOutcome::NotFound);
    agent::HostWorkSnapshot direct;
    direct.state = agent::HostWorkState::Running;
    ASSERT_FALSE(direct.terminal());
    direct.state = agent::HostWorkState::Succeeded;
    ASSERT_TRUE(direct.terminal());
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
using agent::plugins::research::ResearchService;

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
    bool erase_after_cancel = false;
    bool change_owner_after_cancel = false;
    bool return_foreign_snapshot = false;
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
            snapshot.correlation_id = request.correlation_id;
            snapshot.state = agent::HostWorkState::Running;
            snapshots[result.task_id] = std::move(snapshot);
        }
        return result;
    }

    agent::HostWorkSnapshot snapshot(const std::string& task_id,
                                     const std::string& owner_id) const override {
        ++snapshot_calls;
        const auto found = snapshots.find(task_id);
        if (found == snapshots.end())
            return {};
        if (!return_foreign_snapshot && found->second.owner_id != owner_id)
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
        if (erase_after_cancel)
            snapshots.erase(found);
        else if (change_owner_after_cancel)
            found->second.owner_id = "other-window";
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

void write_envelope(const fs::path& path, const nlohmann::json& payload) {
    nlohmann::json body;
    body["schema"] = 1;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = payload;
    std::ofstream(path) << body.dump();
}

nlohmann::json read_envelope_payload(const fs::path& path) {
    std::ifstream in(path);
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    return nlohmann::json::parse(bytes).at("payload");
}

nlohmann::json binding_payload(const std::string& research_id, const std::string& attempt_id,
                               const std::string& leg_id, std::uint32_t revision,
                               const std::string& task_id, const std::string& owner_id) {
    return {{"research_id", research_id},   {"attempt_id", attempt_id}, {"leg_id", leg_id},
            {"charter_revision", revision}, {"task_id", task_id},       {"owner_id", owner_id}};
}

} // namespace

TEST(research_attempt_ledger_binding_and_outcome_edges) {
    const fs::path root = host_root("ledger-edges");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reservation("bad id", "attempt-1") == std::nullopt);
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    ASSERT_TRUE(ledger.reservation("res-cache-prefill", "attempt-1") == std::nullopt);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Failed, {})
                    .status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "", "window-1").status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "bad\n").status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(
        ledger.bind("res-cache-prefill", "attempt-1", std::string(257, 't'), "window-1").status ==
        DomainStatus::Invalid);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "missing", "task_1", "window-1").status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(ledger.bind("bad id", "attempt-1", "task_1", "window-1").status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "other").status ==
                DomainStatus::Refused);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_2", "window-1").status ==
                DomainStatus::Refused);
    ASSERT_TRUE(
        ledger.bind("res-cache-prefill", "attempt-1", std::string("task") + char(0x7f), "window-1")
            .status == DomainStatus::Invalid);
    const auto binding = ledger.binding("res-cache-prefill", "attempt-1");
    ASSERT_TRUE(binding.has_value());
    ASSERT_EQ(binding->owner_id, std::string("window-1"));

    const fs::path binding_path =
        root / "res-cache-prefill" / "attempts" / "attempt-1.binding.json";
    write_envelope(binding_path,
                   binding_payload("other", "attempt-1", "leg-baseline", 1, "task_1", "window-1"));
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(binding_path, binding_payload("res-cache-prefill", "other", "leg-baseline", 1,
                                                 "task-1", "window-1"));
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(binding_path,
                   binding_payload("res-cache-prefill", "attempt-1", "", 1, "task-1", "window-1"));
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(binding_path, binding_payload("res-cache-prefill", "attempt-1", "leg-baseline",
                                                 1, "", "window-1"));
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(binding_path, binding_payload("res-cache-prefill", "attempt-1", "leg-baseline",
                                                 1, "task-1", ""));
    ASSERT_TRUE(ledger.binding("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(binding_path, binding_payload("res-cache-prefill", "attempt-1", "leg-baseline",
                                                 1, "task_1", "window-1"));
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_2", "window-1").status ==
                DomainStatus::Refused);
    std::ofstream(binding_path) << "not json";
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").status ==
                DomainStatus::Refused);

    const fs::path reservation_path = root / "res-cache-prefill" / "attempts" / "attempt-1.json";
    write_envelope(reservation_path, {{"research_id", "other"},
                                      {"attempt_id", "attempt-1"},
                                      {"leg_id", "leg-baseline"},
                                      {"charter_revision", 1},
                                      {"token_reserve", 10},
                                      {"owner_id", "window-1"}});
    ASSERT_TRUE(ledger.reservation("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(reservation_path, {{"research_id", "res-cache-prefill"},
                                      {"attempt_id", "other"},
                                      {"leg_id", "leg-baseline"},
                                      {"charter_revision", 1},
                                      {"token_reserve", 10},
                                      {"owner_id", "window-1"}});
    ASSERT_TRUE(ledger.reservation("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(reservation_path, {{"research_id", "res-cache-prefill"},
                                      {"attempt_id", "attempt-1"},
                                      {"leg_id", ""},
                                      {"charter_revision", 1},
                                      {"token_reserve", 10},
                                      {"owner_id", "window-1"}});
    ASSERT_TRUE(ledger.reservation("res-cache-prefill", "attempt-1") == std::nullopt);
    write_envelope(reservation_path, {{"research_id", "res-cache-prefill"},
                                      {"attempt_id", "attempt-1"},
                                      {"leg_id", "leg-baseline"},
                                      {"charter_revision", 1},
                                      {"token_reserve", 10},
                                      {"owner_id", "window-1"}});
    const auto restored = ledger.reservation("res-cache-prefill", "attempt-1");
    ASSERT_TRUE(restored.has_value());
    ASSERT_EQ(restored->intent.owner_id, std::string("window-1"));
    ASSERT_FALSE(restored->settled);
    ASSERT_TRUE(ledger.binding("bad id", "attempt-1") == std::nullopt);
    ASSERT_TRUE(ledger.reservation("res-cache-prefill", "attempt-1").has_value());
    const fs::path valid_result_root = host_root("ledger-valid-result");
    AttemptLedger valid_result_ledger(valid_result_root);
    ASSERT_TRUE(
        valid_result_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0)
            .ok());
    ASSERT_TRUE(valid_result_ledger.settle(session->charter().id, "attempt-1", true).ok());
    const auto settled_reservation =
        valid_result_ledger.reservation("res-cache-prefill", "attempt-1");
    ASSERT_TRUE(settled_reservation.has_value());
    ASSERT_TRUE(settled_reservation->settled);
    ASSERT_TRUE(settled_reservation->succeeded);
    write_envelope(valid_result_root / "res-cache-prefill" / "attempts" / "attempt-2.result.json",
                   {{"attempt_id", "attempt-2"}, {"succeeded", true}});
    ASSERT_TRUE(
        valid_result_ledger.reserve(*session, host_intent("leg-baseline", "attempt-2"), {}, 0)
            .ok());
    const auto old_format = valid_result_ledger.reservation("res-cache-prefill", "attempt-2");
    ASSERT_TRUE(old_format.has_value());
    ASSERT_TRUE(old_format->settled);
    ASSERT_TRUE(old_format->succeeded);
    const AttemptScan old_scan = valid_result_ledger.scan("res-cache-prefill");
    ASSERT_EQ(old_scan.records.size(), 2u);
    ASSERT_TRUE(old_scan.records[1].settled);
    ASSERT_TRUE(old_scan.records[1].outcome == AttemptOutcome::Succeeded);
    fs::remove_all(valid_result_root);

    const fs::path unsettled_root = host_root("ledger-conclude-unsettled");
    AttemptLedger unsettled_ledger(unsettled_root);
    write_envelope(unsettled_root / "res-cache-prefill" / "attempts" / "attempt-x.json",
                   {{"leg_id", "leg-baseline"},
                    {"attempt_id", "attempt-x"},
                    {"charter_revision", 1},
                    {"token_reserve", 10}});
    ASSERT_TRUE(unsettled_ledger.conclude(*session).status == DomainStatus::Refused);
    fs::remove_all(unsettled_root);

    const fs::path blocked_binding_root = host_root("ledger-bind-blocked");
    AttemptLedger blocked_binding(blocked_binding_root);
    ASSERT_TRUE(
        blocked_binding.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    fs::create_directories(blocked_binding_root / "res-cache-prefill" / "attempts" /
                           "attempt-1.binding.json");
    ASSERT_TRUE(
        blocked_binding.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").status ==
        DomainStatus::Refused);
    fs::remove_all(blocked_binding_root);

    const fs::path corrupt_result_root = host_root("ledger-corrupt-result");
    AttemptLedger corrupt_result(corrupt_result_root);
    ASSERT_TRUE(
        corrupt_result.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    std::ofstream(corrupt_result_root / "res-cache-prefill" / "attempts" / "attempt-1.result.json")
        << "broken";
    const auto reservation = corrupt_result.reservation("res-cache-prefill", "attempt-1");
    ASSERT_TRUE(reservation.has_value());
    ASSERT_FALSE(reservation->settled);
    fs::remove_all(corrupt_result_root);

    const fs::path bad_outcome_root = host_root("ledger-bad-outcome");
    AttemptLedger bad_outcome(bad_outcome_root);
    ASSERT_TRUE(
        bad_outcome.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    write_envelope(bad_outcome_root / "res-cache-prefill" / "attempts" / "attempt-1.result.json",
                   {{"attempt_id", "attempt-1"}, {"succeeded", false}, {"outcome", "bogus"}});
    ASSERT_EQ(bad_outcome.scan("res-cache-prefill").unreadable, 1u);
    ASSERT_TRUE(bad_outcome.scan("res-cache-prefill").records.empty());
    fs::remove_all(bad_outcome_root);
    fs::remove_all(root);
}

TEST(research_attempt_ledger_settle_attempt_is_idempotent) {
    const fs::path root = host_root("settle-edges");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    AttemptAccounting accounting;
    accounting.task_id = "task_1";
    accounting.retryable = false;
    accounting.reason = "handler refused";
    accounting.artifact_path = "artifacts/a.txt";
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Refused, accounting)
            .ok());
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Refused, accounting)
            .ok());
    accounting.task_id = "task_other";
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Refused, accounting)
            .status == DomainStatus::Refused);
    accounting.task_id = "task_1";
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Failed, accounting)
            .status == DomainStatus::Refused);
    ASSERT_TRUE(
        ledger.settle_attempt("bad id", "attempt-1", AttemptOutcome::Failed, accounting).status ==
        DomainStatus::Invalid);
    ASSERT_TRUE(ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").status ==
                DomainStatus::Refused);
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->settled);
    ASSERT_TRUE(record->outcome == AttemptOutcome::Refused);
    ASSERT_FALSE(record->retryable);
    ASSERT_EQ(record->artifact_path, std::string("artifacts/a.txt"));
    ASSERT_EQ(record->reason, std::string("handler refused"));
    fs::remove_all(root);

    const fs::path directory_root = host_root("settle-directory");
    AttemptLedger directory_ledger(directory_root);
    ASSERT_TRUE(
        directory_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    fs::create_directories(directory_root / "res-cache-prefill" / "attempts" /
                           "attempt-1.result.json");
    ASSERT_TRUE(directory_ledger
                    .settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Failed, {})
                    .status == DomainStatus::Refused);
    ASSERT_TRUE(directory_ledger.settle("res-cache-prefill", "attempt-1", false).status ==
                DomainStatus::Refused);
    fs::remove_all(directory_root);

    const fs::path corrupt_root = host_root("settle-corrupt");
    AttemptLedger corrupt(corrupt_root);
    ASSERT_TRUE(corrupt.reserve(*session, host_intent("leg-baseline", "attempt-2"), {}, 0).ok());
    const fs::path result_path =
        corrupt_root / "res-cache-prefill" / "attempts" / "attempt-2.result.json";
    std::ofstream(result_path) << "broken";
    ASSERT_TRUE(corrupt.settle_attempt("res-cache-prefill", "attempt-2", AttemptOutcome::Failed, {})
                    .status == DomainStatus::Refused);
    fs::remove_all(corrupt_root);
}

TEST(research_attempt_ledger_storage_and_result_payload_edges) {
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());

    const fs::path blocked_root = host_root("ledger-dir-blocked");
    fs::create_directories(blocked_root / "res-cache-prefill");
    std::ofstream(blocked_root / "res-cache-prefill" / "attempts") << "file";
    AttemptLedger blocked(blocked_root);
    ASSERT_TRUE(blocked.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).status ==
                DomainStatus::Refused);
    fs::remove_all(blocked_root);

    const fs::path root = host_root("ledger-accounting");
    const fs::path dir = root / "res-cache-prefill" / "attempts";
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    AttemptAccounting accounting;
    accounting.task_id = "task_7";
    accounting.retryable = false;
    accounting.usage_known = true;
    accounting.prompt_tokens = 11;
    accounting.completion_tokens = 7;
    accounting.artifact_path = "artifacts/result.txt";
    accounting.reason = "stopped";
    accounting.summary = "observed output";
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Refused, accounting)
            .ok());
    ASSERT_TRUE(
        ledger.settle_attempt("res-cache-prefill", "attempt-1", AttemptOutcome::Refused, accounting)
            .ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->outcome == AttemptOutcome::Refused);
    ASSERT_FALSE(record->retryable);
    ASSERT_TRUE(record->usage_known);
    ASSERT_EQ(record->prompt_tokens, 11u);
    ASSERT_EQ(record->completion_tokens, 7u);
    ASSERT_EQ(record->artifact_path, std::string("artifacts/result.txt"));
    ASSERT_EQ(record->reason, std::string("stopped"));
    const nlohmann::json stored = read_envelope_payload(dir / "attempt-1.result.json");
    ASSERT_EQ(stored["summary"], nlohmann::json("observed output"));
    ASSERT_TRUE(stored["usage_known"].get<bool>());
    ASSERT_EQ(stored["prompt_tokens"], nlohmann::json(11));
    ASSERT_EQ(stored["completion_tokens"], nlohmann::json(7));
    fs::remove_all(root);

    const fs::path old_result_root = host_root("ledger-old-result");
    AttemptLedger old_result(old_result_root);
    ASSERT_TRUE(old_result.reserve(*session, host_intent("leg-baseline", "attempt-2"), {}, 0).ok());
    write_envelope(old_result_root / "res-cache-prefill" / "attempts" / "attempt-2.result.json",
                   {{"attempt_id", "attempt-2"}, {"succeeded", false}});
    ASSERT_TRUE(
        old_result.settle_attempt("res-cache-prefill", "attempt-2", AttemptOutcome::Failed, {})
            .status == DomainStatus::Refused);
    fs::remove_all(old_result_root);

    const fs::path binding_root = host_root("ledger-binding-empty");
    AttemptLedger binding(binding_root);
    ASSERT_TRUE(binding.reserve(*session, host_intent("leg-baseline", "attempt-3"), {}, 0).ok());
    const fs::path binding_path =
        binding_root / "res-cache-prefill" / "attempts" / "attempt-3.binding.json";
    write_envelope(binding_path, binding_payload("res-cache-prefill", "attempt-3", "leg-baseline",
                                                 1, "task_7", "window-1"));
    ASSERT_TRUE(binding.bind("res-cache-prefill", "attempt-3", "task_7", "window-1").ok());
    write_envelope(binding_path, binding_payload("res-cache-prefill", "attempt-3", "leg-baseline",
                                                 1, "", "window-1"));
    ASSERT_TRUE(binding.bind("res-cache-prefill", "attempt-3", "task_7", "window-1").status ==
                DomainStatus::Refused);
    fs::remove_all(binding_root);
}

TEST(research_attempt_budget_uses_recorded_usage_or_keeps_reserve) {
    const fs::path root = host_root("budget-edges");
    const fs::path dir = root / "res-cache-prefill" / "attempts";
    fs::create_directories(dir);
    auto write_pair = [&](const std::string& attempt, const nlohmann::json& result) {
        write_envelope(dir / (attempt + ".json"), {{"research_id", "res-cache-prefill"},
                                                   {"leg_id", "leg-baseline"},
                                                   {"attempt_id", attempt},
                                                   {"charter_revision", 1},
                                                   {"token_reserve", 10}});
        if (!result.is_null())
            write_envelope(dir / (attempt + ".result.json"), result);
    };
    // usage_known true with both counters: charge the observed sum.
    write_pair("attempt-1", {{"attempt_id", "attempt-1"},
                             {"succeeded", true},
                             {"outcome", "succeeded"},
                             {"usage_known", true},
                             {"prompt_tokens", 3},
                             {"completion_tokens", 2}});
    // usage_known true with a missing counter: refuse to treat it as zero.
    write_pair("attempt-2", {{"attempt_id", "attempt-2"},
                             {"succeeded", false},
                             {"outcome", "failed"},
                             {"usage_known", true},
                             {"prompt_tokens", 4}});
    // usage_known true with a non-number counter: also unknown.
    write_pair("attempt-3", {{"attempt_id", "attempt-3"},
                             {"succeeded", false},
                             {"outcome", "failed"},
                             {"usage_known", true},
                             {"prompt_tokens", "many"},
                             {"completion_tokens", 1}});
    // usage_known true missing the prompt counter: also unknown.
    write_pair("attempt-4", {{"attempt_id", "attempt-4"},
                             {"succeeded", false},
                             {"outcome", "failed"},
                             {"usage_known", true},
                             {"completion_tokens", 1}});
    // usage_known true with a non-number completion counter: also unknown.
    write_pair("attempt-5", {{"attempt_id", "attempt-5"},
                             {"succeeded", false},
                             {"outcome", "failed"},
                             {"usage_known", true},
                             {"prompt_tokens", 1},
                             {"completion_tokens", "many"}});
    // Missing result: the full reservation stays charged.
    write_pair("attempt-6", nullptr);
    // usage_known false with counters present still keeps the reservation charge.
    write_pair("attempt-0", {{"attempt_id", "attempt-0"},
                             {"succeeded", false},
                             {"outcome", "failed"},
                             {"usage_known", false},
                             {"prompt_tokens", 1},
                             {"completion_tokens", 1}});
    ResearchCharter charter = coordinator_charter();
    charter.limits.token_budget = 75;
    charter.limits.max_concurrent_legs = 2;
    const std::optional<ResearchSession> session = executing_fixture(charter);
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.start_budget(*session).ok());
    // Charges: 5 + 10 + 10 + 10 + 10 + 10 + 10 = 65; a 10-token reservation fits.
    AttemptIntent fits = host_intent("leg-candidate", "attempt-7", "window-1", 10);
    ASSERT_TRUE(ledger.reserve(*session, fits, {"leg-baseline"}, 0).ok());
    AttemptIntent over = host_intent("leg-candidate", "attempt-8", "window-1", 1);
    ASSERT_TRUE(ledger.reserve(*session, over, {"leg-baseline"}, 0).status ==
                DomainStatus::Refused);
    fs::remove_all(root);
}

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
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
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

TEST(research_host_launch_validation_edges) {
    const fs::path root = host_root("validation");
    FakeHostPort port;
    ResearchHostEngine engine(root);
    const std::optional<ResearchSession> draft = ResearchSession::create(coordinator_charter());
    ASSERT_TRUE(draft.has_value());
    HostLaunchContext draft_context = host_context("window-1", root.string());
    ASSERT_TRUE(
        engine.launch(*draft, "leg-baseline", "attempt-1", draft_context, &port).result.status ==
        DomainStatus::Refused);
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    HostLaunchContext no_owner = host_context("", root.string());
    ASSERT_TRUE(
        engine.launch(*session, "leg-baseline", "attempt-1", no_owner, &port).result.status ==
        DomainStatus::Invalid);
    HostLaunchContext no_project = host_context("window-1", "");
    ASSERT_TRUE(
        engine.launch(*session, "leg-baseline", "attempt-1", no_project, &port).result.status ==
        DomainStatus::Invalid);
    HostLaunchContext context = host_context("window-1", root.string());
    ASSERT_TRUE(engine.launch(*session, "missing-leg", "attempt-1", context, &port).result.status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(port.requests.empty());
    fs::remove_all(root);
}

TEST(research_host_launch_accepts_project_worktree_and_clips_context) {
    const fs::path root = host_root("closed");
    ResearchCharter charter = coordinator_charter();
    charter.question = std::string(20000, 'q');
    const std::optional<ResearchSession> session = executing_fixture(charter);
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    HostLaunchContext context = host_context("window-1", root.string());
    context.worktree = root.string();
    const HostLaunchReport report =
        engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
    ASSERT_TRUE(report.result.ok());
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_TRUE(port.requests[0].context.size() <= 12u * 1024u);
    ASSERT_EQ(port.requests[0].worktree, root.string());
    fs::remove_all(root);
}

TEST(research_host_launch_deduplicates_completed_legs) {
    const fs::path root = host_root("completed");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    for (const char* attempt : {"attempt-1", "attempt-2"}) {
        ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", attempt), {}, 0).ok());
        ASSERT_TRUE(ledger.settle(session->charter().id, attempt, true).ok());
    }
    FakeHostPort port;
    port.next = agent::HostAdmissionResult::ok("task_c");
    ResearchHostEngine engine(root);
    const HostLaunchReport report = engine.launch(*session, "leg-candidate", "attempt-3",
                                                  host_context("window-1", root.string()), &port);
    ASSERT_TRUE(report.result.ok());
    ASSERT_EQ(port.requests.size(), 1u);
    fs::remove_all(root);
}

TEST(research_host_launch_refusal_classification_and_bind_edges) {
    struct Case {
        agent::HostAdmissionFailure failure;
        bool retryable;
        DomainStatus expected;
    };
    const Case cases[] = {
        {agent::HostAdmissionFailure::Invalid, false, DomainStatus::Invalid},
        {agent::HostAdmissionFailure::UnsupportedScope, false, DomainStatus::Refused},
        {agent::HostAdmissionFailure::Unavailable, true, DomainStatus::Unavailable},
        {agent::HostAdmissionFailure::None, true, DomainStatus::Refused},
    };
    for (const Case& entry : cases) {
        const fs::path root = host_root("refusal");
        const std::optional<ResearchSession> session = executing_fixture();
        ASSERT_TRUE(session.has_value());
        FakeHostPort port;
        port.next = agent::HostAdmissionResult::refused(entry.failure, entry.retryable, "refused");
        ResearchHostEngine engine(root);
        const HostLaunchReport report = engine.launch(
            *session, "leg-baseline", "attempt-1", host_context("window-1", root.string()), &port);
        ASSERT_TRUE(report.result.status == entry.expected);
        ASSERT_EQ(report.nonretryable, !entry.retryable);
        const auto record = record_of(root, "attempt-1");
        ASSERT_TRUE(record.has_value());
        ASSERT_TRUE(record->outcome == AttemptOutcome::Refused);
        ASSERT_EQ(record->retryable, entry.retryable);
        fs::remove_all(root);
    }

    const fs::path empty_root = host_root("empty-task");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort empty_port;
    empty_port.next = agent::HostAdmissionResult::ok("");
    ResearchHostEngine empty_engine(empty_root);
    const HostLaunchReport empty_report =
        empty_engine.launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", empty_root.string()), &empty_port);
    ASSERT_TRUE(empty_report.result.status == DomainStatus::Unavailable);
    ASSERT_TRUE(empty_report.nonretryable);
    fs::remove_all(empty_root);

    const fs::path refusal_fail_root = host_root("refusal-fail");
    FakeHostPort refusal_fail_port;
    refusal_fail_port.next = agent::HostAdmissionResult::refused(
        agent::HostAdmissionFailure::LimitReached, false, "cap");
    refusal_fail_port.on_submit = [&](const agent::HostWorkRequest&) {
        const fs::path attempts = refusal_fail_root / "res-cache-prefill" / "attempts";
        fs::create_directories(attempts / "attempt-1.result.json");
    };
    ResearchHostEngine refusal_fail_engine(refusal_fail_root);
    const HostLaunchReport refusal_fail_report = refusal_fail_engine.launch(
        *session, "leg-baseline", "attempt-1", host_context("window-1", refusal_fail_root.string()),
        &refusal_fail_port);
    ASSERT_TRUE(refusal_fail_report.result.status == DomainStatus::Refused);
    fs::remove_all(refusal_fail_root);

    const fs::path empty_fail_root = host_root("empty-fail");
    FakeHostPort empty_fail_port;
    empty_fail_port.next = agent::HostAdmissionResult::ok("");
    empty_fail_port.on_submit = [&](const agent::HostWorkRequest&) {
        const fs::path attempts = empty_fail_root / "res-cache-prefill" / "attempts";
        fs::create_directories(attempts / "attempt-1.result.json");
    };
    ResearchHostEngine empty_fail_engine(empty_fail_root);
    ASSERT_FALSE(empty_fail_engine
                     .launch(*session, "leg-baseline", "attempt-1",
                             host_context("window-1", empty_fail_root.string()), &empty_fail_port)
                     .result.ok());
    fs::remove_all(empty_fail_root);

    const fs::path bind_root = host_root("bind-fail");
    FakeHostPort bind_port;
    bind_port.on_submit = [&](const agent::HostWorkRequest&) {
        const fs::path attempts = bind_root / "res-cache-prefill" / "attempts";
        write_envelope(attempts / "attempt-1.result.json", nlohmann::json{{"note", "corrupt"}});
    };
    ResearchHostEngine bind_engine(bind_root);
    const HostLaunchReport bind_report =
        bind_engine.launch(*session, "leg-baseline", "attempt-1",
                           host_context("window-1", bind_root.string()), &bind_port);
    ASSERT_FALSE(bind_report.result.ok());
    ASSERT_TRUE(bind_report.nonretryable);
    ASSERT_EQ(bind_port.cancel_calls, 1);
    fs::remove_all(bind_root);

    const fs::path conflict_root = host_root("bind-conflict");
    FakeHostPort conflict_port;
    conflict_port.on_submit = [&](const agent::HostWorkRequest&) {
        const fs::path attempts = conflict_root / "res-cache-prefill" / "attempts";
        write_envelope(attempts / "attempt-1.binding.json",
                       binding_payload("res-cache-prefill", "attempt-1", "leg-baseline", 1,
                                       "task_other", "window-1"));
    };
    ResearchHostEngine conflict_engine(conflict_root);
    const HostLaunchReport conflict_report =
        conflict_engine.launch(*session, "leg-baseline", "attempt-1",
                               host_context("window-1", conflict_root.string()), &conflict_port);
    ASSERT_TRUE(conflict_report.result.status == DomainStatus::Refused);
    ASSERT_TRUE(conflict_report.nonretryable);
    const auto conflict_record = record_of(conflict_root, "attempt-1");
    ASSERT_TRUE(conflict_record.has_value());
    ASSERT_TRUE(conflict_record->outcome == AttemptOutcome::Unknown);
    fs::remove_all(conflict_root);
}

TEST(research_host_reconcile_edges) {
    const fs::path root = host_root("reconcile-edges");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine.reconcile_attempt(*session, "missing", &port).status ==
                DomainStatus::Invalid);
    AttemptLedger no_binding_ledger(root);
    ASSERT_TRUE(
        no_binding_ledger.reserve(*session, host_intent("leg-baseline", "attempt-0"), {}, 0).ok());
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-0", &port).ok());
    const auto no_binding = record_of(root, "attempt-0");
    ASSERT_TRUE(no_binding.has_value());
    ASSERT_TRUE(no_binding->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(no_binding->reason.find("binding") != std::string::npos);
    fs::remove_all(root);

    const fs::path port_root = host_root("reconcile-edges-port");
    FakeHostPort port_port;
    ResearchHostEngine port_engine(port_root);
    ASSERT_TRUE(port_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", port_root.string()), &port_port)
                    .result.ok());
    ASSERT_TRUE(port_engine.reconcile_attempt(*session, "attempt-1", nullptr).ok());
    const auto no_port = record_of(port_root, "attempt-1");
    ASSERT_TRUE(no_port.has_value());
    ASSERT_TRUE(no_port->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(no_port->reason.find("unavailable") != std::string::npos);
    fs::remove_all(port_root);

    const fs::path missing_binding_root = host_root("reconcile-missing-binding");
    FakeHostPort missing_binding_port;
    ResearchHostEngine missing_binding_engine(missing_binding_root);
    AttemptLedger missing_binding_ledger(missing_binding_root);
    ASSERT_TRUE(
        missing_binding_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0)
            .ok());
    ASSERT_TRUE(
        missing_binding_engine.reconcile_attempt(*session, "attempt-1", &missing_binding_port)
            .ok());
    const auto missing_binding = record_of(missing_binding_root, "attempt-1");
    ASSERT_TRUE(missing_binding.has_value());
    ASSERT_TRUE(missing_binding->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(missing_binding->reason.find("binding is missing") != std::string::npos);
    fs::remove_all(missing_binding_root);

    const fs::path missing_root = host_root("reconcile-missing");
    FakeHostPort missing_port;
    ResearchHostEngine missing_engine(missing_root);
    ASSERT_TRUE(missing_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", missing_root.string()), &missing_port)
                    .result.ok());
    missing_port.snapshots.erase("task_1");
    ASSERT_TRUE(missing_engine.reconcile_attempt(*session, "attempt-1", &missing_port).ok());
    const auto missing = record_of(missing_root, "attempt-1");
    ASSERT_TRUE(missing.has_value());
    ASSERT_TRUE(missing->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(missing->reason.find("missing") != std::string::npos);
    fs::remove_all(missing_root);

    const fs::path revision_root = host_root("reconcile-revision");
    AttemptLedger revision_ledger(revision_root);
    ASSERT_TRUE(
        revision_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    write_envelope(
        revision_root / "res-cache-prefill" / "attempts" / "attempt-1.binding.json",
        binding_payload("res-cache-prefill", "attempt-1", "leg-baseline", 2, "task_1", "window-1"));
    FakeHostPort revision_port;
    agent::HostWorkSnapshot snapshot;
    snapshot.found = true;
    snapshot.task_id = "task_1";
    snapshot.correlation_id = "res-cache-prefill:leg-baseline:attempt-1:1";
    snapshot.owner_id = "window-1";
    snapshot.state = agent::HostWorkState::Succeeded;
    revision_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine revision_engine(revision_root);
    ASSERT_TRUE(revision_engine.reconcile_attempt(*session, "attempt-1", &revision_port).ok());
    const auto revision = record_of(revision_root, "attempt-1");
    ASSERT_TRUE(revision.has_value());
    ASSERT_TRUE(revision->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(revision->reason.find("does not match") != std::string::npos);
    fs::remove_all(revision_root);

    const fs::path owner_root = host_root("reconcile-owner-binding");
    AttemptLedger owner_ledger(owner_root);
    ASSERT_TRUE(
        owner_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    write_envelope(owner_root / "res-cache-prefill" / "attempts" / "attempt-1.binding.json",
                   binding_payload("res-cache-prefill", "attempt-1", "leg-baseline", 1, "task_1",
                                   "other-window"));
    FakeHostPort owner_port;
    snapshot.owner_id = "other-window";
    owner_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine owner_engine(owner_root);
    ASSERT_TRUE(owner_engine.reconcile_attempt(*session, "attempt-1", &owner_port).ok());
    const auto owner = record_of(owner_root, "attempt-1");
    ASSERT_TRUE(owner.has_value());
    ASSERT_TRUE(owner->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(owner->reason.find("does not match") != std::string::npos);
    fs::remove_all(owner_root);

    const fs::path foreign_root = host_root("reconcile-foreign-snapshot");
    FakeHostPort foreign_port;
    foreign_port.return_foreign_snapshot = true;
    ResearchHostEngine foreign_engine(foreign_root);
    ASSERT_TRUE(foreign_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", foreign_root.string()), &foreign_port)
                    .result.ok());
    foreign_port.snapshots["task_1"].owner_id = "other-window";
    foreign_port.snapshots["task_1"].state = agent::HostWorkState::Succeeded;
    ASSERT_TRUE(foreign_engine.reconcile_attempt(*session, "attempt-1", &foreign_port).ok());
    const auto foreign = record_of(foreign_root, "attempt-1");
    ASSERT_TRUE(foreign.has_value());
    ASSERT_TRUE(foreign->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(foreign->reason.find("owned by another") != std::string::npos);
    fs::remove_all(foreign_root);

    const fs::path cancelled_root = host_root("reconcile-cancelled");
    FakeHostPort cancelled_port;
    ResearchHostEngine cancelled_engine(cancelled_root);
    ASSERT_TRUE(cancelled_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", cancelled_root.string()), &cancelled_port)
                    .result.ok());
    cancelled_port.snapshots["task_1"].state = agent::HostWorkState::Cancelled;
    ASSERT_TRUE(cancelled_engine.reconcile_attempt(*session, "attempt-1", &cancelled_port).ok());
    const auto cancelled = record_of(cancelled_root, "attempt-1");
    ASSERT_TRUE(cancelled.has_value());
    ASSERT_TRUE(cancelled->outcome == AttemptOutcome::Cancelled);
    ASSERT_TRUE(cancelled->retryable);
    fs::remove_all(cancelled_root);

    const fs::path legacy_root = host_root("reconcile-legacy-owner");
    AttemptLedger legacy_ledger(legacy_root);
    AttemptIntent legacy = host_intent("leg-baseline", "attempt-1", "", 10);
    ASSERT_TRUE(legacy_ledger.reserve(*session, legacy, {}, 0).ok());
    ASSERT_TRUE(legacy_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort legacy_port;
    snapshot.owner_id = "window-1";
    snapshot.usage_measured = true;
    snapshot.prompt_tokens = -1;
    snapshot.completion_tokens = 2;
    legacy_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine legacy_engine(legacy_root);
    ASSERT_TRUE(legacy_engine.reconcile_attempt(*session, "attempt-1", &legacy_port).ok());
    const auto legacy_record = record_of(legacy_root, "attempt-1");
    ASSERT_TRUE(legacy_record.has_value());
    ASSERT_TRUE(legacy_record->outcome == AttemptOutcome::Succeeded);
    ASSERT_EQ(legacy_record->prompt_tokens, 0u);
    ASSERT_FALSE(legacy_record->usage_known);
    fs::remove_all(legacy_root);
}

TEST(research_host_reconcile_all_handles_unavailable_snapshot_and_stale) {
    const fs::path root = host_root("reconcile-all");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine.reconcile_all(&port).ok());
    const auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(record->reason.find("snapshot") != std::string::npos);
    fs::remove_all(root);

    const fs::path fail_root = host_root("reconcile-all-fail");
    AttemptLedger fail_ledger(fail_root);
    ASSERT_TRUE(
        fail_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    fs::create_directories(fail_root / "res-cache-prefill" / "attempts" / "attempt-1.result.json");
    FakeHostPort fail_port;
    ResearchHostEngine fail_engine(fail_root);
    ASSERT_FALSE(fail_engine.reconcile_all(&fail_port).ok());
    fs::remove_all(fail_root);

    const fs::path stale_root = host_root("reconcile-all-stale");
    ResearchService service(stale_root);
    ASSERT_TRUE(service.start(coordinator_charter()).ok());
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, digest}).ok());
    ASSERT_TRUE(service.adopt_plan("res-cache-prefill", fixture_plan(), 0).ok());
    ASSERT_TRUE(service.start_execution("res-cache-prefill").ok());
    const fs::path attempts = stale_root / "res-cache-prefill" / "attempts";
    fs::create_directories(attempts);
    write_envelope(attempts / "attempt-1.json", {{"research_id", "res-cache-prefill"},
                                                 {"leg_id", "leg-baseline"},
                                                 {"attempt_id", "attempt-1"},
                                                 {"charter_revision", 99},
                                                 {"token_reserve", 10},
                                                 {"owner_id", "window-1"}});
    FakeHostPort stale_port;
    ResearchHostEngine stale_engine(stale_root);
    ASSERT_TRUE(stale_engine.reconcile_all(&stale_port).status == DomainStatus::Stale);
    fs::remove_all(stale_root);
}

TEST(research_host_stop_edges) {
    const fs::path root = host_root("stop-edges");
    const std::optional<ResearchSession> session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    ResearchHostEngine engine(root);
    ASSERT_TRUE(engine.close_owner("", &port).status == DomainStatus::Invalid);

    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(engine.close_owner("window-1", &port).ok());
    auto record = record_of(root, "attempt-1");
    ASSERT_TRUE(record.has_value());
    ASSERT_TRUE(record->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(record->reason.find("binding is missing") != std::string::npos);
    fs::remove_all(root);

    const fs::path mismatch_root = host_root("stop-mismatch");
    AttemptLedger mismatch_ledger(mismatch_root);
    ASSERT_TRUE(
        mismatch_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    write_envelope(
        mismatch_root / "res-cache-prefill" / "attempts" / "attempt-1.binding.json",
        binding_payload("res-cache-prefill", "attempt-1", "other-leg", 1, "task_1", "window-1"));
    FakeHostPort mismatch_port;
    ResearchHostEngine mismatch_engine(mismatch_root);
    ASSERT_TRUE(mismatch_engine.close_owner("window-1", &mismatch_port).ok());
    const auto mismatch = record_of(mismatch_root, "attempt-1");
    ASSERT_TRUE(mismatch.has_value());
    ASSERT_TRUE(mismatch->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(mismatch->reason.find("does not match") != std::string::npos);
    fs::remove_all(mismatch_root);

    const fs::path missing_root = host_root("stop-missing-task");
    AttemptLedger missing_ledger(missing_root);
    ASSERT_TRUE(
        missing_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(missing_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort missing_port;
    ResearchHostEngine missing_engine(missing_root);
    ASSERT_TRUE(missing_engine.close_owner("window-1", &missing_port).ok());
    const auto missing = record_of(missing_root, "attempt-1");
    ASSERT_TRUE(missing.has_value());
    ASSERT_TRUE(missing->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(missing->reason.find("missing") != std::string::npos);
    fs::remove_all(missing_root);

    const fs::path terminal_root = host_root("stop-terminal");
    AttemptLedger terminal_ledger(terminal_root);
    ASSERT_TRUE(
        terminal_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(terminal_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort terminal_port;
    agent::HostWorkSnapshot snapshot;
    snapshot.found = true;
    snapshot.task_id = "task_1";
    snapshot.correlation_id = "res-cache-prefill:leg-baseline:attempt-1:1";
    snapshot.owner_id = "window-1";
    snapshot.state = agent::HostWorkState::Succeeded;
    terminal_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine terminal_engine(terminal_root);
    ASSERT_TRUE(terminal_engine.close_owner("window-1", &terminal_port).ok());
    const auto terminal = record_of(terminal_root, "attempt-1");
    ASSERT_TRUE(terminal.has_value());
    ASSERT_TRUE(terminal->outcome == AttemptOutcome::Succeeded);
    fs::remove_all(terminal_root);

    const fs::path erase_root = host_root("stop-erase");
    FakeHostPort erase_port;
    erase_port.erase_after_cancel = true;
    ResearchHostEngine erase_engine(erase_root);
    ASSERT_TRUE(erase_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", erase_root.string()), &erase_port)
                    .result.ok());
    ASSERT_TRUE(erase_engine.close_owner("window-1", &erase_port).ok());
    const auto erased = record_of(erase_root, "attempt-1");
    ASSERT_TRUE(erased.has_value());
    ASSERT_TRUE(erased->outcome == AttemptOutcome::Cancelled);
    ASSERT_FALSE(erased->usage_known);
    fs::remove_all(erase_root);

    const fs::path owner_change_root = host_root("stop-owner-change");
    AttemptLedger owner_change_ledger(owner_change_root);
    ASSERT_TRUE(
        owner_change_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0)
            .ok());
    ASSERT_TRUE(
        owner_change_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort owner_change_port;
    owner_change_port.change_owner_after_cancel = true;
    snapshot.owner_id = "window-1";
    snapshot.state = agent::HostWorkState::Running;
    snapshot.usage_measured = false;
    owner_change_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine owner_change_engine(owner_change_root);
    ASSERT_TRUE(owner_change_engine.close_owner("window-1", &owner_change_port).ok());
    const auto owner_changed = record_of(owner_change_root, "attempt-1");
    ASSERT_TRUE(owner_changed.has_value());
    ASSERT_TRUE(owner_changed->outcome == AttemptOutcome::Cancelled);
    ASSERT_FALSE(owner_changed->usage_known);
    fs::remove_all(owner_change_root);

    const fs::path snap_owner_root = host_root("stop-snapshot-owner");
    AttemptLedger snap_owner_ledger(snap_owner_root);
    ASSERT_TRUE(
        snap_owner_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(
        snap_owner_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort snap_owner_port;
    snapshot.owner_id = "other-window";
    snapshot.state = agent::HostWorkState::Running;
    snap_owner_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine snap_owner_engine(snap_owner_root);
    ASSERT_TRUE(snap_owner_engine.close_owner("window-1", &snap_owner_port).ok());
    const auto snap_owner = record_of(snap_owner_root, "attempt-1");
    ASSERT_TRUE(snap_owner.has_value());
    ASSERT_TRUE(snap_owner->outcome == AttemptOutcome::Unknown);
    fs::remove_all(snap_owner_root);

    const fs::path result_dir_root = host_root("stop-result-dir");
    AttemptLedger result_dir_ledger(result_dir_root);
    ASSERT_TRUE(
        result_dir_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0).ok());
    ASSERT_TRUE(
        result_dir_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    fs::create_directories(result_dir_root / "res-cache-prefill" / "attempts" /
                           "attempt-1.result.json");
    FakeHostPort result_dir_port;
    snapshot.owner_id = "window-1";
    snapshot.state = agent::HostWorkState::Running;
    result_dir_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine result_dir_engine(result_dir_root);
    ASSERT_FALSE(result_dir_engine.close_owner("window-1", &result_dir_port).ok());
    fs::remove_all(result_dir_root);

    const fs::path foreign_stop_root = host_root("stop-foreign-snapshot");
    AttemptLedger foreign_stop_ledger(foreign_stop_root);
    ASSERT_TRUE(
        foreign_stop_ledger.reserve(*session, host_intent("leg-baseline", "attempt-1"), {}, 0)
            .ok());
    ASSERT_TRUE(
        foreign_stop_ledger.bind("res-cache-prefill", "attempt-1", "task_1", "window-1").ok());
    FakeHostPort foreign_stop_port;
    foreign_stop_port.return_foreign_snapshot = true;
    snapshot.owner_id = "other-window";
    snapshot.state = agent::HostWorkState::Running;
    foreign_stop_port.snapshots["task_1"] = snapshot;
    ResearchHostEngine foreign_stop_engine(foreign_stop_root);
    ASSERT_TRUE(foreign_stop_engine.close_owner("window-1", &foreign_stop_port).ok());
    const auto foreign_stop = record_of(foreign_stop_root, "attempt-1");
    ASSERT_TRUE(foreign_stop.has_value());
    ASSERT_TRUE(foreign_stop->outcome == AttemptOutcome::Unknown);
    ASSERT_TRUE(foreign_stop->reason.find("owned by another") != std::string::npos);
    fs::remove_all(foreign_stop_root);

    const fs::path measured_root = host_root("stop-measured");
    FakeHostPort measured_port;
    ResearchHostEngine measured_engine(measured_root);
    ASSERT_TRUE(measured_engine
                    .launch(*session, "leg-baseline", "attempt-1",
                            host_context("window-1", measured_root.string()), &measured_port)
                    .result.ok());
    measured_port.snapshots["task_1"].usage_measured = true;
    measured_port.snapshots["task_1"].prompt_tokens = 4;
    measured_port.snapshots["task_1"].completion_tokens = 2;
    measured_port.snapshots["task_1"].artifact_path = "artifacts/stop.txt";
    ASSERT_TRUE(measured_engine.close_owner("window-1", &measured_port).ok());
    const auto measured = record_of(measured_root, "attempt-1");
    ASSERT_TRUE(measured.has_value());
    ASSERT_TRUE(measured->outcome == AttemptOutcome::Cancelled);
    ASSERT_TRUE(measured->usage_known);
    ASSERT_EQ(measured->prompt_tokens, 4u);
    ASSERT_EQ(measured->completion_tokens, 2u);
    ASSERT_EQ(measured->artifact_path, std::string("artifacts/stop.txt"));
    fs::remove_all(measured_root);
}

TEST(research_host_open_ids_and_missing_root) {
    const fs::path missing = host_root("missing-root");
    fs::remove_all(missing);
    ResearchHostEngine absent(missing);
    ASSERT_TRUE(absent.open_research_ids().empty());
    ASSERT_EQ(absent.open_attempts(), 0u);
    ASSERT_TRUE(absent.reconcile_all(nullptr).ok());
    ASSERT_TRUE(absent.shutdown(nullptr).ok());

    const fs::path root = host_root("open-ids");
    std::ofstream(root / "note.txt") << "note";
    fs::create_directories(root / "BAD");
    fs::create_directories(root / "res-cache-prefill");
    ResearchHostEngine engine(root);
    const std::vector<std::string> ids = engine.open_research_ids();
    ASSERT_EQ(ids.size(), 1u);
    ASSERT_EQ(ids[0], std::string("res-cache-prefill"));
    fs::remove_all(root);
    ASSERT_TRUE(ResearchHostEngine(root).open_research_ids().empty());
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
    snapshot.correlation_id = "res-cache-prefill:leg-baseline:attempt-1:1";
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
         {agent::HostWorkState::Interrupted, agent::HostWorkState::TimedOut,
          agent::HostWorkState::Unknown}) {
        const fs::path root =
            host_root(state == agent::HostWorkState::Interrupted
                          ? "interrupted"
                          : (state == agent::HostWorkState::TimedOut ? "timedout" : "unknown"));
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
        } else if (state == agent::HostWorkState::TimedOut) {
            ASSERT_TRUE(record->outcome == AttemptOutcome::TimedOut);
            ASSERT_TRUE(record->retryable);
        } else {
            ASSERT_TRUE(record->outcome == AttemptOutcome::Unknown);
            ASSERT_FALSE(record->retryable);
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

namespace {
struct DurableWorker {
    agent::TaskStore store;
    agent::EventBus events;
    agent::TaskService tasks{events};
    agent::ToolRegistry tools;
    agent::HostAdmission admission;
    agent::SubAgentExecutor executor;

    explicit DurableWorker(const fs::path& dir)
        : store((dir / "state").string(), (dir / "cache").string()) {
        tasks.attach_store(&store);
        tasks.restore_from_store();
        agent::Config config;
        config.stream = false;
        config.system_prompt_path = "prompts/system.md";
        config.tools_prompt_path = "prompts/tools.md";
        config.log_path = (dir / "trial.log").string();
        executor.set_config(config);
        executor.set_tasks(&tasks);
        executor.set_factory([](const agent::Config&) {
            auto client = std::make_unique<agent_test::FakeLLMClient>();
            agent_test::FakeReply reply;
            reply.content = "durable fixture";
            reply.prompt_tokens = 4;
            reply.completion_tokens = 2;
            client->script.push_back(std::move(reply));
            return client;
        });
        admission.attach(tasks, executor, tools);
    }
};
} // namespace

TEST(research_host_restores_real_task_after_lost_completion_without_inbox_ack) {
    HostAdmissionWorkspace workspace;
    const auto root = workspace.dir / "research";
    fs::create_directory(root);
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(agent::plugins::research::ResearchStore(root).save(*session).ok());
    ASSERT_TRUE(AttemptLedger(root).start_budget(*session).ok());
    auto context = host_context("window-1", workspace.dir.string());
    context.tools.clear();
    std::string id;
    {
        DurableWorker host(workspace.dir);
        auto report = ResearchHostEngine(root).launch(*session, "leg-baseline", "attempt-1",
                                                      context, &host.admission);
        ASSERT_TRUE(report.result.ok());
        id = report.task_id;
        ASSERT_TRUE(agent::test::wait_until(
            [&] { return host.admission.snapshot(id, context.owner_id).terminal(); }));
    }
    DurableWorker restarted(workspace.dir);
    ASSERT_EQ(restarted.tasks.all().size(), 1u);
    ASSERT_TRUE(ResearchHostEngine(root).reconcile_all(&restarted.admission).ok());
    ASSERT_TRUE(ResearchHostEngine(root).reconcile_all(&restarted.admission).ok());
    const auto row = record_of(root, "attempt-1");
    ASSERT_TRUE(row.has_value());
    const auto restored = restarted.admission.snapshot(id, context.owner_id);
    ASSERT_EQ(restored.error, std::string());
    ASSERT_EQ(restored.correlation_id, std::string("res-cache-prefill:leg-baseline:attempt-1:1"));
    ASSERT_TRUE(restored.usage_measured);
    ASSERT_EQ(row->reason, std::string());
    ASSERT_TRUE(row->succeeded && row->usage_known);
    ASSERT_EQ(row->prompt_tokens, 4u);
    ASSERT_EQ(row->completion_tokens, 2u);
    ASSERT_EQ(row->task_id, id);
    const auto task = restarted.tasks.get(id);
    ASSERT_TRUE(task.has_value());
    ASSERT_EQ(task->delivered_at_ms, 0);
    ASSERT_EQ(restarted.tasks.all().size(), 1u);
}

TEST(research_host_refuses_same_owner_wrong_task_or_correlation) {
    HostAdmissionWorkspace workspace;
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    for (bool wrong_id : {true, false}) {
        const auto root = workspace.dir / (wrong_id ? "id" : "correlation");
        FakeHostPort port;
        ResearchHostEngine engine(root);
        auto context = host_context("window-1", workspace.dir.string());
        auto report = engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
        ASSERT_TRUE(report.result.ok());
        auto& snapshot = port.snapshots.at(report.task_id);
        snapshot.state = agent::HostWorkState::Succeeded;
        if (wrong_id)
            snapshot.task_id = "other";
        else
            snapshot.correlation_id += "-changed";
        ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
        const auto row = record_of(root, "attempt-1");
        ASSERT_TRUE(row.has_value());
        ASSERT_TRUE(row->outcome == AttemptOutcome::Unknown && !row->retryable);
        ASSERT_FALSE(
            engine.launch(*session, "leg-baseline", "attempt-2", context, &port).result.ok());
        ASSERT_EQ(port.requests.size(), 1u);
    }
}

TEST(research_host_refuses_unwritable_task_store_before_spawn) {
    HostAdmissionWorkspace workspace;
    std::ofstream(workspace.dir / "state") << "blocked";
    DurableWorker host(workspace.dir);
    auto request = base_host_request(workspace.dir.string());
    request.tools.clear();
    ASSERT_FALSE(host.admission.submit(request).accepted);
    ASSERT_TRUE(host.tasks.all().empty());
}

TEST(research_host_crash_before_or_after_binding_never_replays_running_task) {
    HostAdmissionWorkspace workspace;
    auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    for (bool bound : {false, true}) {
        const auto root = workspace.dir / (bound ? "bound" : "unbound");
        fs::create_directory(root);
        ASSERT_TRUE(agent::plugins::research::ResearchStore(root).save(*session).ok());
        ASSERT_TRUE(AttemptLedger(root).start_budget(*session).ok());
        AttemptLedger ledger(root);
        auto intent = host_intent("leg-baseline", "attempt-1");
        ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());
        {
            DurableWorker previous(root);
            agent::TaskRecord task;
            task.kind = agent::TaskKind::Worker;
            task.owner.owner_id = intent.owner_id;

            task.correlation_id = "res-cache-prefill:leg-baseline:attempt-1:1";
            auto id = previous.tasks.create(task);
            ASSERT_FALSE(id.empty());
            ASSERT_TRUE(previous.tasks.started(id, 1));
            if (bound)
                ASSERT_TRUE(
                    ledger.bind(intent.research_id, intent.attempt_id, id, intent.owner_id).ok());
        }
        DurableWorker restored(root);
        ASSERT_EQ(restored.tasks.all().size(), 1u);
        ASSERT_TRUE(restored.tasks.all().front().state == agent::TaskState::Unknown);
        ResearchHostEngine engine(root);
        ASSERT_TRUE(engine.reconcile_all(&restored.admission).ok());
        auto row = record_of(root, intent.attempt_id);
        ASSERT_TRUE(row.has_value());
        ASSERT_TRUE(row->outcome == AttemptOutcome::Unknown && !row->retryable &&
                    !row->usage_known);
        ASSERT_FALSE(ledger.reserve(*session, host_intent("leg-baseline", "retry"), {}, 1).ok());
    }
}

TEST(research_host_damaged_settlement_blocks_new_worker) {
    HostAdmissionWorkspace workspace;
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(workspace.dir);
    auto intent = host_intent("leg-baseline", "attempt-1");
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());
    std::ofstream(workspace.dir / intent.research_id / "attempts" / "attempt-1.result.json") << "{";
    FakeHostPort port;
    auto context = host_context(intent.owner_id, workspace.dir.string());
    ResearchHostEngine engine(workspace.dir);
    ASSERT_FALSE(engine.launch(*session, intent.leg_id, "attempt-2", context, &port).result.ok());
    ASSERT_TRUE(port.requests.empty());
}

TEST(research_expired_wall_survives_restart_and_stops_owned_task) {
    HostAdmissionWorkspace workspace;
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    auto root = workspace.dir;
    auto id = session->charter().id;
    ASSERT_TRUE(agent::plugins::research::ResearchStore(root).save(*session).ok());
    ASSERT_TRUE(AttemptLedger(root).start_budget(*session).ok());
    FakeHostPort port;
    auto context = host_context("window-1", root.string());
    ASSERT_TRUE(ResearchHostEngine(root)
                    .launch(*session, "leg-baseline", "attempt-1", context, &port)
                    .result.ok());
    write_envelope(root / id / ".wall", {{"started", 1}, {"id", id}});
    ResearchHostEngine restored(root);
    ASSERT_TRUE(restored.reconcile_all(&port).ok());
    ASSERT_EQ(port.cancel_calls, 1);
    ASSERT_FALSE(
        restored.launch(*session, "leg-baseline", "attempt-2", context, &port).result.ok());
    ASSERT_EQ(port.requests.size(), 1u);
    ASSERT_TRUE(restored.reconcile_all(&port).ok());
    ASSERT_EQ(port.cancel_calls, 1);
}

TEST(research_overflowing_usage_cannot_restore_token_budget) {
    HostAdmissionWorkspace workspace;
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    AttemptLedger ledger(workspace.dir);
    auto first = host_intent("leg-baseline", "attempt-1");
    ASSERT_TRUE(ledger.reserve(*session, first, {}, 0).ok());
    agent::plugins::research::AttemptAccounting usage;
    usage.usage_known = true;
    usage.prompt_tokens = std::numeric_limits<std::uint64_t>::max();
    usage.completion_tokens = 1;
    ASSERT_TRUE(
        ledger.settle_attempt(first.research_id, first.attempt_id, AttemptOutcome::Failed, usage)
            .ok());
    ASSERT_FALSE(ledger.reserve(*session, host_intent("leg-baseline", "attempt-2"), {}, 0).ok());
}

TEST(research_live_worker_stops_at_measured_token_reservation) {
    HostAdmissionWorkspace workspace;
    const auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    FakeHostPort port;
    auto context = host_context("window-1", workspace.dir.string(), 0);
    ResearchHostEngine engine(workspace.dir);
    ASSERT_FALSE(engine.launch(*session, "leg-baseline", "attempt-1", context, &port).result.ok());
    context.token_reserve = 10;
    auto report = engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
    ASSERT_TRUE(report.result.ok());
    auto& snapshot = port.snapshots.at(report.task_id);
    snapshot.usage_measured = true;
    snapshot.prompt_tokens = 7;
    snapshot.completion_tokens = 2;
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    ASSERT_EQ(port.cancel_calls, 0);
    snapshot.completion_tokens = 3;
    ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
    ASSERT_EQ(port.cancel_calls, 1);
    auto row = record_of(workspace.dir, "attempt-1");
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(row->outcome == AttemptOutcome::Cancelled && row->usage_known);
}

TEST(research_budget_rejects_untrusted_clock_fields) {
    HostAdmissionWorkspace workspace;
    auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    const auto id = session->charter().id;
    const auto dir = workspace.dir / id;
    std::filesystem::create_directories(dir);
    AttemptLedger ledger(workspace.dir);
    const auto clock = dir / ".wall";
    for (const auto& value :
         std::vector<nlohmann::json>{{{"id", id}},
                                     {{"started", "bad"}},
                                     {{"started", 1}},
                                     {{"started", 1}, {"id", "wrong"}},
                                     {{"started", 0}, {"id", id}},
                                     {{"started", 9000000000000LL}, {"id", id}}}) {
        write_envelope(clock, value);
        ASSERT_FALSE(ledger.time_available(*session));
    }
    std::ofstream(clock) << std::string(20000, 'x');
    ASSERT_FALSE(ledger.time_available(*session));
}

TEST(research_live_worker_stops_at_invalid_usage_or_prompt_limit) {
    for (auto tokens : {std::pair<long, long>{-1, 0}, {0, -1}, {10, 0}}) {
        HostAdmissionWorkspace workspace;
        auto session = executing_fixture();
        ASSERT_TRUE(session.has_value());
        FakeHostPort port;
        auto context = host_context("window-1", workspace.dir.string(), 10);
        ResearchHostEngine engine(workspace.dir);
        auto report = engine.launch(*session, "leg-baseline", "attempt-1", context, &port);
        ASSERT_TRUE(report.result.ok());
        auto& snapshot = port.snapshots.at(report.task_id);
        snapshot.usage_measured = true;
        snapshot.prompt_tokens = tokens.first;
        snapshot.completion_tokens = tokens.second;
        ASSERT_TRUE(engine.reconcile_attempt(*session, "attempt-1", &port).ok());
        ASSERT_EQ(port.cancel_calls, 1);
    }
}

TEST(research_storage_refuses_special_files_and_missing_root) {
    HostAdmissionWorkspace workspace;
    using agent::plugins::research::fits_storage;
    ASSERT_FALSE(fits_storage(workspace.dir / "missing", 100, 1));
    fs::create_directory(workspace.dir / "nested");
    ASSERT_TRUE(fits_storage(workspace.dir, 100, 1));
    fs::create_symlink("missing", workspace.dir / "link");
    ASSERT_FALSE(fits_storage(workspace.dir, 100, 1));
}

TEST(research_admission_lock_contention_and_legacy_storage) {
    HostAdmissionWorkspace workspace;
    auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    auto intent = host_intent("leg-baseline", "attempt-1");
    auto dir = workspace.dir / intent.research_id / "attempts";
    fs::create_directories(dir);
    AttemptLedger ledger(workspace.dir);
    const int fd = ::open(dir.c_str(), O_RDONLY);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(::flock(fd, LOCK_EX | LOCK_NB) == 0);
    auto busy = ledger.reserve(*session, intent, {}, 0);
    ::close(fd);
    ASSERT_FALSE(busy.ok());
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());
    auto path = dir / "attempt-1.json";
    auto body = read_envelope_payload(path);
    body.erase("storage_bytes");
    write_envelope(path, body);
    ASSERT_FALSE(ledger.settle(intent.research_id, intent.attempt_id, true).ok());
    body["storage_bytes"] = "large";
    write_envelope(path, body);
    ASSERT_FALSE(ledger.settle(intent.research_id, intent.attempt_id, true).ok());
    std::ofstream(path) << "broken";
    ASSERT_FALSE(ledger.settle(intent.research_id, intent.attempt_id, true).ok());
    body["storage_bytes"] = 1;
    write_envelope(path, body);
    ASSERT_FALSE(ledger.settle(intent.research_id, intent.attempt_id, true).ok());
}

TEST(research_budget_corrupt_schema_and_unknown_token_reserve) {
    HostAdmissionWorkspace workspace;
    auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    auto intent = host_intent("leg-baseline", "attempt-1");
    auto dir = workspace.dir / intent.research_id;
    fs::create_directories(dir / "attempts");
    AttemptLedger ledger(workspace.dir);
    for (const auto* raw : {"{}", "{\"schema\":\"one\"}"}) {
        std::ofstream(dir / ".wall") << raw;
        ASSERT_FALSE(ledger.time_available(*session));
    }
    fs::remove(dir / ".wall");
    auto path = dir / "attempts" / "old.json";
    nlohmann::json payload = {{"leg_id", "other"}, {"attempt_id", "old"}};
    write_envelope(path, payload);
    ASSERT_FALSE(ledger.reserve(*session, intent, {}, 0).ok());
    payload["token_reserve"] = "bad";
    write_envelope(path, payload);
    ASSERT_FALSE(ledger.reserve(*session, intent, {}, 0).ok());
    payload["token_reserve"] = 0;
    write_envelope(path, payload);
    ASSERT_FALSE(ledger.reserve(*session, intent, {}, 0).ok());
}

TEST(research_observation_requires_unprivileged_read_tool) {
    using agent::plugins::research::permits_observation;
    std::atomic<int> ran{0};
    ASSERT_FALSE(permits_observation(ProbeReadTool(&ran), agent::json::object()));
    ASSERT_FALSE(permits_observation(ProbeWriteTool{}, agent::json::object()));
    ASSERT_EQ(ran.load(), 0);
}

TEST(research_attempt_rejects_symlinked_reservation_and_study_directory) {
    HostAdmissionWorkspace workspace;
    auto session = executing_fixture();
    ASSERT_TRUE(session.has_value());
    auto intent = host_intent("leg-baseline", "attempt-1");
    AttemptLedger ledger(workspace.dir);
    ASSERT_TRUE(ledger.reserve(*session, intent, {}, 0).ok());
    auto study = workspace.dir / intent.research_id;
    auto path = study / "attempts" / "attempt-1.json";
    fs::rename(path, workspace.dir / "original");
    fs::create_symlink(workspace.dir / "original", path);
    ASSERT_TRUE(ledger.scan(intent.research_id).unreadable > 0);
    fs::remove(path);
    fs::rename(workspace.dir / "original", path);
    fs::rename(study, workspace.dir / "moved");
    fs::create_directory_symlink(workspace.dir / "moved", study);
    ASSERT_FALSE(ledger.time_available(*session));
}

TEST(research_ledger_reader_refuses_nonregular_oversized_and_untrusted_paths) {
    HostAdmissionWorkspace workspace;
    using agent::plugins::research::read_ledger_file;
    ASSERT_FALSE(
        agent::plugins::research::commit_exclusive(workspace.dir / "absent" / "file", "body"));
    auto root = workspace.dir;
    auto dir = root / "study" / "attempts";
    fs::create_directories(dir);
    auto file = dir / "value.json";
    std::ofstream(file) << "value";
    ASSERT_EQ(read_ledger_file(file), std::string("value"));
    fs::resize_file(file, 0);
    ASSERT_TRUE(read_ledger_file(file).empty());
    fs::resize_file(file, 4 * 1024 * 1024 + 1);
    ASSERT_TRUE(read_ledger_file(file).empty());
    fs::create_directory(dir / "folder");
    ASSERT_TRUE(read_ledger_file(dir / "folder").empty());
    ASSERT_TRUE(read_ledger_file(root / "study" / "value.json").empty());
    ASSERT_TRUE(read_ledger_file(root / "." / ".wall").empty());
    ASSERT_TRUE(read_ledger_file(root / ".." / ".wall").empty());
    ASSERT_TRUE(read_ledger_file(root / "missing" / "study" / ".wall").empty());
    ASSERT_TRUE(read_ledger_file(file / "study" / ".wall").empty());
    fs::rename(dir, root / "other");
    fs::create_directory_symlink(root / "other", dir);
    ASSERT_TRUE(read_ledger_file(file).empty());
}
