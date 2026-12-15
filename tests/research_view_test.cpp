#include "plugins/research/research_view.h"
#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_ledger.h"
#include "tests/test_util.h"

#include "agent/sha256.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

using agent::plugins::research::AttemptAccounting;
using agent::plugins::research::AttemptIntent;
using agent::plugins::research::AttemptLedger;
using agent::plugins::research::AttemptOutcome;
using agent::plugins::research::AttemptScan;
using agent::plugins::research::build_view;
using agent::plugins::research::ClaimStance;
using agent::plugins::research::EvidenceClaim;
using agent::plugins::research::EvidenceKind;
using agent::plugins::research::EvidenceLedger;
using agent::plugins::research::EvidenceRecord;
using agent::plugins::research::LegState;
using agent::plugins::research::ResearchCharter;
using agent::plugins::research::ResearchLeg;
using agent::plugins::research::ResearchPlan;
using agent::plugins::research::ResearchSession;
using agent::plugins::research::ResearchState;
using agent::plugins::research::ResearchView;

namespace {

namespace fs = std::filesystem;

ResearchCharter view_charter() {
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

ResearchPlan view_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs.push_back(ResearchLeg{"leg-baseline", {}, "Record the cached prefix."});
    plan.legs.push_back(
        ResearchLeg{"leg-candidate", {"leg-baseline"}, "Record the prefix after the move."});
    return plan;
}

ResearchPlan three_leg_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs.push_back(ResearchLeg{"leg-a", {}, "First."});
    plan.legs.push_back(ResearchLeg{"leg-b", {"leg-a"}, "Second."});
    plan.legs.push_back(ResearchLeg{"leg-c", {"leg-b"}, "Third."});
    return plan;
}

ResearchSession draft_session() {
    std::optional<ResearchSession> session = ResearchSession::create(view_charter());
    ASSERT_TRUE(session.has_value());
    return *session;
}

ResearchSession executing_session(const ResearchPlan& plan) {
    std::optional<ResearchSession> session = ResearchSession::create(view_charter());
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->submit_for_approval().ok());
    ASSERT_TRUE(session->approve({session->charter().revision, session->digest()}).ok());
    ASSERT_TRUE(session->adopt_plan(plan, 0).ok());
    ASSERT_TRUE(session->start_execution().ok());
    return *session;
}

ResearchSession executing_session() {
    return executing_session(view_plan());
}

AttemptIntent view_intent(const std::string& leg, const std::string& attempt,
                          std::uint64_t reserve) {
    AttemptIntent intent;
    intent.research_id = "res-cache-prefill";
    intent.leg_id = leg;
    intent.attempt_id = attempt;
    intent.charter_revision = 1;
    intent.token_reserve = reserve;
    return intent;
}

fs::path view_root(const std::string& name) {
    const fs::path root = fs::temp_directory_path() / ("amber-research-view-" + name);
    fs::remove_all(root);
    return root;
}

bool leg_is(const ResearchView& view, const std::string& id, LegState state) {
    for (const auto& leg : view.legs) {
        if (leg.id == id)
            return leg.state == state;
    }
    return false;
}

EvidenceRecord view_source(const std::string& id, const std::string& retrieved_at) {
    EvidenceRecord record;
    record.id = id;
    record.kind = EvidenceKind::Source;
    record.research_id = "res-cache-prefill";
    record.charter_revision = 1;
    record.content_sha256 = std::string(64, 'a');
    record.provenance = "notes/source.md";
    record.locator = "line 4";
    record.excerpt = "The measured prefix was cached.";
    record.retrieved_at = retrieved_at;
    return record;
}

} // namespace

TEST(research_view_without_a_plan) {
    const fs::path root = view_root("no-plan");
    fs::create_directories(root / "res-cache-prefill");
    const ResearchSession session = draft_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ASSERT_TRUE(view.status.state == ResearchState::Draft);
    ASSERT_TRUE(view.legs.empty());
    ASSERT_EQ(view.budget.token_budget, session.charter().limits.token_budget);
    ASSERT_TRUE(view.budget.reserved_tokens == 0u);
    ASSERT_TRUE(view.evidence_count == 0u);
    ASSERT_TRUE(view.findings.empty());
    fs::remove_all(root);
}

TEST(research_view_marks_ready_and_pending_legs) {
    const fs::path root = view_root("ready");
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ASSERT_EQ(view.legs.size(), 2u);
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Ready));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Pending));
    ASSERT_EQ(view.legs[1].depends_on.size(), 1u);
    ASSERT_EQ(view.legs[1].depends_on.front(), "leg-baseline");
    fs::remove_all(root);
}

TEST(research_view_marks_a_leg_running_and_reserves_its_budget) {
    const fs::path root = view_root("running");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 40), {}, 0).ok());
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Running));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Pending));
    ASSERT_EQ(view.legs[0].open_attempt_id, "attempt-1");
    ASSERT_TRUE(view.budget.reserved_tokens == 40u);
    fs::remove_all(root);
}

