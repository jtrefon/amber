// R1A research domain: a pure, deterministic state model for the bounded
// research workflow. No host, provider, subprocess, storage or UI is involved;
// every observation here is a caller input and every refusal must leave the
// aggregate unchanged.

#include "agent/sha256.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_store.h"
#include "test_util.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <fstream>
#include <optional>
#include <ostream>
#include <string>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace agent::plugins::research {

std::ostream& operator<<(std::ostream& os, DomainStatus status) {
    return os << static_cast<int>(status);
}

std::ostream& operator<<(std::ostream& os, ResearchState state) {
    return os << static_cast<int>(state);
}

std::ostream& operator<<(std::ostream& os, ResearchPhase phase) {
    return os << static_cast<int>(phase);
}

} // namespace agent::plugins::research

using namespace agent::plugins::research;
namespace fs = std::filesystem;

namespace {

ResearchCharter valid_charter() {
    ResearchCharter charter;
    charter.id = "res-cache-prefill";
    charter.revision = 1;
    charter.question = "Does prefix caching reduce prefill cost?";
    charter.objective = "Compare cached and uncached prefill.";
    charter.methodology = "Run a deterministic fake endpoint against both configurations.";
    charter.scope = "Read the fixture project. No shell.";
    charter.evidence_inclusion = "Measured token counters from the fake endpoint.";
    charter.evidence_exclusion = "Unobserved provider usage.";
    charter.stopping_criteria = "Stop after one matched comparison.";
    charter.evaluator = "fixture-evaluator";
    charter.baseline = "fixture-baseline";
    charter.deliverables = {"A comparison report with measured token counters."};
    return charter;
}

ResearchSession valid_session() {
    std::optional<ResearchSession> session = ResearchSession::create(valid_charter());
    ASSERT_TRUE(session.has_value());
    return *session;
}

ResearchPhase require_phase(const ResearchSession& session) {
    ASSERT_TRUE(session.phase().has_value());
    return *session.phase();
}

void approve(ResearchSession& session) {
    ASSERT_TRUE(session.submit_for_approval().ok());
    ASSERT_TRUE(session.approve({session.charter().revision, session.digest()}).ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Plan);
}

ResearchPlan two_leg_plan(std::uint32_t revision, std::uint32_t base) {
    ResearchPlan plan;
    plan.revision = revision;
    plan.base_charter_revision = base;
    plan.legs = {
        {"leg-baseline", {}, "fixture baseline"},
        {"leg-candidate", {"leg-baseline"}, "fixture candidate"},
    };
    return plan;
}

ResearchPlan cycle_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs = {
        {"leg-a", {"leg-c"}, "a"},
        {"leg-b", {"leg-a"}, "b"},
        {"leg-c", {"leg-b"}, "c"},
    };
    return plan;
}

ResearchProposal proposal(std::uint32_t revision, std::uint32_t base, std::string question) {
    ResearchProposal p;
    p.revision = revision;
    p.base_charter_revision = base;
    p.summary = "Material scope change.";
    p.charter = valid_charter();
    p.charter.revision = base + 1;
    p.charter.question = std::move(question);
    return p;
}

ResearchSession active_session_with_plan() {
    ResearchSession session = valid_session();
    approve(session);
    ASSERT_TRUE(session.adopt_plan(two_leg_plan(1, 1), 0).ok());
    return session;
}

ResearchSession accepted_change_session(std::string* old_digest = nullptr) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    if (old_digest != nullptr)
        *old_digest = session.digest();
    ResearchProposal change = proposal(1, 1, "A materially different question?");
    change.summary = "Change the question and methodology.";
    ASSERT_TRUE(session.propose(change).ok());
    ASSERT_TRUE(session.decide({1, true, "Approved scope change."}).ok());
    return session;
}

template <typename Op>
void expect_unchanged(ResearchSession& session, DomainStatus expected, Op op) {
    const ResearchSession before = session;
    const DomainResult result = op(session);
    ASSERT_EQ(result.status, expected);
    ASSERT_FALSE(result.reason.empty());
    ASSERT_TRUE(before == session);
}

void assert_charter_mutations_refused(ResearchSession& session) {
    ASSERT_EQ(session.submit_for_approval().status, DomainStatus::Refused);
    ASSERT_EQ(session.revise_charter(valid_charter(), 1).status, DomainStatus::Refused);
    ASSERT_EQ(session.approve({1, "digest"}).status, DomainStatus::Refused);
    ASSERT_EQ(session.adopt_plan(two_leg_plan(1, 1), 0).status, DomainStatus::Refused);
}

void assert_work_mutations_refused(ResearchSession& session) {
    ASSERT_EQ(session.start_execution().status, DomainStatus::Refused);
    ASSERT_EQ(session.begin_review().status, DomainStatus::Refused);
    ASSERT_EQ(session.propose(proposal(1, 1, "Change?")).status, DomainStatus::Refused);
    ASSERT_EQ(session.decide({1, true, "yes"}).status, DomainStatus::Refused);
}

void assert_lifecycle_mutations_refused(ResearchSession& session) {
    ASSERT_EQ(session.pause().status, DomainStatus::Refused);
    ASSERT_EQ(session.resume().status, DomainStatus::Refused);
    ASSERT_EQ(session.interrupt("lost").status, DomainStatus::Refused);
    ASSERT_EQ(session.complete().status, DomainStatus::Refused);
    ASSERT_EQ(session.fail("failed").status, DomainStatus::Refused);
    ASSERT_EQ(session.cancel("cancelled").status, DomainStatus::Refused);
}

void assert_every_mutation_refused(ResearchSession& session) {
    const ResearchSession before = session;
    ASSERT_TRUE(session.terminal());
    assert_charter_mutations_refused(session);
    assert_work_mutations_refused(session);
    assert_lifecycle_mutations_refused(session);
    ASSERT_TRUE(before == session);
}

} // namespace

TEST(research_identity_accepts_canonical_lowercase_ids) {
    ASSERT_TRUE(validate_research_id("res-cache-prefill").ok());
    ASSERT_TRUE(validate_research_id("r1").ok());
    ASSERT_TRUE(validate_research_id("a").ok());
    ASSERT_TRUE(validate_research_id(std::string(64, 'a')).ok());
}

TEST(research_identity_rejects_noncanonical_ids) {
    const std::vector<std::string> invalid = {
        "",
        "Research",
        "res_cache",
        "../escape",
        "res/child",
        "res child",
        "-res",
        "res-",
        "res..x",
        std::string(65, 'a'),
        "r\xc3\xa9sum\xc3\xa9",
        "res\tchild",
        "a`",
        "a{",
        "a/",
        "a:",
    };
    for (const std::string& id : invalid) {
        const DomainResult result = validate_research_id(id);
        ASSERT_EQ(result.status, DomainStatus::Invalid);
        ASSERT_FALSE(result.reason.empty());
    }
}

TEST(research_charter_validation_rejects_invalid_text) {
    ASSERT_TRUE(validate_charter(valid_charter()).ok());

    const auto check = [](const ResearchCharter& charter) {
        const DomainResult result = validate_charter(charter);
        ASSERT_EQ(result.status, DomainStatus::Invalid);
        ASSERT_FALSE(result.reason.empty());
    };

    ResearchCharter charter = valid_charter();
    charter.question.clear();
    check(charter);
    charter = valid_charter();
    charter.question = "   \n\t";
    check(charter);
    charter = valid_charter();
    charter.objective.clear();
    check(charter);
    charter = valid_charter();
    charter.methodology = "\t";
    check(charter);
    charter = valid_charter();
    charter.methodology = "\r";
    check(charter);
    charter = valid_charter();
    charter.deliverables.clear();
    check(charter);
    charter = valid_charter();
    charter.deliverables = {""};
    check(charter);
    charter = valid_charter();
    charter.deliverables = {"ok", "  "};
    check(charter);
    charter = valid_charter();
    charter.scope.clear();
    check(charter);
    charter = valid_charter();
    charter.evidence_inclusion = " ";
    check(charter);
    charter = valid_charter();
    charter.evidence_exclusion = "\t";
    check(charter);
    charter = valid_charter();
    charter.stopping_criteria = "\n";
    check(charter);
    charter = valid_charter();
    charter.evaluator.clear();
    check(charter);
    charter = valid_charter();
    charter.baseline = "  ";
    check(charter);
    charter = valid_charter();
    charter.revision = 0;
    check(charter);
    charter = valid_charter();
    charter.id = "Res-Upper";
    check(charter);
    charter = valid_charter();
    charter.question.assign(std::size_t{64} * 1024, 'x');
    check(charter);
}

