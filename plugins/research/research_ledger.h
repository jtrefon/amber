#ifndef AGENT_PLUGINS_RESEARCH_LEDGER_H
#define AGENT_PLUGINS_RESEARCH_LEDGER_H

// Immutable evidence files. A second put of the same id is refused. This is not
// the session snapshot and it does not share that file.

#include "plugins/research/research_evidence.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugins::research {

class EvidenceLedger {
public:
    explicit EvidenceLedger(std::filesystem::path root);

    DomainResult put(const EvidenceRecord& record) const;
    DomainResult get(std::string_view research_id, std::string_view evidence_id,
                     EvidenceRecord& out) const;
    std::vector<EvidenceRecord> find(std::string_view research_id, std::string_view leg_id,
                                     std::string_view topic, std::string_view source = {},
                                     std::uint32_t charter_revision = 0) const;
    std::string bibliography(std::string_view research_id) const;

private:
    std::filesystem::path root_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_LEDGER_H
