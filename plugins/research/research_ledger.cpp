#include "plugins/research/research_ledger.h"

namespace agent::plugins::research {

EvidenceLedger::EvidenceLedger(std::filesystem::path root) : root_(std::move(root)) {}

DomainResult EvidenceLedger::put(const EvidenceRecord&) const {
    return DomainResult::accepted();
}

DomainResult EvidenceLedger::get(std::string_view, std::string_view, EvidenceRecord&) const {
    return DomainResult::invalid("research evidence is not stored");
}

} // namespace agent::plugins::research
