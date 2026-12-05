#include "plugins/research/research_coordinator.h"

namespace agent::plugins::research {
namespace {

const ResearchLeg* find_leg(const ResearchPlan& plan, std::string_view id) {
    for (const ResearchLeg& leg : plan.legs) {
        if (leg.id == id)
            return &leg;
    }
    return nullptr;
}

bool dependency_done(const ResearchLeg& leg, const std::vector<std::string>& completed) {
    for (const std::string& needed : leg.depends_on) {
        bool done = false;
        for (const std::string& finished : completed)
            done = done || finished == needed;
        if (!done)
            return false;
    }
    return true;
}

bool executing(const ResearchSession& session) {
    const std::optional<ResearchPhase> phase = session.phase();
    return session.state() == ResearchState::Active && phase == ResearchPhase::Execute &&
           session.plan().has_value();
}

} // namespace

DomainResult ResearchCoordinator::admit(const ResearchSession& session, const AttemptIntent& intent,
                                        const std::vector<std::string>& completed_legs,
                                        std::uint32_t admitted) const {
    const DomainResult attempt = validate_research_id(intent.attempt_id);
    if (!attempt.ok())
        return attempt;
    if (intent.research_id != session.charter().id)
        return DomainResult::invalid("research id does not match the session");
    if (intent.charter_revision != session.charter().revision)
        return DomainResult::stale("charter revision does not match the session");
    if (!executing(session))
        return DomainResult::refused("research is not executing");
    const ResearchLeg* leg = find_leg(*session.plan(), intent.leg_id);
    if (leg == nullptr)
        return DomainResult::invalid("research leg is not in the plan");
    if (!dependency_done(*leg, completed_legs))
        return DomainResult::refused("research leg dependency is not done");
    if (admitted >= session.charter().limits.max_concurrent_legs)
        return DomainResult::refused("research concurrency limit is reached");
    return DomainResult::accepted();
}

AttemptLedger::AttemptLedger(std::filesystem::path root) : root_(std::move(root)) {}

DomainResult AttemptLedger::reserve(const ResearchSession& session, const AttemptIntent& intent,
                                    const std::vector<std::string>& completed_legs) const {
    (void)session;
    (void)intent;
    (void)completed_legs;
    (void)root_;
    return DomainResult::accepted();
}

DomainResult AttemptLedger::settle(std::string_view research_id, std::string_view attempt_id,
                                   bool succeeded) const {
    (void)research_id;
    (void)attempt_id;
    (void)succeeded;
    return DomainResult::invalid("research attempt is missing");
}

std::vector<AttemptReservation> AttemptLedger::open(std::string_view research_id) const {
    (void)research_id;
    return {};
}

} // namespace agent::plugins::research