TEST(research_charter_limits_are_bounded) {
    ASSERT_TRUE(validate_resource_limits(ResourceLimits{}).ok());

    const auto check = [](const ResourceLimits& limits) {
        const DomainResult result = validate_resource_limits(limits);
        ASSERT_EQ(result.status, DomainStatus::Invalid);
        ASSERT_FALSE(result.reason.empty());
    };

    ResourceLimits limits{};
    limits.max_legs = 0;
    check(limits);
    limits = {};
    limits.max_legs = 129;
    check(limits);
    limits = {};
    limits.max_concurrent_legs = 0;
    check(limits);
    limits = {};
    limits.max_concurrent_legs = 9;
    check(limits);
    limits = {};
    limits.max_legs = 2;
    limits.max_concurrent_legs = 3;
    check(limits);
    limits = {};
    limits.wall_seconds = 0;
    check(limits);
    limits = {};
    limits.wall_seconds = 7ull * 24 * 3600 + 1;
    check(limits);
    limits = {};
    limits.token_budget = 0;
    check(limits);
    limits = {};
    limits.token_budget = 1000000000ull + 1;
    check(limits);
    limits = {};
    limits.storage_bytes = 0;
    check(limits);
    limits = {};
    limits.storage_bytes = (1ull << 30) + 1;
    check(limits);
}

TEST(research_charter_digest_is_stable_and_hex) {
    const ResearchCharter charter = valid_charter();
    const std::string digest = charter_digest(charter);
    ASSERT_EQ(digest.size(), 16u);
    ASSERT_EQ(digest, charter_digest(valid_charter()));
    for (const char ch : digest) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        ASSERT_TRUE(hex);
    }
}

TEST(research_charter_digest_binds_every_charter_field) {
    const std::string digest = charter_digest(valid_charter());

    ResearchCharter changed = valid_charter();
    changed.question += " Extra.";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.revision = 2;
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.deliverables.emplace_back("A second deliverable.");
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.limits.token_budget += 1;
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.scope += " Extra.";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.evidence_inclusion += " Extra.";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.evidence_exclusion += " Extra.";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.stopping_criteria += " Extra.";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.evaluator += "-2";
    ASSERT_TRUE(charter_digest(changed) != digest);
    changed = valid_charter();
    changed.baseline += "-2";
    ASSERT_TRUE(charter_digest(changed) != digest);
}

TEST(research_charter_digest_binds_field_boundaries_and_order) {
    ResearchCharter first = valid_charter();
    first.question = "ab";
    first.objective = "c";
    ResearchCharter second = valid_charter();
    second.question = "a";
    second.objective = "bc";
    ASSERT_TRUE(charter_digest(first) != charter_digest(second));

    ResearchCharter ordered = valid_charter();
    ordered.deliverables = {"first", "second"};
    ResearchCharter reversed = ordered;
    reversed.deliverables = {"second", "first"};
    ASSERT_TRUE(charter_digest(ordered) != charter_digest(reversed));
}

TEST(research_session_creation_rejects_an_invalid_charter) {
    ResearchCharter charter = valid_charter();
    charter.question.clear();
    ASSERT_FALSE(ResearchSession::create(charter).has_value());
}

TEST(research_approval_is_refused_before_submission) {
    ResearchSession session = valid_session();
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) {
        return s.approve({s.charter().revision, s.digest()});
    });
}

TEST(research_approval_rejects_a_stale_digest_or_revision) {
    ResearchSession session = valid_session();
    ASSERT_TRUE(session.submit_for_approval().ok());
    expect_unchanged(session, DomainStatus::Stale, [](ResearchSession& s) {
        return s.approve({s.charter().revision, "stale-digest"});
    });
    expect_unchanged(session, DomainStatus::Stale, [](ResearchSession& s) {
        return s.approve({s.charter().revision + 1, s.digest()});
    });
    expect_unchanged(session, DomainStatus::Stale,
                     [](ResearchSession& s) { return s.approve({0, s.digest()}); });
    ASSERT_EQ(session.state(), ResearchState::AwaitingCharterApproval);
}

TEST(research_approval_activates_planning) {
    ResearchSession session = valid_session();
    ASSERT_TRUE(session.submit_for_approval().ok());
    const std::string digest = session.digest();

    ASSERT_TRUE(session.approve({session.charter().revision, digest}).ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Plan);
    ASSERT_TRUE(session.approval().has_value());
    ASSERT_EQ(session.approval()->revision, 1u);
    ASSERT_EQ(session.approval()->digest, digest);
    ASSERT_FALSE(session.plan().has_value());
}

TEST(research_charter_revision_is_compare_and_swap) {
    ResearchSession session = valid_session();
    ResearchCharter next = valid_charter();
    next.revision = 2;
    next.objective = "Revised objective.";

    expect_unchanged(session, DomainStatus::Stale,
                     [&](ResearchSession& s) { return s.revise_charter(next, 0); });

    ResearchCharter bad_revision = next;
    bad_revision.revision = 3;
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.revise_charter(bad_revision, 1); });

    ResearchCharter wrong_id = next;
    wrong_id.id = "res-other";
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.revise_charter(wrong_id, 1); });

    ResearchCharter invalid = next;
    invalid.question.clear();
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.revise_charter(invalid, 1); });

    ASSERT_TRUE(session.revise_charter(next, 1).ok());
    ASSERT_EQ(session.charter().revision, 2u);
    ASSERT_EQ(session.charter().objective, "Revised objective.");
    ASSERT_EQ(session.state(), ResearchState::Draft);
    ASSERT_FALSE(session.approval().has_value());
}

TEST(research_charter_revision_stales_prior_versions) {
    ResearchSession session = valid_session();
    const std::string first_digest = session.digest();
    ASSERT_TRUE(session.submit_for_approval().ok());

    ResearchCharter next = valid_charter();
    next.revision = 2;
    next.methodology = "A different methodology.";
    ASSERT_TRUE(session.revise_charter(next, 1).ok());
    ASSERT_EQ(session.state(), ResearchState::Draft);
    ASSERT_TRUE(session.submit_for_approval().ok());

    expect_unchanged(session, DomainStatus::Stale,
                     [&](ResearchSession& s) { return s.approve({1, first_digest}); });
    ASSERT_TRUE(session.approve({2, session.digest()}).ok());
}

TEST(research_charter_revision_overflow_is_refused) {
    ResearchCharter charter = valid_charter();
    charter.revision = std::numeric_limits<std::uint32_t>::max();
    std::optional<ResearchSession> session = ResearchSession::create(charter);
    ASSERT_TRUE(session.has_value());

    ResearchCharter next = charter;
    next.revision = 1;
    expect_unchanged(*session, DomainStatus::Refused,
                     [&](ResearchSession& s) { return s.revise_charter(next, charter.revision); });
}

TEST(research_plan_rejects_duplicate_legs) {
    ResearchPlan plan = two_leg_plan(1, 1);
    plan.legs[1].id = plan.legs[0].id;
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);
}

