#ifndef AMBER_RESEARCH_ACCESS_H
#define AMBER_RESEARCH_ACCESS_H

#include "plugins/research/research_service.h"

namespace agent::research_host {

struct Grant {
    std::string local;
    std::string web;
    std::string server;
    std::string resource;
};

// An explicit, single-use host decision. Recheck the live review and policy
// before handing the service any transport or connection capability.
plugins::research::DomainResult step(plugins::research::ResearchService& service,
                                     const std::string& id, const std::string& token,
                                     const Grant& grant, plugins::web::WebTransport& web);
std::optional<plugins::research::ObservationSource>
next_source(const plugins::research::ResearchSession& session,
            const plugins::research::ResearchReview& review);

} // namespace agent::research_host
#endif
