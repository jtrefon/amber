#include "plugins/research/research_view.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace agent::plugins::research {
namespace {

struct LegFacts {
    bool succeeded = false;
    bool open = false;
    std::string open_attempt_id;
    std::uint32_t attempts = 0;
    std::uint32_t failures = 0;
};

std::map<std::string, LegFacts> collect_facts(const AttemptScan& scan) {
    std::map<std::string, LegFacts> facts;
    for (const AttemptRecord& record : scan.records) {
        LegFacts& leg = facts[record.leg_id];
        ++leg.attempts;
        if (!record.settled) {
            leg.open = true;
            leg.open_attempt_id = record.attempt_id;
        } else if (record.succeeded) {
            leg.succeeded = true;
        } else {
            ++leg.failures;
        }
    }
    return facts;
}

struct DependencyFlags {
    bool ready = true;
    bool blocked = false;
};

DependencyFlags evaluate_dependencies(const std::vector<std::string>& depends_on,
                                      const std::map<std::string, LegState>& states,
                                      const std::set<std::string>& exhausted) {
    DependencyFlags flags;
    for (const std::string& dependency : depends_on) {
        // Topological order guarantees every dependency was resolved already.
        const LegState state = states.at(dependency);
        if (state != LegState::Succeeded)
            flags.ready = false;
        if (state == LegState::Blocked || exhausted.count(dependency) != 0)
            flags.blocked = true;
    }
    return flags;
}

LegState state_of(const LegFacts& facts, const DependencyFlags& dependencies) {
    if (facts.succeeded)
        return LegState::Succeeded;
    if (dependencies.blocked)
        return LegState::Blocked;
    if (facts.open)
        return LegState::Running;
    if (facts.failures > 0)
        return LegState::Failed;
    if (dependencies.ready)
        return LegState::Ready;
    return LegState::Pending;
}

// One leg's state from its own attempts and its already-resolved dependencies.
// The caller supplies legs in plan order, so every dependency is in states.
LegView make_leg(const std::string& id, const std::map<std::string, const ResearchLeg*>& plan_legs,
                 const std::map<std::string, LegFacts>& facts,
                 const std::map<std::string, LegState>& states, std::set<std::string>& exhausted) {
    LegView leg;
    leg.id = id;
    leg.depends_on = plan_legs.at(id)->depends_on;
    LegFacts leg_facts;
    const auto found = facts.find(id);
    const bool has_attempts = found != facts.end();
    if (has_attempts)
        leg_facts = found->second;
    leg.attempts = leg_facts.attempts;
    if (leg_facts.open)
        leg.open_attempt_id = leg_facts.open_attempt_id;
    const DependencyFlags dependencies = evaluate_dependencies(leg.depends_on, states, exhausted);
    // A leg refused at the cap can never succeed afterwards, so a count at the
    // cap is terminal even if an earlier attempt had succeeded.
    if (leg_facts.failures >= kMaxAttemptsPerLeg)
        exhausted.insert(id);
    leg.state = state_of(leg_facts, dependencies);
    return leg;
}

FindingView make_finding(const EvidenceRecord& record) {
    FindingView finding;
    finding.id = record.id;
    finding.leg_id = record.leg_id;
    finding.access = record.access;
    finding.retrieved_at = record.retrieved_at;
    finding.contradicting =
        std::any_of(record.claims.begin(), record.claims.end(), [](const EvidenceClaim& claim) {
            return claim.stance == ClaimStance::Contradict;
        });
    return finding;
}

} // namespace

ResearchView build_view(const ResearchSession& session, const AttemptLedger& attempts,
                        const EvidenceLedger& evidence) {
    return build_view(session, attempts, evidence, kDefaultFindingLimit);
}

ResearchView build_view(const ResearchSession& session, const AttemptLedger& attempts,
                        const EvidenceLedger& evidence, std::size_t finding_limit) {
    ResearchView view;
    view.status = session.status();
    view.budget.token_budget = session.charter().limits.token_budget;
    view.budget.storage_budget = session.charter().limits.storage_bytes;

    const AttemptScan scan = attempts.scan(session.charter().id);
    view.unreadable_attempts = scan.unreadable;
    for (const AttemptRecord& record : scan.records) {
        if (!record.settled)
            view.budget.reserved_tokens += record.token_reserve;
    }

    const std::optional<ResearchPlan> plan = session.plan();
    std::map<std::string, LegState> states;
    std::set<std::string> exhausted;
    if (plan.has_value()) {
        std::map<std::string, const ResearchLeg*> plan_legs;
        for (const ResearchLeg& leg : plan->legs)
            plan_legs[leg.id] = &leg;
        const std::map<std::string, LegFacts> facts = collect_facts(scan);
        for (const std::string& id : view.status.legs) {
            LegView leg = make_leg(id, plan_legs, facts, states, exhausted);
            states[leg.id] = leg.state;
            view.legs.push_back(std::move(leg));
        }
    }

    const EvidenceListing listing = evidence.recent(session.charter().id, finding_limit);
    view.evidence_count = listing.total;
    view.unreadable_evidence = listing.unreadable;
    view.findings.reserve(listing.records.size());
    for (const EvidenceRecord& record : listing.records)
        view.findings.push_back(make_finding(record));
    return view;
}

const char* state_name(ResearchState state) noexcept {
    static constexpr const char* kNames[] = {"draft",
                                             "awaiting approval",
                                             "active",
                                             "awaiting decision",
                                             "paused",
                                             "interrupted",
                                             "completed",
                                             "failed",
                                             "cancelled"};
    return kNames[static_cast<std::size_t>(state)];
}

const char* leg_state_name(LegState state) noexcept {
    static constexpr const char* kNames[] = {"pending", "ready", "running",
                                             "succeeded", "failed", "blocked"};
    return kNames[static_cast<std::size_t>(state)];
}

} // namespace agent::plugins::research