TEST(research_plan_rejects_unknown_dependencies) {
    ResearchPlan plan = two_leg_plan(1, 1);
    plan.legs[1].depends_on = {"leg-missing"};
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(1, 1);
    plan.legs[1].depends_on = {"leg-baseline", "leg-baseline"};
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);
}

TEST(research_plan_rejects_self_dependency_and_blank_legs) {
    ResearchPlan plan = two_leg_plan(1, 1);
    plan.legs[0].depends_on = {"leg-baseline"};
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(1, 1);
    plan.legs[0].id = "Leg-Upper";
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(1, 1);
    plan.legs[0].strategy = "  ";
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(1, 1);
    plan.legs[0].strategy.assign(4097, 'x');
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(1, 1);
    plan.legs.clear();
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);

    plan = two_leg_plan(0, 1);
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Invalid);
}

TEST(research_plan_rejects_cycles) {
    ASSERT_EQ(validate_plan(cycle_plan(), valid_charter()).status, DomainStatus::Invalid);
}

TEST(research_plan_rejects_stale_base_revision_and_oversize) {
    ResearchPlan plan = two_leg_plan(1, 2);
    ASSERT_EQ(validate_plan(plan, valid_charter()).status, DomainStatus::Stale);

    plan = two_leg_plan(1, 1);
    ResearchCharter small = valid_charter();
    small.limits.max_legs = 1;
    ASSERT_EQ(validate_plan(plan, small).status, DomainStatus::Invalid);

    plan.legs.clear();
    plan.legs.reserve(129);
    for (int i = 0; i < 129; ++i)
        plan.legs.push_back({"leg-" + std::to_string(i), {}, "strategy"});
    ResearchCharter large = valid_charter();
    large.limits.max_legs = 128;
    ASSERT_EQ(validate_plan(plan, large).status, DomainStatus::Invalid);
    ASSERT_FALSE(topological_order(plan).has_value());
}

TEST(research_plan_topological_order_follows_dependencies) {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs = {
        {"leg-c", {"leg-a", "leg-b"}, "c"},
        {"leg-a", {}, "a"},
        {"leg-b", {}, "b"},
    };
    const std::optional<std::vector<std::string>> order = topological_order(plan);
    ASSERT_TRUE(order.has_value());
    ASSERT_EQ(order->size(), 3u);
    ASSERT_EQ((*order)[0], "leg-a");
    ASSERT_EQ((*order)[1], "leg-b");
    ASSERT_EQ((*order)[2], "leg-c");
}

TEST(research_plan_topological_order_preserves_independent_order) {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs = {{"leg-z", {}, "z"}, {"leg-a", {}, "a"}};
    const std::optional<std::vector<std::string>> order = topological_order(plan);
    ASSERT_TRUE(order.has_value());
    ASSERT_EQ((*order)[0], "leg-z");
    ASSERT_EQ((*order)[1], "leg-a");
}

TEST(research_plan_topological_order_rejects_cycles) {
    ASSERT_FALSE(topological_order(cycle_plan()).has_value());
}

TEST(research_plan_adoption_is_compare_and_swap) {
    ResearchSession session = valid_session();
    approve(session);

    ASSERT_TRUE(session.adopt_plan(two_leg_plan(1, 1), 0).ok());
    ASSERT_TRUE(session.plan().has_value());
    ASSERT_EQ(session.plan()->revision, 1u);

    expect_unchanged(session, DomainStatus::Stale,
                     [&](ResearchSession& s) { return s.adopt_plan(two_leg_plan(2, 1), 0); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.adopt_plan(two_leg_plan(3, 1), 1); });
    expect_unchanged(session, DomainStatus::Stale,
                     [&](ResearchSession& s) { return s.adopt_plan(two_leg_plan(2, 2), 1); });

    ASSERT_TRUE(session.adopt_plan(two_leg_plan(2, 1), 1).ok());
    ASSERT_EQ(session.plan()->revision, 2u);
}

TEST(research_execution_requires_an_adopted_plan) {
    ResearchSession session = valid_session();
    approve(session);

    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.start_execution(); });
    ASSERT_TRUE(session.adopt_plan(two_leg_plan(1, 1), 0).ok());
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_EQ(require_phase(session), ResearchPhase::Execute);
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.start_execution(); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.adopt_plan(two_leg_plan(2, 1), 1); });
}

TEST(research_phase_order_is_enforced) {
    ResearchSession session = active_session_with_plan();

    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.begin_review(); });
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_EQ(require_phase(session), ResearchPhase::Review);
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.begin_review(); });
}

TEST(research_completion_requires_the_review_phase) {
    ResearchSession session = active_session_with_plan();
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.complete(); });
    ASSERT_TRUE(session.start_execution().ok());
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.complete(); });
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_TRUE(session.complete().ok());
    ASSERT_EQ(session.state(), ResearchState::Completed);
}

TEST(research_pause_and_resume_restore_the_phase) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.pause().ok());
    ASSERT_EQ(session.state(), ResearchState::Paused);
    ASSERT_FALSE(session.phase().has_value());
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.pause(); });

    ASSERT_TRUE(session.resume().ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Execute);
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.resume(); });
}

TEST(research_pause_is_refused_while_awaiting_a_decision) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "A new question?")).ok());
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.pause(); });
}

TEST(research_interrupt_and_resume_restore_the_active_phase) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_TRUE(session.interrupt("process lost").ok());
    ASSERT_EQ(session.state(), ResearchState::Interrupted);
    ASSERT_FALSE(session.phase().has_value());

    ASSERT_TRUE(session.resume().ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Review);
}

TEST(research_interrupt_preserves_a_pending_proposal) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "A different question?")).ok());
    ASSERT_EQ(session.state(), ResearchState::AwaitingDecision);

    ASSERT_TRUE(session.interrupt("host closed").ok());
    ASSERT_EQ(session.state(), ResearchState::Interrupted);
    ASSERT_TRUE(session.proposal().has_value());
}

TEST(research_resume_restores_a_pending_proposal) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.begin_review().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "A different question?")).ok());
    ASSERT_TRUE(session.interrupt("host closed").ok());

    ASSERT_TRUE(session.resume().ok());
    ASSERT_EQ(session.state(), ResearchState::AwaitingDecision);
    ASSERT_TRUE(session.proposal().has_value());
    ASSERT_EQ(session.proposal()->revision, 1u);
}

TEST(research_interrupt_while_paused_restores_pause) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.pause().ok());
    ASSERT_TRUE(session.interrupt("host closed").ok());
    ASSERT_EQ(session.state(), ResearchState::Interrupted);

    ASSERT_TRUE(session.resume().ok());
    ASSERT_EQ(session.state(), ResearchState::Paused);
    ASSERT_FALSE(session.phase().has_value());
}

TEST(research_resume_from_restored_pause_returns_to_active) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.pause().ok());
    ASSERT_TRUE(session.interrupt("host closed").ok());
    ASSERT_TRUE(session.resume().ok());
    ASSERT_TRUE(session.resume().ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Plan);
}

TEST(research_interrupt_requires_a_reason) {
    ResearchSession session = active_session_with_plan();
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.interrupt(""); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.interrupt("   "); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.interrupt(std::string(4097, 'x')); });
}

TEST(research_proposal_revision_and_base_are_compare_and_swap) {
    ResearchSession session = active_session_with_plan();
    expect_unchanged(session, DomainStatus::Stale, [](ResearchSession& s) {
        return s.propose(proposal(0, 1, "Zero revision?"));
    });
    ASSERT_TRUE(session.propose(proposal(1, 1, "Changed question one?")).ok());
    ASSERT_EQ(session.state(), ResearchState::AwaitingDecision);

    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) {
        return s.propose(proposal(2, 1, "Changed question two?"));
    });
    expect_unchanged(session, DomainStatus::Stale,
                     [](ResearchSession& s) { return s.decide({0, false, "wrong proposal"}); });

    ASSERT_TRUE(session.decide({1, false, "not now"}).ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Plan);

    expect_unchanged(session, DomainStatus::Stale, [](ResearchSession& s) {
        return s.propose(proposal(3, 1, "Revision skipped?"));
    });
    expect_unchanged(session, DomainStatus::Stale,
                     [](ResearchSession& s) { return s.propose(proposal(2, 2, "Wrong base?")); });
    ASSERT_TRUE(session.propose(proposal(2, 1, "Changed question two?")).ok());
}

