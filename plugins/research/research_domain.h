#ifndef AGENT_PLUGINS_RESEARCH_DOMAIN_H
#define AGENT_PLUGINS_RESEARCH_DOMAIN_H

// R1A research domain: the bounded, typed state model approved by the R0 ADR.
// This slice is pure. It performs no I/O, spawns nothing, calls no model and
// keeps no host, TaskService, provider or UI dependency. Durability lives in
// ResearchStore; R3 is the coordinator that admits actual work. Callers supply
// identity, content and time, and every refusal leaves the aggregate unchanged.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugins::research {

class ResearchStore;

inline constexpr std::size_t kMaxIdentifierBytes = 64;
inline constexpr std::size_t kMaxCharterBytes = 64 * 1024;
inline constexpr std::size_t kMaxPlanLegs = 128;
inline constexpr std::size_t kMaxDecisionHistory = 256;
inline constexpr std::size_t kMaxProposalBytes = 4 * 1024;
inline constexpr std::size_t kMaxReasonBytes = 4 * 1024;
inline constexpr std::size_t kMaxLegStrategyBytes = 4 * 1024;
// Advisory payload cap for one steering proposal: enough for the arguments a
// person actually makes, not a place to smuggle a transcript.
inline constexpr std::size_t kMaxAdvisoryItems = 16;

enum class DomainStatus {
    Ok,
    Invalid,
    Refused,
    Stale,
    Unavailable,
};

// Invalid means the caller supplied malformed input, Refused means the request
// is well formed but illegal for the current state, and Stale means a revision
// or digest compare-and-swap did not match the current record.
struct DomainResult {
    DomainStatus status = DomainStatus::Ok;
    std::string reason;

    bool ok() const noexcept { return status == DomainStatus::Ok; }

    static DomainResult accepted();
    static DomainResult invalid(std::string reason);
    static DomainResult refused(std::string reason);
    static DomainResult stale(std::string reason);
    static DomainResult unavailable(std::string reason);
};

// Conservative first-slice ceilings. They bound admission in the domain; R3
// enforces them against the host. Zero or an out-of-range value is invalid.
struct ResourceLimits {
    std::uint32_t max_legs = 16;
    std::uint32_t max_concurrent_legs = 1;
    std::uint64_t wall_seconds = 3600;
    std::uint64_t token_budget = 100000;
    std::uint64_t storage_bytes = 64 * 1024 * 1024;
};

bool operator==(const ResourceLimits& lhs, const ResourceLimits& rhs) noexcept;

// A stable, case-insensitive-safe identity: lowercase letters, digits and '-',
// starting and ending alphanumeric, at most 64 bytes. Paths, dots, uppercase and
// control characters are rejected so the id cannot become storage ambiguity.
DomainResult validate_research_id(std::string_view id);
DomainResult validate_resource_limits(const ResourceLimits& limits);

struct ResearchCharter {
    std::string id;
    std::uint32_t revision = 1;
    std::string question;
    std::string objective;
    std::string methodology;
    std::string scope;
    std::string evidence_inclusion;
    std::string evidence_exclusion;
    std::string stopping_criteria;
    std::string evaluator;
    std::string baseline;
    std::vector<std::string> deliverables;
    ResourceLimits limits;
};

bool operator==(const ResearchCharter& lhs, const ResearchCharter& rhs);

DomainResult validate_charter(const ResearchCharter& charter);
// Deterministic linkage digest over the canonical charter payload, including
// the revision. It binds an approval to exactly one charter; it is not a
// signature and grants no authority of its own.
std::string charter_digest(const ResearchCharter& charter);
// SHA-256 over the same canonical charter bytes. A persisted approval is
// checked against this binding. charter_digest remains the in-memory fingerprint.
std::string charter_binding_sha256(const ResearchCharter& charter);

struct ResearchLeg {
    std::string id;
    std::vector<std::string> depends_on;
    std::string strategy;
};

struct ResearchPlan {
    std::uint32_t revision = 1;
    std::uint32_t base_charter_revision = 1;
    std::vector<ResearchLeg> legs;
};

bool operator==(const ResearchLeg& lhs, const ResearchLeg& rhs);
bool operator==(const ResearchPlan& lhs, const ResearchPlan& rhs);

// Structural validation plus the charter's leg ceiling. A base revision that
// no longer matches the charter is Stale; duplicate, unknown, self and cyclic
// dependencies and oversize plans are Invalid.
DomainResult validate_plan(const ResearchPlan& plan, const ResearchCharter& charter);
std::optional<std::vector<std::string>> topological_order(const ResearchPlan& plan);

struct CharterApproval {
    std::uint32_t revision = 0;
    std::string digest;
};

bool operator==(const CharterApproval& lhs, const CharterApproval& rhs);

