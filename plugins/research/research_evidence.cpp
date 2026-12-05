#include "plugins/research/research_evidence.h"

namespace agent::plugins::research {

DomainResult validate_evidence(const EvidenceRecord&) {
    return DomainResult::accepted();
}

} // namespace agent::plugins::research