TEST(research_view_settles_a_leg_and_releases_its_budget) {
    const fs::path root = view_root("settled");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 40), {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session.charter().id, "attempt-1", true).ok());
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Succeeded));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Ready));
    ASSERT_TRUE(view.budget.reserved_tokens == 0u);
    ASSERT_EQ(view.legs[0].attempts, 1u);
    fs::remove_all(root);
}

TEST(research_view_keeps_dependents_pending_after_a_retryable_failure) {
    const fs::path root = view_root("retry");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 10), {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session.charter().id, "attempt-1", false).ok());
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Failed));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Pending));
    fs::remove_all(root);
}

TEST(research_view_blocks_dependents_after_a_nonretryable_failure) {
    const fs::path root = view_root("nonretryable");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 10), {}, 0).ok());
    AttemptAccounting accounting;
    accounting.retryable = false;
    accounting.reason = "cap";
    ASSERT_TRUE(
        ledger
            .settle_attempt(session.charter().id, "attempt-1", AttemptOutcome::Refused, accounting)
            .ok());
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Failed));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Blocked));
    fs::remove_all(root);
}

TEST(research_view_keeps_a_retryable_leg_open_for_retry) {
    const fs::path root = view_root("retryable-single");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 10), {}, 0).ok());
    AttemptAccounting accounting;
    accounting.retryable = true;
    ASSERT_TRUE(
        ledger.settle_attempt(session.charter().id, "attempt-1", AttemptOutcome::Failed, accounting)
            .ok());
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Failed));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Pending));
    fs::remove_all(root);
}

TEST(research_view_blocks_dependents_when_attempts_are_exhausted) {
    const fs::path root = view_root("blocked");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    for (int index = 1; index <= 3; ++index) {
        const std::string attempt = "attempt-" + std::to_string(index);
        ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", attempt, 5), {}, 0).ok());
        ASSERT_TRUE(ledger.settle(session.charter().id, attempt, false).ok());
    }
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Failed));
    ASSERT_TRUE(leg_is(view, "leg-candidate", LegState::Blocked));
    fs::remove_all(root);
}

TEST(research_view_reports_findings_newest_first) {
    const fs::path root = view_root("findings");
    const ResearchSession session = executing_session();
    EvidenceLedger evidence(root);
    EvidenceRecord older = view_source("ev-older", "2026-12-01T10:00:00Z");
    EvidenceRecord newer = view_source("ev-newer", "2026-12-02T10:00:00Z");
    EvidenceClaim objection{"claim-1", ClaimStance::Contradict, "A later run disagrees."};
    newer.claims.push_back(objection);
    ASSERT_TRUE(evidence.put(older).ok());
    ASSERT_TRUE(evidence.put(newer).ok());
    const ResearchView view = build_view(session, AttemptLedger(root), evidence);
    ASSERT_EQ(view.evidence_count, 2u);
    ASSERT_EQ(view.findings.size(), 2u);
    ASSERT_EQ(view.findings[0].id, "ev-newer");
    ASSERT_TRUE(view.findings[0].contradicting);
    ASSERT_FALSE(view.findings[1].contradicting);
    fs::remove_all(root);
}

TEST(research_view_counts_a_damaged_attempt_and_still_renders) {
    const fs::path root = view_root("damaged");
    const ResearchSession session = executing_session();
    const fs::path attempts = root / session.charter().id / "attempts";
    fs::create_directories(attempts);
    std::ofstream broken(attempts / "broken.json");
    broken << "not json";
    broken.close();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ASSERT_EQ(view.unreadable_attempts, 1u);
    ASSERT_EQ(view.legs.size(), 2u);
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Ready));
    fs::remove_all(root);
}

TEST(research_view_bounds_findings_without_losing_the_count) {
    const fs::path root = view_root("bounded");
    const ResearchSession session = executing_session();
    EvidenceLedger evidence(root);
    ASSERT_TRUE(evidence.put(view_source("ev-one", "2026-12-01T10:00:00Z")).ok());
    const ResearchView view = build_view(session, AttemptLedger(root), evidence, 0);
    ASSERT_EQ(view.evidence_count, 1u);
    ASSERT_TRUE(view.findings.empty());
    fs::remove_all(root);
}

TEST(research_view_scan_skips_an_unknown_research_id) {
    const fs::path root = view_root("scan-id");
    const AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.scan("Bad Id").records.empty());
    ASSERT_TRUE(ledger.scan("Bad Id").unreadable == 0u);
    ASSERT_TRUE(EvidenceLedger(root).recent("Bad Id", 8).records.empty());
    fs::remove_all(root);
}

