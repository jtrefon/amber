#ifndef AGENT_PLUGINS_RESEARCH_EVIDENCE_H
#define AGENT_PLUGINS_RESEARCH_EVIDENCE_H

// Pure evidence record. It stores nothing, calls no model and admits no host.
// Durable bytes and retrieval come later; this is the schema those layers check.

#include "plugins/research/research_domain.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace agent::plugins::research {

inline constexpr std::size_t kMaxExcerptBytes = 4 * 1024;
inline constexpr std::size_t kMaxProvenanceBytes = 1024;
inline constexpr std::size_t kMaxLocatorBytes = 1024;
inline constexpr std::size_t kMaxObservedBytes = 1024;
inline constexpr std::size_t kMaxClaims = 32;
inline constexpr std::size_t kMaxFind = 32;

enum class EvidenceKind { Source, Measurement };

enum class EvidenceAccess { Available, Unavailable };

enum class ClaimStance { Support, Contradict, Qualify };

struct EvidenceClaim {
    std::string id;
    ClaimStance stance = ClaimStance::Support;
    std::string statement;
};

// Counters stay unset when the evaluator did not report them. Zero is a
// reported value; an empty optional is not a zero.
struct EmpiricalRecord {
    std::string evaluator_id;
    std::string baseline_revision;
    std::string candidate_revision;
    std::string config_digest;
    std::string dataset_split;
    std::string dataset_fingerprint;
    std::string seed;
    std::string environment;
    std::optional<std::uint64_t> wall_seconds;
    std::optional<std::uint64_t> token_count;
};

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
    std::string author;
    std::string observed_at;
    std::string retrieved_at;
    std::string quality;
    std::string uncertainty;
    EvidenceAccess access = EvidenceAccess::Available;
    bool source_independent = true;
    std::vector<EvidenceClaim> claims;
    std::optional<EmpiricalRecord> empirical;
};

DomainResult validate_evidence(const EvidenceRecord& record);

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_EVIDENCE_H