TEST(research_proposal_acceptance_stages_the_new_charter) {
    ResearchSession session = accepted_change_session();
    ASSERT_EQ(session.state(), ResearchState::AwaitingCharterApproval);
    ASSERT_EQ(session.charter().revision, 2u);
    ASSERT_EQ(session.charter().question, "A materially different question?");
    ASSERT_FALSE(session.approval().has_value());
    ASSERT_FALSE(session.plan().has_value());
    ASSERT_FALSE(session.phase().has_value());
}

TEST(research_proposal_acceptance_records_the_decision) {
    ResearchSession session = accepted_change_session();
    ASSERT_EQ(session.decisions().size(), 1u);
    ASSERT_TRUE(session.decisions().front().accepted);
    ASSERT_EQ(session.decisions().front().proposal_revision, 1u);
    ASSERT_EQ(session.decisions().front().base_charter_revision, 1u);
    ASSERT_EQ(session.decisions().front().resulting_charter_revision, 2u);
}

TEST(research_proposal_acceptance_stales_the_old_approval) {
    std::string old_digest;
    ResearchSession session = accepted_change_session(&old_digest);
    expect_unchanged(session, DomainStatus::Stale,
                     [&](ResearchSession& s) { return s.approve({1, old_digest}); });
    ASSERT_TRUE(session.approve({2, session.digest()}).ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Plan);
    ASSERT_FALSE(session.plan().has_value());
}

TEST(research_proposal_rejection_returns_to_the_prior_phase) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "Rejected change?")).ok());
    ASSERT_TRUE(session.decide({1, false, "Keep the approved charter."}).ok());
    ASSERT_EQ(session.state(), ResearchState::Active);
    ASSERT_EQ(require_phase(session), ResearchPhase::Execute);
}

TEST(research_proposal_rejection_retains_the_charter_and_plan) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    const std::string before_digest = session.digest();
    ASSERT_TRUE(session.propose(proposal(1, 1, "Rejected change?")).ok());
    ASSERT_TRUE(session.decide({1, false, "Keep the approved charter."}).ok());

    ASSERT_EQ(session.charter().revision, 1u);
    ASSERT_EQ(session.digest(), before_digest);
    ASSERT_TRUE(session.plan().has_value());
    ASSERT_EQ(session.decisions().size(), 1u);
    ASSERT_FALSE(session.decisions().front().accepted);
}

TEST(research_status_is_a_pure_copy_of_the_session) {
    ResearchSession session = valid_session();
    const ResearchSession before = session;
    const ResearchStatus first = session.status();
    const ResearchStatus second = session.status();
    ASSERT_TRUE(session == before);
    ASSERT_TRUE(first.state == ResearchState::Draft);
    ASSERT_FALSE(first.terminal);
    ASSERT_FALSE(first.phase.has_value());
    ASSERT_FALSE(first.plan_revision.has_value());
    ASSERT_TRUE(first.legs.empty());
    ASSERT_FALSE(first.proposal_revision.has_value());
    ASSERT_FALSE(first.awaiting_charter_approval);
    ASSERT_FALSE(first.resume_phase.has_value());
    ASSERT_EQ(first.id, session.charter().id);
    ASSERT_EQ(first.charter_revision, 1u);
    ASSERT_EQ(first.charter_digest, session.digest());
    ASSERT_EQ(first.limits.token_budget, session.charter().limits.token_budget);
    ASSERT_EQ(second.charter_digest, first.charter_digest);
}

TEST(research_status_reports_active_execution_and_plan_order) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    const ResearchStatus status = session.status();
    ASSERT_TRUE(status.state == ResearchState::Active);
    ASSERT_FALSE(status.terminal);
    ASSERT_TRUE(status.phase.has_value() && *status.phase == ResearchPhase::Execute);
    ASSERT_TRUE(status.plan_revision.has_value() && *status.plan_revision == 1u);
    ASSERT_EQ(status.legs.size(), 2u);
    ASSERT_EQ(status.legs.front(), "leg-baseline");
    ASSERT_EQ(status.legs.back(), "leg-candidate");
    ASSERT_TRUE(status.awaiting_charter_approval == false);
}

TEST(research_status_reports_a_pending_proposal) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ResearchProposal change = proposal(1, 1, "A narrower question?");
    change.summary = "Narrow the scope to one strategy.";
    ASSERT_TRUE(session.propose(change).ok());
    const ResearchStatus status = session.status();
    ASSERT_TRUE(status.state == ResearchState::AwaitingDecision);
    ASSERT_TRUE(status.proposal_revision.has_value() && *status.proposal_revision == 1u);
    ASSERT_EQ(status.proposal_summary, change.summary);
    ASSERT_EQ(status.decision_count, 0u);
    ASSERT_FALSE(status.phase.has_value());
}

TEST(research_status_reports_pause_and_interrupt_resume_points) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.pause().ok());
    const ResearchStatus paused = session.status();
    ASSERT_TRUE(paused.state == ResearchState::Paused);
    ASSERT_TRUE(paused.resume_phase.has_value() && *paused.resume_phase == ResearchPhase::Execute);
    ASSERT_FALSE(paused.resume_to_decision);

    ASSERT_TRUE(session.resume().ok());
    ASSERT_TRUE(session.interrupt("worker lost").ok());
    const ResearchStatus interrupted = session.status();
    ASSERT_TRUE(interrupted.state == ResearchState::Interrupted);
    ASSERT_TRUE(interrupted.resume_phase.has_value() &&
                *interrupted.resume_phase == ResearchPhase::Execute);
    ASSERT_FALSE(interrupted.resume_to_decision);
    ASSERT_EQ(interrupted.outcome_reason, "worker lost");
}

TEST(research_status_reports_a_terminal_failure) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.fail("provider outage").ok());
    const ResearchStatus status = session.status();
    ASSERT_TRUE(status.state == ResearchState::Failed);
    ASSERT_TRUE(status.terminal);
    ASSERT_EQ(status.outcome_reason, "provider outage");
    ASSERT_FALSE(status.phase.has_value());
}

TEST(research_steering_proposal_carries_its_advisory_payload) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ResearchProposal change = proposal(1, 1, "A narrower question?");
    change.impact = "Drops the second strategy from the current plan.";
    change.alternatives = {"Keep the plan", "Defer to review"};
    change.objections = {"The baseline evidence is thinner than the charter claims."};
    ASSERT_TRUE(session.propose(change).ok());
    ASSERT_TRUE(session.proposal().has_value());
    ASSERT_EQ(session.proposal()->impact, change.impact);
    ASSERT_TRUE(session.proposal()->alternatives == change.alternatives);
    ASSERT_TRUE(session.proposal()->objections == change.objections);
    ASSERT_TRUE(session.decide({1, true, "Accepted the narrower scope."}).ok());
}