TEST(research_view_scan_counts_a_file_without_a_leg) {
    const fs::path root = view_root("scan-no-leg");
    const fs::path attempts = root / "res-cache-prefill" / "attempts";
    fs::create_directories(attempts / "nested");
    const auto write_envelope = [&attempts](const std::string& name,
                                            const nlohmann::json& payload) {
        nlohmann::json envelope;
        envelope["schema"] = 1;
        envelope["checksum"] = agent::sha256_hex(payload.dump());
        envelope["payload"] = payload;
        std::ofstream out(attempts / (name + ".json"));
        out << envelope.dump();
    };
    nlohmann::json no_leg;
    no_leg["research_id"] = "res-cache-prefill";
    no_leg["attempt_id"] = "attempt-x";
    write_envelope("attempt-x", no_leg);
    nlohmann::json numeric_leg;
    numeric_leg["research_id"] = "res-cache-prefill";
    numeric_leg["attempt_id"] = "attempt-y";
    numeric_leg["leg_id"] = 7;
    write_envelope("attempt-y", numeric_leg);
    std::ofstream(attempts / "notes.txt") << "not an attempt";
    const AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.scan("res-cache-prefill").records.empty());
    ASSERT_EQ(ledger.scan("res-cache-prefill").unreadable, 2u);
    fs::remove_all(root);
}

TEST(research_view_scan_counts_a_damaged_result) {
    const fs::path root = view_root("scan-damaged-result");
    const ResearchSession session = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger.reserve(session, view_intent("leg-baseline", "attempt-1", 5), {}, 0).ok());
    ASSERT_TRUE(ledger.settle(session.charter().id, "attempt-1", true).ok());
    std::ofstream broken(root / session.charter().id / "attempts" / "attempt-1.result.json");
    broken << "not json";
    broken.close();
    const AttemptScan scan = ledger.scan(session.charter().id);
    ASSERT_TRUE(scan.records.empty());
    ASSERT_EQ(scan.unreadable, 1u);
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-baseline", LegState::Ready));
    fs::remove_all(root);
}

TEST(research_view_counts_damaged_and_unrelated_evidence) {
    const fs::path root = view_root("damaged-evidence");
    const ResearchSession session = executing_session();
    const fs::path dir = root / session.charter().id;
    fs::create_directories(dir);
    std::ofstream(dir / "a") << "short name";
    std::ofstream(dir / "notes.txt") << "not evidence";
    std::ofstream(dir / "empty.json");
    std::ofstream(dir / "broken.json") << "not json";
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ASSERT_TRUE(view.evidence_count == 0u);
    ASSERT_EQ(view.unreadable_evidence, 2u);
    ASSERT_TRUE(view.findings.empty());
    fs::remove_all(root);
}

TEST(research_view_orders_equal_dates_by_id) {
    const fs::path root = view_root("tie");
    const ResearchSession session = executing_session();
    EvidenceLedger evidence(root);
    ASSERT_TRUE(evidence.put(view_source("ev-b", "2026-12-01T10:00:00Z")).ok());
    ASSERT_TRUE(evidence.put(view_source("ev-a", "2026-12-01T10:00:00Z")).ok());
    const ResearchView view = build_view(session, AttemptLedger(root), evidence);
    ASSERT_EQ(view.findings.size(), 2u);
    ASSERT_EQ(view.findings[0].id, "ev-a");
    ASSERT_EQ(view.findings[1].id, "ev-b");
    fs::remove_all(root);
}

TEST(research_view_blocks_a_leg_behind_a_blocked_dependency) {
    const fs::path root = view_root("blocked-chain");
    const ResearchSession session = executing_session(three_leg_plan());
    AttemptLedger ledger(root);
    for (int index = 1; index <= 3; ++index) {
        const std::string attempt = "attempt-" + std::to_string(index);
        ASSERT_TRUE(ledger.reserve(session, view_intent("leg-a", attempt, 5), {}, 0).ok());
        ASSERT_TRUE(ledger.settle(session.charter().id, attempt, false).ok());
    }
    const ResearchView view = build_view(session, ledger, EvidenceLedger(root));
    ASSERT_TRUE(leg_is(view, "leg-a", LegState::Failed));
    ASSERT_TRUE(leg_is(view, "leg-b", LegState::Blocked));
    ASSERT_TRUE(leg_is(view, "leg-c", LegState::Blocked));
    fs::remove_all(root);
}

TEST(research_view_is_pure_and_deterministic) {
    const fs::path root = view_root("pure");
    const ResearchSession session = executing_session();
    const ResearchSession before = session;
    AttemptLedger ledger(root);
    EvidenceLedger evidence(root);
    const ResearchView first = build_view(session, ledger, evidence);
    const ResearchView second = build_view(session, ledger, evidence);
    ASSERT_TRUE(session == before);
    ASSERT_EQ(first.legs.size(), second.legs.size());
    ASSERT_EQ(first.budget.reserved_tokens, second.budget.reserved_tokens);
    ASSERT_EQ(first.status.charter_digest, second.status.charter_digest);
    ASSERT_TRUE(first.legs[0].state == second.legs[0].state);
    fs::remove_all(root);
}
