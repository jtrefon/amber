#ifndef AGENT_PLUGINS_RESEARCH_COORDINATOR_H
#define AGENT_PLUGINS_RESEARCH_COORDINATOR_H

#include "plugins/research/research_domain.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugins::research {

// A request to start one attempt of one plan leg. The coordinator decides
// whether the domain allows it. It does not call a model, a shell, or a host.
// A leg may be reserved at most this many times; a failure does not raise it.
constexpr std::uint32_t kMaxAttemptsPerLeg = 3;

struct AttemptIntent {
    std::string research_id;
    std::string leg_id;
    std::string attempt_id;
    std::uint32_t charter_revision = 0;
    std::uint64_t token_reserve = 0;
    std::string owner_id = {};
};

enum class AttemptOutcome : std::uint8_t {
    Succeeded,
    Failed,
    Cancelled,
    TimedOut,
    Interrupted,
    Unknown,
    Refused,
};

const char* attempt_outcome_name(AttemptOutcome outcome) noexcept;
bool parse_attempt_outcome(std::string_view name, AttemptOutcome& out) noexcept;

// The durable link an admission writes after the host returns a task id, and
// the accounting recorded with a settled outcome. Missing usage is never
// treated as zero for budget release.
struct AttemptBinding {
    std::string research_id;
    std::string attempt_id;
    std::string leg_id;
    std::uint32_t charter_revision = 0;
    std::string task_id;
    std::string owner_id;
};

struct AttemptAccounting {
    std::string task_id;
    bool usage_known = false;
    std::uint64_t prompt_tokens = 0;
    std::uint64_t completion_tokens = 0;
    bool retryable = true;
    std::string artifact_path;
    std::string reason;
    std::string summary;
};

enum class MeasurementClass {
    Improvement,
    Regression,
    Inconclusive,
    Invalid,
};

// Compares one candidate measurement with its matched baseline. It records a
// class and does not merge, promote, or change the worktree.
MeasurementClass classify_measurement(double baseline, double candidate, double tolerance,
                                      bool higher_is_better);

// A candidate may write under worktree and must not resolve onto the evaluator
// or outside the worktree. Symlinks are resolved before the check.
DomainResult confine_candidate(const std::filesystem::path& worktree,
                               const std::filesystem::path& evaluator,
                               const std::filesystem::path& candidate);

class ResearchCoordinator {
public:
    DomainResult admit(const ResearchSession& session, const AttemptIntent& intent,
                       const std::vector<std::string>& completed_legs,
                       std::uint32_t admitted) const;
};

// A reservation written before any effect. Reloading a ledger that has no
// result file reports the attempt open; it does not invent a success.
struct AttemptReservation {
    AttemptIntent intent;
    bool settled = false;
    bool succeeded = false;
};

// One recorded attempt as the ledger stored it. A reservation with a
// settlement file is settled; the outcome is the recorded result, never an
// inference from a missing file or from elapsed time.
struct AttemptRecord {
    std::string attempt_id;
    std::string leg_id;
    std::string owner_id;
    std::uint32_t charter_revision = 0;
    std::uint64_t token_reserve = 0;
    bool settled = false;
    bool succeeded = false;
    AttemptOutcome outcome = AttemptOutcome::Failed;
    bool retryable = true;
    std::string task_id;
    bool usage_known = false;
    std::uint64_t prompt_tokens = 0;
    std::uint64_t completion_tokens = 0;
    std::string artifact_path;
    std::string reason;
    std::string summary = {};
};

// A full, deterministic read of one research record's attempts, ordered by
// attempt id. A file that does not parse is counted and skipped: a status
// snapshot still renders while a record is damaged, and it does not guess.
struct AttemptScan {
    std::vector<AttemptRecord> records;
    std::size_t unreadable = 0;
};

class AttemptLedger {
public:
    explicit AttemptLedger(std::filesystem::path root);

    DomainResult start_budget(const ResearchSession& session) const;
    // The same clock and token charges used to admit the next attempt.
    std::optional<std::uint64_t> elapsed(const ResearchSession& session) const;
    std::uint64_t charged_tokens(const ResearchSession& session) const;
    bool time_available(const ResearchSession& session) const;
    AttemptScan scan(std::string_view research_id) const;

    // elapsed_seconds is the caller's measured time and is always supplied:
    // unknown values are refused. The durable wall clock is checked as well.
    DomainResult reserve(const ResearchSession& session, const AttemptIntent& intent,
                         const std::vector<std::string>& completed_legs,
                         std::optional<std::uint64_t> elapsed_seconds) const;
    DomainResult settle(std::string_view research_id, std::string_view attempt_id,
                        bool succeeded) const;
    // Write the durable task binding once, after host admission returned a
    // task id. Repeating the identical binding is idempotent.
    DomainResult bind(std::string_view research_id, std::string_view attempt_id,
                      std::string_view task_id, std::string_view owner_id) const;
    std::optional<AttemptBinding> binding(std::string_view research_id,
                                          std::string_view attempt_id) const;
    std::optional<AttemptReservation> reservation(std::string_view research_id,
                                                  std::string_view attempt_id) const;
    // Record a rich outcome (cancelled/unknown/interrupted/refused...), its
    // accounting and its artifact pointer. An identical repeat is idempotent.
    DomainResult settle_attempt(std::string_view research_id, std::string_view attempt_id,
                                AttemptOutcome outcome, const AttemptAccounting& accounting) const;
    // An attempt with no result stays open. Reconcile reports that gap and
    // does not write a result or start another attempt.
    DomainResult reconcile(std::string_view research_id, std::string_view attempt_id) const;
    // Refused while any plan leg has no settled attempt, or an attempt is still open.
    DomainResult conclude(const ResearchSession& session) const;
    std::vector<AttemptReservation> open(std::string_view research_id) const;

private:
    std::filesystem::path root_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_COORDINATOR_H
