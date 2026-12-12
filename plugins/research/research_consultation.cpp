#include "plugins/research/research_consultation.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <sstream>
#include <utility>

namespace agent::plugins::research {
namespace {

bool blank(std::string_view text) {
    return std::all_of(text.begin(), text.end(),
                       [](unsigned char c) { return std::isspace(c) != 0; });
}

std::string clipped(std::string text, std::size_t max_bytes) {
    if (text.size() <= max_bytes)
        return text;
    text.resize(max_bytes);
    text += "...";
    return text;
}

const char* state_name(ResearchState state) {
    switch (state) {
    case ResearchState::Draft:
        return "draft";
    case ResearchState::AwaitingCharterApproval:
        return "awaiting charter approval";
    case ResearchState::Active:
        return "active";
    case ResearchState::AwaitingDecision:
        return "awaiting decision";
    case ResearchState::Paused:
        return "paused";
    case ResearchState::Interrupted:
        return "interrupted";
    case ResearchState::Completed:
        return "completed";
    case ResearchState::Failed:
        return "failed";
    case ResearchState::Cancelled:
        return "cancelled";
    }
    return "unknown";
}

const char* leg_state_name(LegState state) {
    switch (state) {
    case LegState::Pending:
        return "pending";
    case LegState::Ready:
        return "ready";
    case LegState::Running:
        return "running";
    case LegState::Succeeded:
        return "succeeded";
    case LegState::Failed:
        return "failed";
    case LegState::Blocked:
        return "blocked";
    }
    return "unknown";
}

void append_charter(std::ostringstream& out, const ResearchCharter& charter) {
    out << "Question: " << charter.question << "\n";
    out << "Objective: " << charter.objective << "\n";
    out << "Methodology: " << charter.methodology << "\n";
    out << "Scope: " << charter.scope << "\n";
    out << "Evaluator: " << charter.evaluator << "\n";
    out << "Baseline: " << charter.baseline << "\n";
    for (const std::string& deliverable : charter.deliverables)
        out << "Deliverable: " << deliverable << "\n";
}

void append_view(std::ostringstream& out, const ResearchView& view) {
    out << "Research: " << view.status.id << "\n";
    out << "State: " << state_name(view.status.state);
    if (view.status.phase.has_value())
        out << ", phase: " << static_cast<int>(*view.status.phase);
    out << "\nCharter revision: " << view.status.charter_revision << " ("
        << view.status.charter_digest << ")\n";
    out << "Budget: " << view.budget.reserved_tokens << "/" << view.budget.token_budget
        << " tokens reserved; storage " << view.budget.storage_budget << " bytes\n";
    out << "Decisions: " << view.status.decision_count << "\n";
    for (const LegView& leg : view.legs) {
        out << "Leg " << leg.id << ": " << leg_state_name(leg.state) << ", attempts "
            << leg.attempts;
        if (!leg.open_attempt_id.empty())
            out << ", open " << leg.open_attempt_id;
        for (const std::string& dependency : leg.depends_on)
            out << ", needs " << dependency;
        out << "\n";
    }
}

void append_history(std::ostringstream& out, const std::vector<ConsultationTurn>& turns) {
    const std::size_t first = turns.size() > kMaxPromptTurns ? turns.size() - kMaxPromptTurns : 0;
    for (std::size_t index = first; index < turns.size(); ++index) {
        out << "Earlier question: " << clipped(turns[index].request.question, kMaxPromptTurnBytes)
            << "\n";
        out << "Earlier answer: " << clipped(turns[index].answer.text, kMaxPromptTurnBytes) << "\n";
    }
}

std::vector<const EvidenceRecord*> select_evidence(const std::vector<EvidenceRecord>& evidence,
                                                   const std::vector<std::string>& preferred,
                                                   const ResearchView& view) {
    std::map<std::string, const EvidenceRecord*> by_id;
    for (const EvidenceRecord& record : evidence)
        by_id[record.id] = &record;
    std::vector<const EvidenceRecord*> selected;
    const auto add = [&](const std::string& id) {
        const auto found = by_id.find(id);
        if (found == by_id.end())
            return;
        const bool seen =
            std::find(selected.begin(), selected.end(), found->second) != selected.end();
        if (seen || selected.size() >= kMaxPromptEvidence)
            return;
        selected.push_back(found->second);
    };
    for (const std::string& id : preferred)
        add(id);
    for (const FindingView& finding : view.findings)
        add(finding.id);
    return selected;
}

void append_evidence(std::ostringstream& out, const std::vector<const EvidenceRecord*>& selected,
                     std::vector<std::string>& ids) {
    std::size_t used = 0;
    for (const EvidenceRecord* record : selected) {
        const std::string excerpt = clipped(record->excerpt, 2048);
        if (used + excerpt.size() > kMaxPromptEvidenceBytes)
            break;
        used += excerpt.size();
        const char* access =
            record->access == EvidenceAccess::Available ? "available" : "unavailable";
        out << "[" << record->id << "] leg=" << record->leg_id << " access=" << access << "\n"
            << excerpt << "\n";
        ids.push_back(record->id);
    }
}

} // namespace

DomainResult validate_consultation_request(const ConsultationRequest& request) {
    if (!validate_research_id(request.research_id).ok())
        return DomainResult::invalid("consultation research id is not canonical");
    if (blank(request.question) || request.question.size() > kMaxConsultationQuestionBytes)
        return DomainResult::invalid("consultation question is empty or exceeds 4096 bytes");
    if (request.evidence_ids.size() > kMaxConsultationCitations)
        return DomainResult::invalid("consultation carries too many evidence ids");
    for (const std::string& id : request.evidence_ids) {
        if (!validate_research_id(id).ok())
            return DomainResult::invalid("consultation evidence id is not canonical");
    }
    return DomainResult::accepted();
}

DomainResult validate_consultation_answer(const ConsultationAnswer& answer,
                                          const std::vector<std::string>& evidence_ids,
                                          std::string_view research_id) {
    if (blank(answer.text) || answer.text.size() > kMaxConsultationAnswerBytes)
        return DomainResult::invalid("consultation answer is empty or exceeds 8192 bytes");
    if (answer.citations.size() > kMaxConsultationCitations)
        return DomainResult::invalid("consultation answer has too many citations");
    for (const std::string& id : answer.citations) {
        if (std::find(evidence_ids.begin(), evidence_ids.end(), id) == evidence_ids.end())
            return DomainResult::invalid("consultation cites evidence outside the prompt");
    }
    if (!answer.proposal.has_value())
        return DomainResult::accepted();
    const ResearchProposal& proposal = *answer.proposal;
    if (proposal.charter.id != research_id)
        return DomainResult::invalid("a consultation proposal cannot change the research id");
    if (proposal.revision == 0 || proposal.base_charter_revision == 0)
        return DomainResult::invalid("a consultation proposal needs revisions");
    if (proposal.charter.revision != proposal.base_charter_revision + 1)
        return DomainResult::invalid("a consultation proposal must advance the charter by one");
    return validate_charter(proposal.charter);
}

ConsultationLane::ConsultationLane(ConsultationModel& model, std::size_t max_turns)
    : model_(model), max_turns_(max_turns) {}

void ConsultationLane::mark_queued() {
    if (state_ != ConsultationState::Running)
        state_ = ConsultationState::Queued;
}

ConsultationPrompt ConsultationLane::build(const ResearchView& view, const ResearchCharter& charter,
                                           const std::vector<EvidenceRecord>& evidence,
                                           const ConsultationRequest& request) const {
    ConsultationPrompt prompt;
    prompt.system =
        "You are an advisory research consultant. You cannot run tools, change state, or claim "
        "that anything was applied. Answer from the charter, the status snapshot and the evidence "
        "excerpts, and cite evidence by its id. If and only if the charter itself must change, "
        "return a complete proposal whose base is the current charter revision; the user must "
        "approve it explicitly.";
    std::ostringstream out;
    append_charter(out, charter);
    append_view(out, view);
    append_history(out, turns_);
    const std::vector<const EvidenceRecord*> selected =
        select_evidence(evidence, request.evidence_ids, view);
    out << "Evidence:\n";
    append_evidence(out, selected, prompt.evidence_ids);
    out << "\nQuestion: " << request.question << "\n";
    prompt.user = out.str();
    return prompt;
}

DomainResult ConsultationLane::run(const ConsultationRequest& request, const ResearchView& view,
                                   const ResearchCharter& charter,
                                   const std::vector<EvidenceRecord>& evidence,
                                   agent::CancellationToken& cancel) {
    last_error_.clear();
    if (state_ == ConsultationState::Running)
        return DomainResult::refused("a consultation turn is already running");
    DomainResult valid = validate_consultation_request(request);
    if (!valid.ok())
        return valid;
    state_ = ConsultationState::Queued;
    if (cancel.is_requested()) {
        state_ = ConsultationState::Cancelled;
        last_error_ = "consultation was cancelled";
        return DomainResult::refused(last_error_);
    }
    const ConsultationPrompt prompt = build(view, charter, evidence, request);
    state_ = ConsultationState::Running;
    std::string reason;
    std::optional<ConsultationAnswer> reply = model_.ask(prompt, cancel, reason);
    if (!reply.has_value()) {
        if (cancel.is_requested())
            return fail(ConsultationState::Cancelled,
                        reason.empty() ? "consultation was cancelled" : reason);
        return fail(ConsultationState::Failed,
                    reason.empty() ? "the consultation model returned no answer" : reason);
    }
    DomainResult checked =
        validate_consultation_answer(*reply, prompt.evidence_ids, request.research_id);
    if (!checked.ok()) {
        state_ = ConsultationState::Failed;
        last_error_ = checked.reason;
        return checked;
    }
    return record(request, std::move(*reply));
}

DomainResult ConsultationLane::fail(ConsultationState state, std::string reason) {
    state_ = state;
    last_error_ = std::move(reason);
    return DomainResult::refused(last_error_);
}

DomainResult ConsultationLane::record(const ConsultationRequest& request,
                                      ConsultationAnswer answer) {
    ConsultationTurn turn;
    turn.request = request;
    turn.answer = std::move(answer);
    turn.charter_revision = request.charter_revision;
    if (turns_.size() >= max_turns_)
        turns_.erase(turns_.begin());
    turns_.push_back(std::move(turn));
    state_ = ConsultationState::Answered;
    return DomainResult::accepted();
}

} // namespace agent::plugins::research