TEST(research_steering_proposal_rejects_an_oversized_advisory_payload) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ResearchProposal too_many = proposal(1, 1, "Too many alternatives?");
    too_many.alternatives.assign(kMaxAdvisoryItems + 1, "an alternative");
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(too_many); });
    ResearchProposal too_long = proposal(1, 1, "An objection too long?");
    too_long.objections = {std::string(kMaxReasonBytes + 1, 'x')};
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(too_long); });
    ResearchProposal blank = proposal(1, 1, "A blank objection?");
    blank.objections = {"  "};
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(blank); });
    ResearchProposal long_impact = proposal(1, 1, "An impact too long?");
    long_impact.impact = std::string(kMaxReasonBytes + 1, 'x');
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(long_impact); });
    ResearchProposal too_many_objections = proposal(1, 1, "Too many objections?");
    too_many_objections.objections.assign(kMaxAdvisoryItems + 1, "an objection");
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(too_many_objections); });
}

TEST(research_proposal_equality_sees_every_field) {
    const ResearchProposal base = proposal(1, 1, "Equal?");
    ASSERT_TRUE(base == proposal(1, 1, "Equal?"));
    std::vector<ResearchProposal> different;
    const auto changed = [&base](auto mutate) {
        ResearchProposal copy = base;
        mutate(copy);
        return copy;
    };
    different.push_back(changed([](ResearchProposal& p) { p.revision = 2; }));
    different.push_back(changed([](ResearchProposal& p) { p.base_charter_revision = 2; }));
    different.push_back(changed([](ResearchProposal& p) { p.summary = "other"; }));
    different.push_back(changed([](ResearchProposal& p) { p.charter.question = "other"; }));
    different.push_back(changed([](ResearchProposal& p) { p.impact = "x"; }));
    different.push_back(changed([](ResearchProposal& p) { p.alternatives = {"a"}; }));
    different.push_back(changed([](ResearchProposal& p) { p.objections = {"o"}; }));
    for (const ResearchProposal& other : different)
        ASSERT_FALSE(base == other);
}

TEST(research_stale_proposal_decision_is_rejected) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.propose(proposal(1, 1, "First?")).ok());
    ASSERT_TRUE(session.decide({1, false, "No."}).ok());
    ASSERT_TRUE(session.propose(proposal(2, 1, "Second?")).ok());

    expect_unchanged(session, DomainStatus::Stale,
                     [](ResearchSession& s) { return s.decide({1, true, "Stale acceptance."}); });
    ASSERT_TRUE(session.proposal().has_value());
    ASSERT_EQ(session.proposal()->revision, 2u);
    ASSERT_TRUE(session.decide({2, true, "Accepted."}).ok());
}

TEST(research_decision_requires_a_rationale) {
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.propose(proposal(1, 1, "Change?")).ok());

    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.decide({1, false, ""}); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.decide({1, false, "  "}); });
    expect_unchanged(session, DomainStatus::Invalid, [](ResearchSession& s) {
        return s.decide({1, false, std::string(4097, 'x')});
    });
}

TEST(research_proposal_rejects_a_foreign_or_malformed_charter) {
    ResearchSession session = active_session_with_plan();
    const std::string before_digest = session.digest();

    ResearchProposal foreign = proposal(1, 1, "Foreign?");
    foreign.charter.id = "res-other";
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(foreign); });

    ResearchProposal wrong_revision = proposal(1, 1, "Wrong revision?");
    wrong_revision.charter.revision = 3;
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(wrong_revision); });

    ResearchProposal invalid_charter = proposal(1, 1, "");
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(invalid_charter); });

    ResearchProposal empty_summary = proposal(1, 1, "Change?");
    empty_summary.summary.clear();
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(empty_summary); });

    ResearchProposal oversize_summary = proposal(1, 1, "Change?");
    oversize_summary.summary.assign(4097, 'x');
    expect_unchanged(session, DomainStatus::Invalid,
                     [&](ResearchSession& s) { return s.propose(oversize_summary); });

    ASSERT_EQ(session.digest(), before_digest);
    ASSERT_EQ(session.state(), ResearchState::Active);
}

TEST(research_terminal_states_are_immutable) {
    ResearchSession completed = active_session_with_plan();
    ASSERT_TRUE(completed.start_execution().ok());
    ASSERT_TRUE(completed.begin_review().ok());
    ASSERT_TRUE(completed.complete().ok());
    assert_every_mutation_refused(completed);

    ResearchSession failed = active_session_with_plan();
    ASSERT_TRUE(failed.fail("backend failed").ok());
    ASSERT_EQ(failed.state(), ResearchState::Failed);
    assert_every_mutation_refused(failed);

    ResearchSession cancelled = valid_session();
    ASSERT_TRUE(cancelled.cancel("owner cancelled").ok());
    ASSERT_EQ(cancelled.state(), ResearchState::Cancelled);
    assert_every_mutation_refused(cancelled);
}

TEST(research_fail_and_cancel_require_reasons) {
    ResearchSession session = valid_session();
    expect_unchanged(session, DomainStatus::Invalid, [](ResearchSession& s) { return s.fail(""); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.cancel("  "); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.fail(std::string(4097, 'x')); });
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.cancel(std::string(4097, 'x')); });
}

TEST(research_decision_history_is_bounded) {
    ResearchSession session = active_session_with_plan();
    std::uint32_t revision = 1;
    while (revision <= 256) {
        ASSERT_TRUE(
            session.propose(proposal(revision, 1, "Change " + std::to_string(revision) + "?"))
                .ok());
        ASSERT_TRUE(session.decide({revision, false, "rejected"}).ok());
        ++revision;
    }
    ASSERT_EQ(session.decisions().size(), 256u);

    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) {
        return s.propose(proposal(257, 1, "One too many?"));
    });
}

TEST(research_illegal_transitions_have_no_side_effects) {
    ResearchSession session = valid_session();

    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.pause(); });
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.resume(); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.interrupt("lost"); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.complete(); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.begin_review(); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.start_execution(); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.decide({1, true, "yes"}); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.propose(proposal(1, 1, "Change?")); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.adopt_plan(two_leg_plan(1, 1), 0); });
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.approve({1, "digest"}); });

    ASSERT_TRUE(session.submit_for_approval().ok());
    expect_unchanged(session, DomainStatus::Refused,
                     [](ResearchSession& s) { return s.submit_for_approval(); });
    expect_unchanged(session, DomainStatus::Refused, [](ResearchSession& s) { return s.pause(); });

    ASSERT_TRUE(session.approve({session.charter().revision, session.digest()}).ok());
    ResearchCharter next = valid_charter();
    next.revision = 2;
    expect_unchanged(session, DomainStatus::Refused,
                     [&](ResearchSession& s) { return s.revise_charter(next, 1); });
}

TEST(research_outcome_reason_is_retained_and_refused_reasons_do_not_stick) {
    ResearchSession session = active_session_with_plan();
    expect_unchanged(session, DomainStatus::Invalid,
                     [](ResearchSession& s) { return s.interrupt("  "); });
    ASSERT_TRUE(session.outcome_reason().empty());
    ASSERT_TRUE(session.interrupt("worker lost").ok());
    ASSERT_EQ(session.outcome_reason(), "worker lost");

    ResearchSession failed = active_session_with_plan();
    ASSERT_TRUE(failed.fail("measurement missing").ok());
    ASSERT_EQ(failed.outcome_reason(), "measurement missing");
    ASSERT_EQ(failed.state(), ResearchState::Failed);
}

namespace {

void rewrite_snapshot(const fs::path& file, const std::function<void(nlohmann::json&)>& mutate) {
    nlohmann::json envelope;
    {
        std::ifstream in(file);
        ASSERT_TRUE(in.good());
        in >> envelope;
    }
    mutate(envelope["payload"]);
    envelope["checksum"] = agent::sha256_hex(envelope["payload"].dump());
    std::ofstream out(file, std::ios::trunc);
    out << envelope.dump();
}

fs::path make_temp_root() {
    std::string pattern = (fs::temp_directory_path() / "amber-research-XXXXXX").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    ASSERT(mkdtemp(buffer.data()) != nullptr);
    return fs::path(buffer.data());
}

} // namespace

