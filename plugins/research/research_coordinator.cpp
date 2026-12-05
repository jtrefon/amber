#include "plugins/research/research_coordinator.h"

namespace agent::plugins::research {

DomainResult ResearchCoordinator::admit(const ResearchSession& session, const AttemptIntent& intent,
                                        const std::vector<std::string>& completed_legs,
                                        std::uint32_t admitted) const {
    (void)session;
    (void)intent;
    (void)completed_legs;
    (void)admitted;
    return DomainResult::accepted();
}

} // namespace agent::plugins::research
