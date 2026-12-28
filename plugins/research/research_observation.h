#ifndef AMBER_RESEARCH_OBSERVATION_H
#define AMBER_RESEARCH_OBSERVATION_H

#include "plugins/research/research_domain.h"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace agent {
class ServerManager;
namespace plugins::web {
class WebTransport;
}
} // namespace agent

namespace agent::plugins::research {

enum class SourceKind { Local, Web, Mcp };

struct ObservationSource {
    SourceKind kind = SourceKind::Local;
    std::string locator;
    std::string publisher;
    std::string server = {};
};

struct ObservationStudy {
    std::string question;
    std::string supporting_line;
    std::string contrary_line;
    std::vector<ObservationSource> sources;
    std::optional<ResearchCharter> charter(const std::string& id) const;
    ResearchPlan plan() const;
    ResearchPlan plan(std::uint32_t revision) const;
};

// Reissued by the trusted host on every step. Only free, explicitly authorized
// reads belong here. The charter alone never confers access to a backend.
struct ObservationAccess {
    std::vector<ObservationSource> approved;
    web::WebTransport* web = nullptr;
    agent::ServerManager* mcp = nullptr;
    // A one-shot host may have to establish its session. Defer that effect
    // until the exact grant has matched and the ledger reservation is durable.
    std::function<agent::ServerManager*()> connect_mcp = {};
};

enum class ObservationAssessment { Insufficient, Supported, Contradicted, Conflicting };

struct ObservationReport {
    ObservationAssessment assessment = ObservationAssessment::Insufficient;
    std::vector<std::string> supporting, contradicting, unresolved, unavailable, duplicates;
    std::size_t independent_publishers = 0;
    bool conflict = false;
    bool incomplete = true;
};

} // namespace agent::plugins::research
#endif
