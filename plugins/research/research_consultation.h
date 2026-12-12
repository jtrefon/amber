#ifndef AGENT_PLUGINS_RESEARCH_CONSULTATION_H
#define AGENT_PLUGINS_RESEARCH_CONSULTATION_H

// An advisory conversation that runs beside a research session. It reads an
// immutable ResearchView and a bounded evidence selection, asks a host-owned
// model instance, and keeps its own bounded history. It never holds or touches
// the execution agent, and it changes no durable state: a material change comes
// back as a ResearchProposal for the caller to submit through the revisioned
// CAS in ResearchSession::propose.

#include "plugins/research/research_evidence.h"
#include "plugins/research/research_view.h"

#include "agent/process.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace agent::plugins::research {

inline constexpr std::size_t kMaxConsultationTurns = 16;
inline constexpr std::size_t kMaxPromptTurns = 4;
inline constexpr std::size_t kMaxConsultationQuestionBytes = 4 * 1024;
inline constexpr std::size_t kMaxConsultationAnswerBytes = 8 * 1024;
inline constexpr std::size_t kMaxConsultationCitations = 32;
inline constexpr std::size_t kMaxPromptEvidence = 8;
inline constexpr std::size_t kMaxPromptEvidenceBytes = 12 * 1024;
inline constexpr std::size_t kMaxPromptTurnBytes = 2 * 1024;

enum class ConsultationState {
    Idle,
    Queued,   // the host dispatched the turn; the endpoint may still be busy
    Running,  // the model is answering
    Answered, // the last turn was validated and recorded
    Failed,
    Cancelled,
};

struct ConsultationRequest {
    std::string research_id;
    std::uint32_t charter_revision = 0; // the snapshot the question was asked under
    std::string question;
    std::vector<std::string> evidence_ids; // optional emphasis, bounded
};

struct ConsultationAnswer {
    std::string text;
    std::vector<std::string> citations;       // ids present in the prompt
    std::optional<ResearchProposal> proposal; // advisory draft, structurally valid
};

struct ConsultationTurn {
    ConsultationRequest request;
    ConsultationAnswer answer;
    std::uint32_t charter_revision = 0; // the view the answer was produced under
};

struct ConsultationPrompt {
    std::string system;
    std::string user;
    std::vector<std::string> evidence_ids; // the citable set
};

// Implemented by the host. One instance per consultation lane, backed by an
// agent instance that no other lane shares.
class ConsultationModel {
public:
    virtual ~ConsultationModel() = default;
    // Returns nullopt when cancelled or failed; `reason` names why.
    virtual std::optional<ConsultationAnswer> ask(const ConsultationPrompt& prompt,
                                                  agent::CancellationToken& cancel,
                                                  std::string& reason) = 0;
};

DomainResult validate_consultation_request(const ConsultationRequest& request);
DomainResult validate_consultation_answer(const ConsultationAnswer& answer,
                                          const std::vector<std::string>& evidence_ids,
                                          std::string_view research_id);

class ConsultationLane {
public:
    explicit ConsultationLane(ConsultationModel& model,
                              std::size_t max_turns = kMaxConsultationTurns);

    ConsultationLane(const ConsultationLane&) = delete;
    ConsultationLane& operator=(const ConsultationLane&) = delete;

    // The host calls this when the turn is dispatched but the endpoint may be
    // busy; run() then moves Queued -> Running.
    void mark_queued();

    ConsultationPrompt build(const ResearchView& view, const ResearchCharter& charter,
                             const std::vector<EvidenceRecord>& evidence,
                             const ConsultationRequest& request) const;

    // One synchronous turn. The caller runs it on a worker thread; the token
    // cancels at any point. A failed or cancelled turn appends nothing.
    DomainResult run(const ConsultationRequest& request, const ResearchView& view,
                     const ResearchCharter& charter, const std::vector<EvidenceRecord>& evidence,
                     agent::CancellationToken& cancel);

    const std::vector<ConsultationTurn>& turns() const { return turns_; }
    ConsultationState state() const noexcept { return state_; }
    const std::string& last_error() const noexcept { return last_error_; }

private:
    DomainResult fail(ConsultationState state, std::string reason);
    DomainResult record(const ConsultationRequest& request, ConsultationAnswer answer);

    ConsultationModel& model_;
    std::size_t max_turns_;
    std::vector<ConsultationTurn> turns_;
    ConsultationState state_ = ConsultationState::Idle;
    std::string last_error_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_CONSULTATION_H