TEST(research_snapshot_roundtrips_the_session) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.interrupt("worker lost").ok());
    ASSERT_TRUE(store.save(session).ok());
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(*loaded.session == session);
    ASSERT_EQ(loaded.session->outcome_reason(), "worker lost");
    fs::remove_all(root);
}

TEST(research_snapshot_roundtrips_a_steering_payload) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ResearchProposal change = proposal(1, 1, "A narrower question?");
    change.impact = "Drops the second strategy.";
    change.alternatives = {"Keep the plan"};
    change.objections = {"Evidence is thin."};
    ASSERT_TRUE(session.propose(change).ok());
    ASSERT_TRUE(store.save(session).ok());
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(*loaded.session == session);
    ASSERT_EQ(loaded.session->proposal()->objections.front(), "Evidence is thin.");
    fs::remove_all(root);
}

TEST(research_snapshot_reads_a_proposal_without_the_advisory_payload) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "A narrower question?")).ok());
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    rewrite_snapshot(file, [](nlohmann::json& payload) {
        payload["proposal"].erase("impact");
        payload["proposal"].erase("alternatives");
        payload["proposal"].erase("objections");
    });
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(loaded.session->proposal().has_value());
    ASSERT_TRUE(loaded.session->proposal()->impact.empty());
    ASSERT_TRUE(loaded.session->proposal()->alternatives.empty());
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_a_malformed_advisory_payload) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(session.propose(proposal(1, 1, "A narrower question?")).ok());
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    for (int variant = 0; variant < 2; ++variant) {
        rewrite_snapshot(file, [variant](nlohmann::json& payload) {
            if (variant == 0) {
                payload["proposal"]["alternatives"] = "not-an-array";
            } else {
                payload["proposal"]["alternatives"] = nlohmann::json::array({"an alternative"});
                payload["proposal"]["objections"] = nlohmann::json::array({1});
            }
        });
        const StoredResearch loaded = store.load(session.charter().id);
        ASSERT_FALSE(loaded.result.ok());
        ASSERT_TRUE(loaded.result.status == DomainStatus::Invalid);
    }
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_a_tampered_checksum_and_unknown_schema) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    std::string bytes;
    {
        std::ifstream in(file);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    ASSERT_FALSE(bytes.empty());
    const std::string question = "\"question\":\"";
    const std::size_t question_at = bytes.find(question);
    ASSERT_TRUE(question_at != std::string::npos);
    bytes[question_at + question.size()] = 'X';
    {
        std::ofstream out(file);
        out << bytes;
    }
    const StoredResearch malformed = store.load(session.charter().id);
    ASSERT_EQ(malformed.result.status, DomainStatus::Invalid);
    ASSERT_FALSE(malformed.session.has_value());

    ASSERT_TRUE(store.save(session).ok());
    std::ifstream in(file);
    std::string fresh((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string schema = "\"schema\":1";
    const std::size_t at = fresh.find(schema);
    ASSERT_TRUE(at != std::string::npos);
    fresh.replace(at, schema.size(), "\"schema\":2");
    {
        std::ofstream out(file);
        out << fresh;
    }
    const StoredResearch unknown = store.load(session.charter().id);
    ASSERT_EQ(unknown.result.status, DomainStatus::Invalid);
    ASSERT_FALSE(unknown.session.has_value());
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_escape_and_symlink_roots) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    const StoredResearch escaped = store.load("../secrets");
    ASSERT_EQ(escaped.result.status, DomainStatus::Invalid);

    const fs::path link = root / "linked";
    const fs::path real = root / "real";
    fs::create_directory(real);
    fs::create_directory_symlink(real, link);
    ResearchStore linked(link);
    const DomainResult saved = linked.save(valid_session());
    ASSERT_EQ(saved.status, DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_snapshot_refuses_a_second_writer) {
    const fs::path root = make_temp_root();
    ResearchSession session = valid_session();
    const fs::path dir = root / session.charter().id;
    fs::create_directories(dir);
    const fs::path lock_path = dir / kWriterLockName;
    int parent_ready[2] = {};
    ASSERT_EQ(::pipe(parent_ready), 0);
    int child_ready[2] = {};
    ASSERT_EQ(::pipe(child_ready), 0);
    const pid_t child = ::fork();
    ASSERT_TRUE(child >= 0);
    if (child == 0) {
        ::close(child_ready[0]);
        ::close(parent_ready[1]);
        const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
        if (fd < 0 || ::flock(fd, LOCK_EX) != 0)
            _exit(2);
        const char go = '1';
        if (::write(child_ready[1], &go, 1) != 1)
            _exit(3);
        char done = 0;
        if (::read(parent_ready[0], &done, 1) != 1)
            _exit(4);
        _exit(0);
    }
    ::close(child_ready[1]);
    ::close(parent_ready[0]);
    char go = 0;
    ASSERT_EQ(::read(child_ready[0], &go, 1), 1);
    ResearchStore store(root);
    const DomainResult blocked = store.save(session);
    const char done = '1';
    ASSERT_EQ(::write(parent_ready[1], &done, 1), 1);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    ASSERT_EQ(blocked.status, DomainStatus::Refused);
    fs::remove_all(root);
}

namespace {

const char* const kProtocolFields[] = {
    "scope",     "evidence_inclusion", "evidence_exclusion", "stopping_criteria",
    "evaluator", "baseline",
};

nlohmann::json read_snapshot(const fs::path& file) {
    std::ifstream in(file);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return nlohmann::json::parse(bytes);
}

void write_snapshot(const fs::path& file, nlohmann::json envelope) {
    envelope["checksum"] = agent::sha256_hex(envelope.at("payload").dump());
    std::ofstream out(file);
    out << envelope.dump();
}

void expect_snapshot_roundtrip(const ResearchSession& session) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ASSERT_TRUE(store.save(session).ok());
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(*loaded.session == session);
    fs::remove_all(root);
}

} // namespace

TEST(research_snapshot_roundtrips_every_open_state) {
    expect_snapshot_roundtrip(valid_session());

    ResearchSession awaiting = valid_session();
    ASSERT_TRUE(awaiting.submit_for_approval().ok());
    expect_snapshot_roundtrip(awaiting);

    expect_snapshot_roundtrip(active_session_with_plan());

    ResearchSession executing = active_session_with_plan();
    ASSERT_TRUE(executing.start_execution().ok());
    expect_snapshot_roundtrip(executing);

    ResearchSession review = executing;
    ASSERT_TRUE(review.begin_review().ok());
    expect_snapshot_roundtrip(review);

    ResearchSession waiting = executing;
    ASSERT_TRUE(waiting.propose(proposal(1, 1, "Change the question?")).ok());
    expect_snapshot_roundtrip(waiting);

    ResearchSession rejected = waiting;
    ASSERT_TRUE(rejected.decide({1, false, "Keep the current charter."}).ok());
    expect_snapshot_roundtrip(rejected);

    ResearchSession accepted = waiting;
    ASSERT_TRUE(accepted.decide({1, true, "Approved scope change."}).ok());
    expect_snapshot_roundtrip(accepted);
}

TEST(research_snapshot_roundtrips_pause_interrupt_and_terminal_states) {
    ResearchSession executing = active_session_with_plan();
    ASSERT_TRUE(executing.start_execution().ok());

    ResearchSession paused = executing;
    ASSERT_TRUE(paused.pause().ok());
    expect_snapshot_roundtrip(paused);

    ResearchSession interrupted_active = executing;
    ASSERT_TRUE(interrupted_active.interrupt("lost during execute").ok());
    expect_snapshot_roundtrip(interrupted_active);

    ResearchSession waiting = executing;
    ASSERT_TRUE(waiting.propose(proposal(1, 1, "Change the question?")).ok());
    ASSERT_TRUE(waiting.interrupt("lost during decision").ok());
    expect_snapshot_roundtrip(waiting);

    ASSERT_TRUE(paused.interrupt("lost while paused").ok());
    expect_snapshot_roundtrip(paused);

    ResearchSession review = executing;
    ASSERT_TRUE(review.begin_review().ok());
    ASSERT_TRUE(review.complete().ok());
    expect_snapshot_roundtrip(review);

    ResearchSession failed = executing;
    ASSERT_TRUE(failed.fail("measurement missing").ok());
    expect_snapshot_roundtrip(failed);

    ResearchSession cancelled = executing;
    ASSERT_TRUE(cancelled.cancel("owner stopped").ok());
    expect_snapshot_roundtrip(cancelled);
}

TEST(research_snapshot_keeps_the_previous_commit_when_rename_does_not_happen) {
    const fs::path root = make_temp_root();
    ResearchSession original = valid_session();
    ResearchStore store(root);
    ASSERT_TRUE(store.save(original).ok());

    ResearchSession updated = original;
    ASSERT_TRUE(updated.submit_for_approval().ok());
    ResearchStore failing(root, SnapshotFault::BeforeRename);
    ASSERT_EQ(failing.save(updated).status, DomainStatus::Refused);

    const StoredResearch loaded = store.load(original.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(*loaded.session == original);
    for (const fs::directory_entry& entry : fs::directory_iterator(root / original.charter().id)) {
        const std::string name = entry.path().filename().string();
        ASSERT_TRUE(name == kSnapshotName || name == kWriterLockName);
    }
    fs::remove_all(root);
}

TEST(research_snapshot_commits_at_rename_before_directory_sync) {
    const fs::path root = make_temp_root();
    ResearchSession original = valid_session();
    ResearchStore store(root);
    ASSERT_TRUE(store.save(original).ok());

    ResearchSession updated = original;
    ASSERT_TRUE(updated.submit_for_approval().ok());
    ResearchStore failing(root, SnapshotFault::AfterRename);
    ASSERT_EQ(failing.save(updated).status, DomainStatus::Refused);

    const StoredResearch loaded = store.load(original.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(*loaded.session == updated);
    fs::remove_all(root);
}

TEST(research_snapshot_requires_the_charter_protocol) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    nlohmann::json envelope = read_snapshot(file);
    const nlohmann::json& charter = envelope.at("payload").at("charter");
    for (const char* field : kProtocolFields)
        ASSERT_TRUE(charter.contains(field));

    for (const char* field : kProtocolFields)
        envelope["payload"]["charter"].erase(field);
    write_snapshot(file, std::move(envelope));
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_EQ(loaded.result.status, DomainStatus::Invalid);
    ASSERT_FALSE(loaded.session.has_value());
    fs::remove_all(root);
}

TEST(research_snapshot_binds_an_approval_with_sha256) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    const nlohmann::json envelope = read_snapshot(file);
    const nlohmann::json& approval = envelope.at("payload").at("approval");
    ASSERT_TRUE(approval.contains("content_sha256"));
    const std::string binding = approval.at("content_sha256").get<std::string>();
    ASSERT_EQ(binding, charter_binding_sha256(session.charter()));
    ASSERT_TRUE(binding.size() == 64);
    ASSERT_TRUE(binding != session.digest());

    nlohmann::json stripped = envelope;
    stripped["payload"]["approval"].erase("content_sha256");
    write_snapshot(file, stripped);
    ASSERT_EQ(store.load(session.charter().id).result.status, DomainStatus::Invalid);

    nlohmann::json forged = envelope;
    forged["payload"]["approval"]["content_sha256"] = session.digest();
    write_snapshot(file, forged);
    ASSERT_EQ(store.load(session.charter().id).result.status, DomainStatus::Invalid);

    nlohmann::json rechartered = envelope;
    rechartered["payload"]["charter"]["question"] = "A different approved question?";
    write_snapshot(file, rechartered);
    ASSERT_EQ(store.load(session.charter().id).result.status, DomainStatus::Invalid);

    nlohmann::json lying = envelope;
    lying["payload"]["approval"]["digest"] = std::string(16, 'a');
    write_snapshot(file, lying);
    ASSERT_EQ(store.load(session.charter().id).result.status, DomainStatus::Invalid);
    fs::remove_all(root);
}

void expect_load_invalid(const ResearchStore& store, std::string_view id) {
    const StoredResearch loaded = store.load(id);
    ASSERT_EQ(loaded.result.status, DomainStatus::Invalid);
    ASSERT_FALSE(loaded.session.has_value());
}

void expect_planless_rejected(ResearchSession session) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"]["plan"] = nullptr;
    write_snapshot(file, std::move(envelope));
    expect_load_invalid(store, session.charter().id);
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_a_truncated_file) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    {
        std::ofstream out(file, std::ios::trunc);
        out << "{\"schema\":1";
    }
    expect_load_invalid(store, session.charter().id);
    ASSERT_TRUE(fs::exists(file));
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_an_oversize_file) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    {
        std::ofstream out(file, std::ios::trunc);
        out << std::string(kMaxSnapshotBytes + 1, 'x');
    }
    expect_load_invalid(store, session.charter().id);
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_a_stale_persisted_revision) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"]["approval"]["revision"] = 9;
    write_snapshot(file, envelope);
    expect_load_invalid(store, session.charter().id);

    ASSERT_TRUE(store.save(session).ok());
    envelope = read_snapshot(file);
    envelope["payload"]["plan"]["base_charter_revision"] = 9;
    write_snapshot(file, envelope);
    expect_load_invalid(store, session.charter().id);
    fs::remove_all(root);
}

