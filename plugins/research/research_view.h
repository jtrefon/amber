#ifndef AGENT_PLUGINS_RESEARCH_VIEW_H
#define AGENT_PLUGINS_RESEARCH_VIEW_H

// An immutable, host-facing projection of a research session and its attempt
// and evidence records. It is a pure read: no clock, no model, no writes. The
// durable aggregate contributes the charter, plan, proposal and decision; the
// ledgers contribute what has been attempted and recorded.

#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_ledger.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::plugins::research {

enum class LegState {
    Pending,   // a dependency has not succeeded yet
    Ready,     // dependencies succeeded; no attempt recorded yet
    Running,   // an attempt is reserved and not settled
    Succeeded, // a settled attempt succeeded
    Failed,    // settled attempts failed; a retry may remain
    Blocked,   // a dependency failed with no attempts left, or is blocked
};

struct LegView {
    std::string id;
    std::vector<std::string> depends_on;
    LegState state = LegState::Pending;
    std::uint32_t attempts = 0;  // reservations recorded for this leg
    std::string open_attempt_id; // empty when no attempt is open
};

struct BudgetView {
    std::uint64_t token_budget = 0;
    std::uint64_t reserved_tokens = 0; // open reservations only
    std::uint64_t storage_budget = 0;
};

struct FindingView {
    std::string id;
    std::string leg_id;
    EvidenceAccess access = EvidenceAccess::Available;
    std::string retrieved_at;   // the record's own text, never a clock
    bool contradicting = false; // any claim contradicts
};

struct ResearchView {
    ResearchStatus status;
    std::vector<LegView> legs; // plan order; empty without a plan
    BudgetView budget;
    std::size_t evidence_count = 0;
    std::vector<FindingView> findings; // bounded by the caller's limit
    std::size_t unreadable_attempts = 0;
    std::size_t unreadable_evidence = 0;
};

inline constexpr std::size_t kDefaultFindingLimit = 8;

// The calling thread must own the session; this takes no lock and writes
// nothing. Two calls with unchanged inputs produce equal views.
ResearchView build_view(const ResearchSession& session, const AttemptLedger& attempts,
                        const EvidenceLedger& evidence);
ResearchView build_view(const ResearchSession& session, const AttemptLedger& attempts,
                        const EvidenceLedger& evidence, std::size_t finding_limit);

// Stable display names for a host that prints them; no I/O, no allocation.
const char* state_name(ResearchState state) noexcept;
const char* leg_state_name(LegState state) noexcept;

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_VIEW_H