struct ResearchProposal {
    std::uint32_t revision = 0;
    std::uint32_t base_charter_revision = 0;
    std::string summary;
    ResearchCharter charter;
    // The advisory payload a steering proposal carries: what the change costs,
    // what else was considered, and the evidence-based objections. Empty on a
    // proposal that did not come from a conversation. It informs the decision;
    // it neither grants authority nor acts as a veto.
    std::string impact;
    std::vector<std::string> alternatives;
    std::vector<std::string> objections;
};

bool operator==(const ResearchProposal& lhs, const ResearchProposal& rhs);

struct ResearchDecision {
    std::uint32_t proposal_revision = 0;
    bool accepted = false;
    std::string rationale;
};

struct RecordedDecision {
    std::uint32_t proposal_revision = 0;
    bool accepted = false;
    std::uint32_t base_charter_revision = 0;
    std::uint32_t resulting_charter_revision = 0;
    std::string rationale;
};

bool operator==(const RecordedDecision& lhs, const RecordedDecision& rhs);

enum class ResearchState {
    Draft,
    AwaitingCharterApproval,
    Active,
    AwaitingDecision,
    Paused,
    Interrupted,
    Completed,
    Failed,
    Cancelled,
};

enum class ResearchPhase {
    Plan,
    Execute,
    Review,
};

bool is_terminal(ResearchState state) noexcept;

// A cheap, immutable projection of the durable session for a host UI. It is a
// pure function of the aggregate: no inference, no I/O, no ambient time, and
// reading it never mutates the session. Attempt-level facts (which legs run,
// budget spent or reserved, findings) belong to the coordinator, which adds
// them around this snapshot rather than inside it.
struct ResearchStatus {
    std::string id;
    ResearchState state = ResearchState::Draft;
    bool terminal = false;
    std::optional<ResearchPhase> phase; // set only while Active
    std::uint32_t charter_revision = 0;
    std::string charter_digest;
    std::optional<std::uint32_t> plan_revision;
    std::vector<std::string> legs; // topological order of the adopted plan
    std::size_t decision_count = 0;
    std::optional<std::uint32_t> proposal_revision; // awaiting a decision
    std::string proposal_summary;
    bool awaiting_charter_approval = false;
    std::optional<ResearchPhase> resume_phase; // Paused or Interrupted
    bool resume_to_decision = false;           // Interrupted on a pending proposal
    std::string outcome_reason;
    ResourceLimits limits;
};

// A single-owner aggregate. It has no lock and no ambient time: exactly one
// thread mutates it and every operation is a deterministic function of the
// current record and the caller's input. Terminal states reject every mutation.
class ResearchSession {
public:
    static std::optional<ResearchSession> create(ResearchCharter charter);

    const ResearchCharter& charter() const noexcept { return charter_; }
    const std::optional<CharterApproval>& approval() const noexcept { return approval_; }
    const std::optional<ResearchPlan>& plan() const noexcept { return plan_; }
    const std::optional<ResearchProposal>& proposal() const noexcept { return proposal_; }
    const std::vector<RecordedDecision>& decisions() const noexcept { return decisions_; }
    ResearchState state() const noexcept { return state_; }
    const std::string& outcome_reason() const noexcept { return outcome_reason_; }
    bool terminal() const noexcept { return is_terminal(state_); }
    std::optional<ResearchPhase> phase() const noexcept;
    ResearchStatus status() const;
    std::string digest() const { return charter_digest(charter_); }

    DomainResult submit_for_approval();
    DomainResult revise_charter(ResearchCharter revised, std::uint32_t expected_revision);
    DomainResult approve(CharterApproval approval);
    DomainResult adopt_plan(ResearchPlan plan, std::uint32_t expected_revision);
    DomainResult start_execution();
    DomainResult begin_review();
    DomainResult propose(ResearchProposal proposal);
    DomainResult decide(ResearchDecision decision);
    DomainResult pause();
    DomainResult resume();
    DomainResult interrupt(const std::string& reason);
    DomainResult complete();
    DomainResult complete(const std::string& conclusion);
    DomainResult fail(const std::string& reason);
    DomainResult cancel(const std::string& reason);

    bool operator==(const ResearchSession& other) const;

private:
    enum class ResumeKind {
        ActivePhase,
        AwaitingDecision,
        Paused,
    };

    struct ResumePoint {
        ResumeKind kind = ResumeKind::ActivePhase;
        ResearchPhase phase = ResearchPhase::Plan;
    };

    friend class ResearchStore;

    ResearchSession() = default;

    ResearchCharter charter_;
    std::optional<CharterApproval> approval_;
    std::optional<ResearchPlan> plan_;
    std::optional<ResearchProposal> proposal_;
    std::vector<RecordedDecision> decisions_;
    ResearchState state_ = ResearchState::Draft;
    ResearchPhase phase_ = ResearchPhase::Plan;        // valid while Active
    ResearchPhase paused_phase_ = ResearchPhase::Plan; // valid while Paused
    ResearchPhase proposal_return_phase_ = ResearchPhase::Plan;
    ResumePoint resume_point_; // valid while Interrupted
    std::uint32_t proposal_revision_ = 0;
    std::string outcome_reason_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_DOMAIN_H