TEST(research_snapshot_does_not_invent_a_missing_approval) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"]["approval"] = nullptr;
    write_snapshot(file, envelope);
    expect_load_invalid(store, session.charter().id);
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_execution_without_a_plan) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.start_execution().ok());
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"]["plan"] = nullptr;
    envelope["payload"]["phase"] = "execute";
    write_snapshot(file, envelope);
    expect_load_invalid(store, session.charter().id);
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_planless_pause_interrupt_and_completion) {
    ResearchSession paused = active_session_with_plan();
    ASSERT_TRUE(paused.start_execution().ok());
    ASSERT_TRUE(paused.pause().ok());
    expect_planless_rejected(paused);

    ResearchSession interrupted = active_session_with_plan();
    ASSERT_TRUE(interrupted.start_execution().ok());
    ASSERT_TRUE(interrupted.interrupt("lost during execute").ok());
    expect_planless_rejected(interrupted);

    ResearchSession completed = active_session_with_plan();
    ASSERT_TRUE(completed.start_execution().ok());
    ASSERT_TRUE(completed.begin_review().ok());
    ASSERT_TRUE(completed.complete().ok());
    expect_planless_rejected(completed);
}

void replace_payload_field(const fs::path& file, const char* field, nlohmann::json value) {
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"][field] = std::move(value);
    write_snapshot(file, std::move(envelope));
}

