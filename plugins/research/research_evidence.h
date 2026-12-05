#ifndef AGENT_PLUGINS_RESEARCH_EVIDENCE_H
#define AGENT_PLUGINS_RESEARCH_EVIDENCE_H

// Pure evidence record. It stores nothing, calls no model and admits no host.
// Durable bytes and retrieval come later; this is the schema those layers check.

#include "plugins/research/research_domain.h"

#include <cstdint>
#include <string>

namespace agent::plugins::research {

inline constexpr std::size_t kMaxExcerptBytes = 4 * 1024;
inline constexpr std::size_t kMaxProvenanceBytes = 1024;
inline constexpr std::size_t kMaxLocatorBytes = 1024;
inline constexpr std::size_t kMaxObservedBytes = 1024;

enum class EvidenceKind { Source, Measurement };

struct EvidenceRecord {
    std::string id;
    EvidenceKind kind = EvidenceKind::Source;
    std::string research_id;
    std::uint32_t charter_revision = 1;
    std::string leg_id;
    std::string attempt_id;
    std::string content_sha256;
    std::string provenance;
    std::string locator;
    std::string excerpt;
    std::string publisher;
    std::string observed_at;
    std::string quality;
    std::string uncertainty;
};

DomainResult validate_evidence(const EvidenceRecord& record);

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_EVIDENCE_H
