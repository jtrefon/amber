#ifndef AGENT_PLUGINS_RESEARCH_COORDINATOR_H
#define AGENT_PLUGINS_RESEARCH_COORDINATOR_H

#include "plugins/research/research_domain.h"

#include <cstdint>
#include <string>
#include <vector>

namespace agent::plugins::research {

// A request to start one attempt of one plan leg. The coordinator decides
// whether the domain allows it. It does not call a model, a shell, or a host.
struct AttemptIntent {
    std::string research_id;
    std::string leg_id;
    std::string attempt_id;
    std::uint32_t charter_revision = 0;
};

class ResearchCoordinator {
public:
    DomainResult admit(const ResearchSession& session, const AttemptIntent& intent,
                       const std::vector<std::string>& completed_legs,
                       std::uint32_t admitted) const;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_COORDINATOR_H