TEST(research_snapshot_rejects_unknown_enums_and_a_broken_shape) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.propose(proposal(1, 1, "A different approved question?")).ok());
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    const std::string id = session.charter().id;

    const char* fields[] = {"state",       "phase",       "paused_phase", "proposal_return_phase",
                            "resume_kind", "resume_phase"};
    for (const char* field : fields) {
        ASSERT_TRUE(store.save(session).ok());
        replace_payload_field(file, field, "not-a-value");
        expect_load_invalid(store, id);
    }

    ASSERT_TRUE(store.save(session).ok());
    replace_payload_field(file, "proposal", nullptr);
    expect_load_invalid(store, id);

    ASSERT_TRUE(store.save(session).ok());
    nlohmann::json envelope = read_snapshot(file);
    envelope["payload"]["charter"]["question"] = "";
    write_snapshot(file, envelope);
    expect_load_invalid(store, id);

    ASSERT_TRUE(store.save(session).ok());
    envelope = read_snapshot(file);
    envelope["payload"]["proposal"]["charter"]["question"] = "";
    write_snapshot(file, envelope);
    expect_load_invalid(store, id);

    ASSERT_TRUE(store.save(session).ok());
    envelope = read_snapshot(file);
    envelope["payload"]["charter"]["limits"]["max_legs"] = 0;
    write_snapshot(file, envelope);
    expect_load_invalid(store, id);

    ASSERT_TRUE(store.save(session).ok());
    envelope = read_snapshot(file);
    nlohmann::json decisions = nlohmann::json::array();
    for (int i = 0; i < 257; ++i) {
        decisions.push_back({{"accepted", false},
                             {"base_charter_revision", 1},
                             {"proposal_revision", 1},
                             {"rationale", "no"},
                             {"resulting_charter_revision", 1}});
    }
    envelope["payload"]["decisions"] = std::move(decisions);
    write_snapshot(file, std::move(envelope));
    expect_load_invalid(store, id);

    ASSERT_TRUE(store.save(session).ok());
    replace_payload_field(file, "outcome_reason", std::string(kMaxReasonBytes + 1, 'x'));
    expect_load_invalid(store, id);

    fs::remove_all(root);

    const fs::path draft_root = make_temp_root();
    ResearchStore drafts(draft_root);
    ResearchSession draft = valid_session();
    ASSERT_TRUE(drafts.save(draft).ok());
    const fs::path draft_file = draft_root / draft.charter().id / kSnapshotName;
    nlohmann::json moved = read_snapshot(draft_file);
    moved["payload"]["charter"]["id"] = "other-research";
    write_snapshot(draft_file, std::move(moved));
    expect_load_invalid(drafts, draft.charter().id);
    fs::remove_all(draft_root);
}

TEST(research_snapshot_accepts_an_interrupted_decision_without_a_plan) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = active_session_with_plan();
    ASSERT_TRUE(session.propose(proposal(1, 1, "A different approved question?")).ok());
    ASSERT_TRUE(session.interrupt("decision parked").ok());
    ASSERT_TRUE(store.save(session).ok());
    const fs::path file = root / session.charter().id / kSnapshotName;
    replace_payload_field(file, "plan", nullptr);
    const StoredResearch loaded = store.load(session.charter().id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_EQ(loaded.session->state(), ResearchState::Interrupted);
    fs::remove_all(root);
}

TEST(research_snapshot_rejects_a_missing_or_unreadable_file) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    const StoredResearch missing = store.load("missing-research");
    ASSERT_EQ(missing.result.status, DomainStatus::Invalid);

    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path dir = root / session.charter().id;
    const fs::path file = dir / kSnapshotName;
    const fs::path aside = dir / "kept.json";
    fs::rename(file, aside);
    fs::create_symlink(aside, file);
    expect_load_invalid(store, session.charter().id);
    fs::remove(file);
    fs::rename(aside, file);

    fs::remove(file);
    fs::create_directory(file);
    expect_load_invalid(store, session.charter().id);
    fs::remove(file);
    ASSERT_TRUE(store.save(session).ok());
    fs::permissions(file, fs::perms::none);
    expect_load_invalid(store, session.charter().id);
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    fs::remove_all(root);
}

TEST(research_snapshot_refuses_a_directory_it_cannot_search) {
    const fs::path root = make_temp_root();
    const fs::path blocked = root / "blocked";
    fs::create_directory(blocked);
    fs::permissions(blocked, fs::perms::owner_read);
    ResearchStore store(blocked);
    ASSERT_EQ(store.save(valid_session()).status, DomainStatus::Refused);
    fs::permissions(blocked, fs::perms::owner_all);
    fs::remove_all(root);
}

TEST(research_snapshot_refuses_a_root_that_is_not_a_directory) {
    const fs::path root = make_temp_root();
    const fs::path file_root = root / "not-a-directory";
    {
        std::ofstream out(file_root);
        out << "x";
    }
    ResearchStore store(file_root);
    ASSERT_EQ(store.save(valid_session()).status, DomainStatus::Refused);
    ASSERT_EQ(store.load("res-cache-prefill").result.status, DomainStatus::Refused);

    const fs::path missing = root / "missing-root";
    ResearchStore absent(missing);
    ASSERT_EQ(absent.save(valid_session()).status, DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_snapshot_refuses_when_the_directory_or_the_lock_cannot_be_used) {
    const fs::path root = make_temp_root();
    ResearchSession session = valid_session();
    const fs::path dir = root / session.charter().id;
    {
        std::ofstream out(dir);
        out << "x";
    }
    ResearchStore blocked_dir(root);
    ASSERT_EQ(blocked_dir.save(session).status, DomainStatus::Refused);
    fs::remove(dir);

    fs::create_directories(dir);
    fs::create_directory(dir / kSnapshotName);
    ResearchStore blocked_write(root);
    ASSERT_EQ(blocked_write.save(session).status, DomainStatus::Refused);
    fs::remove_all(dir);

    fs::create_directories(dir);
    {
        std::ofstream out(dir / kSnapshotName);
        out << "{}";
    }
    fs::create_directory(dir / kWriterLockName);
    ResearchStore blocked_lock(root);
    ASSERT_EQ(blocked_lock.save(session).status, DomainStatus::Refused);
    ASSERT_EQ(blocked_lock.load(session.charter().id).result.status, DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_snapshot_refuses_a_load_while_the_lock_is_held) {
    const fs::path root = make_temp_root();
    ResearchSession session = valid_session();
    ResearchStore store(root);
    ASSERT_TRUE(store.save(session).ok());
    const fs::path lock_path = root / session.charter().id / kWriterLockName;
    int parent_ready[2] = {};
    ASSERT_EQ(::pipe(parent_ready), 0);
    int child_ready[2] = {};
    ASSERT_EQ(::pipe(child_ready), 0);
    const pid_t child = ::fork();
    ASSERT_TRUE(child >= 0);
    if (child == 0) {
        ::close(child_ready[0]);
        ::close(parent_ready[1]);
        const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
        if (fd < 0 || ::flock(fd, LOCK_EX) != 0)
            _exit(2);
        const char go = '1';
        if (::write(child_ready[1], &go, 1) != 1)
            _exit(3);
        char done = 0;
        if (::read(parent_ready[0], &done, 1) != 1)
            _exit(4);
        _exit(0);
    }
    ::close(child_ready[1]);
    ::close(parent_ready[0]);
    char go = 0;
    ASSERT_EQ(::read(child_ready[0], &go, 1), 1);
    const StoredResearch blocked = store.load(session.charter().id);
    const char done = '1';
    ASSERT_EQ(::write(parent_ready[1], &done, 1), 1);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    ASSERT_EQ(blocked.result.status, DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_snapshot_is_owner_private) {
    const fs::path root = make_temp_root();
    ResearchStore store(root);
    ResearchSession session = valid_session();
    ASSERT_TRUE(store.save(session).ok());
    const fs::path dir = root / session.charter().id;
    const auto mask = fs::perms::owner_all | fs::perms::group_all | fs::perms::others_all;
    const auto file_mode = fs::status(dir / kSnapshotName).permissions() & mask;
    const auto dir_mode = fs::status(dir).permissions() & mask;
    ASSERT_TRUE(file_mode == (fs::perms::owner_read | fs::perms::owner_write));
    ASSERT_TRUE(dir_mode == fs::perms::owner_all);
    fs::remove_all(root);
}

TEST(research_review_rejects_invalid_and_premature_conclusions) {
    auto draft = valid_session();
    ASSERT_FALSE(draft.complete("  ").ok());
    ASSERT_FALSE(draft.complete(std::string(65536, 'x')).ok());
    ASSERT_FALSE(draft.complete("premature").ok());
    ASSERT_TRUE(draft.outcome_reason().empty());
}
