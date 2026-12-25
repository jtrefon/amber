#ifndef AGENT_PLUGINS_RESEARCH_LEDGER_H
#define AGENT_PLUGINS_RESEARCH_LEDGER_H

// Immutable evidence files. A second put of the same id is refused. This is not
// the session snapshot and it does not share that file.

#include "plugins/research/research_evidence.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugins::research {

// A bounded read of the records a host would show: the newest by the record's
// own retrieved_at text (ties by id), with the readable total and the count of
// files that did not parse. It reads no clock and writes nothing.
struct EvidenceListing {
    std::size_t total = 0;
    std::size_t unreadable = 0;
    std::vector<EvidenceRecord> records;
};

std::string evidence_digest(const EvidenceRecord& record);

class EvidenceLedger {
public:
    explicit EvidenceLedger(std::filesystem::path root);

    EvidenceListing recent(std::string_view research_id, std::size_t limit) const;

    DomainResult put(const EvidenceRecord& record) const;
    DomainResult put(const EvidenceRecord& record, std::uint64_t budget) const;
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
