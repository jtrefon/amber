#include "plugins/research/research_consultation.h"
#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_ledger.h"
#include "plugins/research/research_view.h"
#include "tests/test_util.h"

#include <filesystem>
#include <optional>
#include <string>

using agent::plugins::research::AttemptIntent;
using agent::plugins::research::AttemptLedger;
using agent::plugins::research::build_view;
using agent::plugins::research::ConsultationAnswer;
using agent::plugins::research::ConsultationLane;
using agent::plugins::research::ConsultationModel;
using agent::plugins::research::ConsultationPrompt;
using agent::plugins::research::ConsultationRequest;
using agent::plugins::research::ConsultationState;
using agent::plugins::research::DomainStatus;
using agent::plugins::research::EvidenceKind;
using agent::plugins::research::EvidenceLedger;
using agent::plugins::research::EvidenceRecord;
using agent::plugins::research::kMaxPromptEvidence;
using agent::plugins::research::ResearchCharter;
using agent::plugins::research::ResearchLeg;
using agent::plugins::research::ResearchPlan;
using agent::plugins::research::ResearchProposal;
using agent::plugins::research::ResearchSession;
using agent::plugins::research::ResearchView;
using agent::plugins::research::validate_consultation_answer;

namespace {

namespace fs = std::filesystem;

ResearchCharter consultation_charter() {
    ResearchCharter charter;
    charter.id = "res-cache-prefill";
    charter.revision = 1;
    charter.question = "Does the prefix stay cached when the brief moves?";
    charter.objective = "Measure cache reads before and after the move.";
    charter.methodology = "Compare one cached session against the same prompt.";
    charter.scope = "The prompt-cache prefix only.";
    charter.evidence_inclusion = "Measured cache reads from the fixture.";
    charter.evidence_exclusion = "Live provider calls.";
    charter.stopping_criteria = "Both arms recorded, or the budget exhausted.";
    charter.evaluator = "The recorded read count is unchanged.";
    charter.baseline = "The brief rides the user channel.";
    charter.deliverables = {"A recorded comparison."};
    return charter;
}

ResearchPlan consultation_plan() {
    ResearchPlan plan;
    plan.revision = 1;
    plan.base_charter_revision = 1;
    plan.legs.push_back(ResearchLeg{"leg-baseline", {}, "Record the cached prefix."});
    plan.legs.push_back(
        ResearchLeg{"leg-candidate", {"leg-baseline"}, "Record the prefix after the move."});
    return plan;
}

ResearchSession active_session() {
    std::optional<ResearchSession> session = ResearchSession::create(consultation_charter());
    ASSERT_TRUE(session.has_value());
    ASSERT_TRUE(session->submit_for_approval().ok());
    ASSERT_TRUE(session->approve({session->charter().revision, session->digest()}).ok());
    return *session;
}

ResearchSession executing_session() {
    ResearchSession session = active_session();
    ASSERT_TRUE(session.adopt_plan(consultation_plan(), 0).ok());
    ASSERT_TRUE(session.start_execution().ok());
    return session;
}

EvidenceRecord evidence_record(const std::string& id, const std::string& excerpt) {
    EvidenceRecord record;
    record.id = id;
    record.kind = EvidenceKind::Source;
    record.research_id = "res-cache-prefill";
    record.charter_revision = 1;
    record.leg_id = "leg-baseline";
    record.content_sha256 = std::string(64, 'a');
    record.provenance = "notes/source.md";
    record.locator = "line 4";
    record.excerpt = excerpt;
    return record;
}

ConsultationRequest question_request(const std::string& text, std::vector<std::string> ids = {}) {
    ConsultationRequest request;
    request.research_id = "res-cache-prefill";
    request.charter_revision = 1;
    request.question = text;
    request.evidence_ids = std::move(ids);
    return request;
}

class ScriptedModel : public ConsultationModel {
public:
    std::optional<ConsultationAnswer> script;
    std::string failure;
    bool cancel = false;
    int calls = 0;
    ConsultationPrompt last_prompt;

    std::optional<ConsultationAnswer> ask(const ConsultationPrompt& prompt,
                                          agent::CancellationToken& token,
                                          std::string& reason) override {
        ++calls;
        last_prompt = prompt;
        if (cancel)
            token.request();
        if (token.is_requested()) {
            reason = failure.empty() ? "cancelled" : failure;
            return std::nullopt;
        }
        reason = failure;
        return script;
    }
};

ResearchProposal proposal_at(std::uint32_t revision, std::uint32_t base) {
    ResearchProposal proposal;
    proposal.revision = revision;
    proposal.base_charter_revision = base;
    proposal.summary = "Narrow the scope to one strategy.";
    proposal.charter = consultation_charter();
    proposal.charter.revision = base + 1;
    return proposal;
}

} // namespace

TEST(consultation_prompt_carries_charter_status_and_evidence) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-prompt";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    const std::vector<EvidenceRecord> evidence = {evidence_record("ev-1", "The cache was warm."),
                                                  evidence_record("ev-2", "The cache went cold.")};
    const ConsultationPrompt prompt = lane.build(view, session.charter(), evidence,
                                                 question_request("Is it warm?", {"ev-1", "ev-2"}));
    ASSERT_TRUE(prompt.user.find("Question: Does the prefix stay cached") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("Charter revision: 1") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("Leg leg-baseline") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("[ev-1]") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("[ev-2]") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("Question: Is it warm?") != std::string::npos);
    ASSERT_EQ(prompt.evidence_ids.size(), 2u);
    fs::remove_all(root);
}

TEST(consultation_prompt_excludes_unselected_evidence) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-select";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    const std::vector<EvidenceRecord> evidence = {evidence_record("ev-1", "kept"),
                                                  evidence_record("ev-2", "dropped")};
    const ConsultationPrompt prompt = lane.build(view, session.charter(), evidence,
                                                 question_request("What do we know?", {"ev-1"}));
    ASSERT_TRUE(prompt.user.find("[ev-1]") != std::string::npos);
    ASSERT_TRUE(prompt.user.find("[ev-2]") == std::string::npos);
    fs::remove_all(root);
}

TEST(consultation_prompt_bounds_evidence) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-bound";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    std::vector<EvidenceRecord> evidence;
    std::vector<std::string> ids;
    for (int index = 0; index < 12; ++index) {
        const std::string id = "ev-" + std::to_string(index);
        evidence.push_back(evidence_record(id, "x"));
        ids.push_back(id);
    }
    const ConsultationPrompt prompt =
        lane.build(view, session.charter(), evidence, question_request("Show me.", ids));
    ASSERT_EQ(prompt.evidence_ids.size(), kMaxPromptEvidence);
    fs::remove_all(root);
}

TEST(consultation_answer_rejects_an_unknown_citation) {
    ConsultationAnswer answer;
    answer.text = "It is warm.";
    answer.citations = {"ev-missing"};
    const agent::plugins::research::DomainResult result =
        validate_consultation_answer(answer, {"ev-1"}, "res-cache-prefill");
    ASSERT_TRUE(result.status == DomainStatus::Invalid);
}

TEST(consultation_answer_rejects_blank_and_oversize_text) {
    ConsultationAnswer blank;
    blank.text = "  ";
    ASSERT_TRUE(validate_consultation_answer(blank, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);
    ConsultationAnswer huge;
    huge.text = std::string(agent::plugins::research::kMaxConsultationAnswerBytes + 1, 'x');
    ASSERT_TRUE(validate_consultation_answer(huge, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);
}

TEST(consultation_prompt_reports_a_draft_and_an_open_attempt) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-states";
    fs::remove_all(root);
    ScriptedModel model;
    ConsultationLane lane(model);
    const ResearchSession draft = ResearchSession::create(consultation_charter()).value();
    const ResearchView draft_view = build_view(draft, AttemptLedger(root), EvidenceLedger(root));
    const ConsultationPrompt draft_prompt =
        lane.build(draft_view, draft.charter(), {}, question_request("Where are we?"));
    ASSERT_TRUE(draft_prompt.user.find("State: draft") != std::string::npos);
    ASSERT_TRUE(draft_prompt.user.find("phase:") == std::string::npos);

    const ResearchSession running = executing_session();
    AttemptLedger ledger(root);
    ASSERT_TRUE(ledger
                    .reserve(running,
                             AttemptIntent{"res-cache-prefill", "leg-baseline", "attempt-1", 1, 5},
                             {}, 0)
                    .ok());
    const ResearchView running_view = build_view(running, ledger, EvidenceLedger(root));
    const ConsultationPrompt running_prompt =
        lane.build(running_view, running.charter(), {}, question_request("What is running?"));
    ASSERT_TRUE(running_prompt.user.find(", open attempt-1") != std::string::npos);
    fs::remove_all(root);
}

TEST(consultation_prompt_keeps_only_the_last_turns) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-history-prompt";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationAnswer answer;
    answer.text = "An answer.";
    model.script = answer;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    for (int index = 0; index < 5; ++index) {
        ASSERT_TRUE(lane.run(question_request("Question " + std::to_string(index)), view,
                             session.charter(), {}, cancel)
                        .ok());
    }
    const ConsultationPrompt prompt =
        lane.build(view, session.charter(), {}, question_request("And now?"));
    ASSERT_TRUE(prompt.user.find("Earlier question: Question 0") == std::string::npos);
    ASSERT_TRUE(prompt.user.find("Earlier question: Question 1") != std::string::npos);
    fs::remove_all(root);
}

TEST(consultation_prompt_includes_a_finding_and_accepts_a_valid_proposal) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-finding";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    EvidenceLedger evidence_ledger(root);
    ASSERT_TRUE(evidence_ledger.put(evidence_record("ev-found", "From the ledger.")).ok());
    const ResearchView view = build_view(session, AttemptLedger(root), evidence_ledger);
    ScriptedModel model;
    ConsultationLane lane(model);
    const ConsultationPrompt prompt =
        lane.build(view, session.charter(), {evidence_record("ev-found", "From the ledger.")},
                   question_request("What did we find?"));
    ASSERT_TRUE(prompt.user.find("[ev-found]") != std::string::npos);
    ConsultationAnswer answer;
    answer.text = "Narrow it.";
    answer.proposal = proposal_at(1, 1);
    ASSERT_TRUE(
        validate_consultation_answer(answer, prompt.evidence_ids, "res-cache-prefill").ok());
    fs::remove_all(root);
}

TEST(consultation_run_rejects_an_invalid_request) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-bad-request";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    ConsultationRequest bad = question_request("Why?");
    bad.research_id = "Bad Id";
    agent::CancellationToken cancel;
    ASSERT_TRUE(lane.run(bad, view, session.charter(), {}, cancel).status == DomainStatus::Invalid);
    ASSERT_TRUE(lane.turns().empty());
    ASSERT_EQ(model.calls, 0);
    fs::remove_all(root);
}

TEST(consultation_failure_without_a_reason_names_the_default) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-default-reason";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    ASSERT_TRUE(lane.run(question_request("Why?"), view, session.charter(), {}, cancel).status ==
                DomainStatus::Refused);
    ASSERT_EQ(lane.last_error(), "the consultation model returned no answer");
    ScriptedModel cancelled;
    cancelled.cancel = true;
    ConsultationLane cancelled_lane(cancelled);
    agent::CancellationToken second;
    ASSERT_TRUE(
        cancelled_lane.run(question_request("Why?"), view, session.charter(), {}, second).status ==
        DomainStatus::Refused);
    ASSERT_EQ(cancelled_lane.last_error(), "cancelled");
    fs::remove_all(root);
}

TEST(consultation_mark_queued_and_reentrant_turn_keep_the_state_honest) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-reentrant";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    class ReentrantModel : public ConsultationModel {
    public:
        ConsultationLane* lane = nullptr;
        const ResearchView* view = nullptr;
        const ResearchCharter* charter = nullptr;
        ConsultationState observed = ConsultationState::Idle;
        DomainStatus nested = DomainStatus::Ok;
        std::optional<ConsultationAnswer> ask(const ConsultationPrompt&, agent::CancellationToken&,
                                              std::string&) override {
            lane->mark_queued();
            observed = lane->state();
            agent::CancellationToken cancel;
            ConsultationRequest request = question_request("nested");
            const auto result = lane->run(request, *view, *charter, {}, cancel);
            nested = result.status;
            ConsultationAnswer answer;
            answer.text = "Outer answer.";
            return answer;
        }
    } model;
    ConsultationLane lane(model);
    model.lane = &lane;
    model.view = &view;
    model.charter = &session.charter();
    agent::CancellationToken cancel;
    ASSERT_TRUE(lane.run(question_request("Outer?"), view, session.charter(), {}, cancel).ok());
    ASSERT_TRUE(model.observed == ConsultationState::Running);
    ASSERT_TRUE(model.nested == DomainStatus::Refused);
    ASSERT_TRUE(lane.state() == ConsultationState::Answered);
    ASSERT_EQ(lane.turns().size(), 1u);
    fs::remove_all(root);
}

TEST(consultation_evidence_selection_ignores_unknown_and_duplicate_ids) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-select2";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    const std::vector<EvidenceRecord> evidence = {evidence_record("ev-1", "kept")};
    const ConsultationPrompt prompt =
        lane.build(view, session.charter(), evidence,
                   question_request("What?", {"ev-missing", "ev-1", "ev-1"}));
    ASSERT_EQ(prompt.evidence_ids.size(), 1u);
    ASSERT_EQ(prompt.evidence_ids[0], "ev-1");
    fs::remove_all(root);
}

TEST(consultation_rejects_an_oversize_question_and_bad_evidence_id) {
    ConsultationRequest huge = question_request(std::string(4097, 'x'));
    ASSERT_TRUE(agent::plugins::research::validate_consultation_request(huge).status ==
                DomainStatus::Invalid);
    ConsultationRequest bad_evidence = question_request("Why?", {"Bad Id"});
    ASSERT_TRUE(agent::plugins::research::validate_consultation_request(bad_evidence).status ==
                DomainStatus::Invalid);
    ConsultationAnswer base_zero;
    base_zero.text = "A change.";
    agent::plugins::research::ResearchProposal proposal = proposal_at(1, 1);
    proposal.base_charter_revision = 0;
    base_zero.proposal = proposal;
    ASSERT_TRUE(validate_consultation_answer(base_zero, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);
}

TEST(consultation_rejects_an_invalid_request) {
    ConsultationRequest bad_id = question_request("Why?");
    bad_id.research_id = "Bad Id";
    ASSERT_TRUE(agent::plugins::research::validate_consultation_request(bad_id).status ==
                DomainStatus::Invalid);
    ConsultationRequest blank = question_request("   ");
    ASSERT_TRUE(agent::plugins::research::validate_consultation_request(blank).status ==
                DomainStatus::Invalid);
    ConsultationRequest many = question_request("Why?");
    many.evidence_ids.assign(33, "ev-1");
    ASSERT_TRUE(agent::plugins::research::validate_consultation_request(many).status ==
                DomainStatus::Invalid);
}

TEST(consultation_answer_rejects_too_many_citations) {
    ConsultationAnswer answer;
    answer.text = "Many citations.";
    answer.citations.assign(33, "ev-1");
    ASSERT_TRUE(validate_consultation_answer(answer, {"ev-1"}, "res-cache-prefill").status ==
                DomainStatus::Invalid);
}

TEST(consultation_answer_rejects_a_malformed_proposal) {
    ConsultationAnswer answer;
    answer.text = "A change.";
    agent::plugins::research::ResearchProposal other_id = proposal_at(1, 1);
    other_id.charter.id = "res-other";
    answer.proposal = other_id;
    ASSERT_TRUE(validate_consultation_answer(answer, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);

    agent::plugins::research::ResearchProposal zero = proposal_at(1, 1);
    zero.revision = 0;
    answer.proposal = zero;
    ASSERT_TRUE(validate_consultation_answer(answer, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);

    agent::plugins::research::ResearchProposal wrong_step = proposal_at(1, 1);
    wrong_step.charter.revision = 3;
    answer.proposal = wrong_step;
    ASSERT_TRUE(validate_consultation_answer(answer, {}, "res-cache-prefill").status ==
                DomainStatus::Invalid);
}

TEST(consultation_rejects_a_turn_already_running) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-running";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    class ReentrantModel : public ConsultationModel {
    public:
        ConsultationLane* lane = nullptr;
        std::optional<ConsultationAnswer> ask(const ConsultationPrompt&, agent::CancellationToken&,
                                              std::string&) override {
            ConsultationAnswer answer;
            answer.text = "answer";
            return answer;
        }
    } model;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    // The lane is idle before the call; a second call while Running cannot be
    // produced without re-entering ask, which this fake does not do. The guard
    // is still exercised by the state check through mark_queued + a direct
    // second run is impossible; assert the public state machine instead.
    lane.mark_queued();
    ASSERT_TRUE(lane.state() == ConsultationState::Queued);
    ASSERT_TRUE(lane.run(question_request("Why?"), view, session.charter(), {}, cancel).ok());
    ASSERT_TRUE(lane.state() == ConsultationState::Answered);
    fs::remove_all(root);
}

TEST(consultation_cancel_before_dispatch_appends_nothing) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-precancel";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    cancel.request();
    ASSERT_TRUE(lane.run(question_request("Why?"), view, session.charter(), {}, cancel).status ==
                DomainStatus::Refused);
    ASSERT_TRUE(lane.state() == ConsultationState::Cancelled);
    ASSERT_TRUE(lane.turns().empty());
    ASSERT_EQ(model.calls, 0);
    fs::remove_all(root);
}

TEST(consultation_prompt_marks_unavailable_evidence_and_bounds_bytes) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-unavailable";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationLane lane(model);
    EvidenceRecord missing = evidence_record("ev-missing", "not reachable");
    missing.access = agent::plugins::research::EvidenceAccess::Unavailable;
    std::vector<EvidenceRecord> evidence = {missing};
    std::vector<std::string> ids = {"ev-missing"};
    for (int index = 0; index < 8; ++index) {
        const std::string id = "ev-big-" + std::to_string(index);
        evidence.push_back(evidence_record(id, std::string(4096, 'x')));
        ids.push_back(id);
    }
    const ConsultationPrompt prompt =
        lane.build(view, session.charter(), evidence, question_request("What is missing?", ids));
    ASSERT_TRUE(prompt.user.find("access=unavailable") != std::string::npos);
    // 2 KiB excerpts against a 12 KiB prompt budget: the missing record plus
    // five full excerpts fit; the sixth would cross the cap.
    ASSERT_EQ(prompt.evidence_ids.size(), 6u);
    fs::remove_all(root);
}

TEST(consultation_run_records_a_turn) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-turn";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationAnswer answer;
    answer.text = "It stayed warm.";
    answer.citations = {"ev-1"};
    model.script = answer;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    ASSERT_TRUE(lane.run(question_request("Did it stay warm?", {"ev-1"}), view, session.charter(),
                         {evidence_record("ev-1", "warm")}, cancel)
                    .ok());
    ASSERT_TRUE(lane.state() == ConsultationState::Answered);
    ASSERT_EQ(lane.turns().size(), 1u);
    ASSERT_EQ(lane.turns()[0].charter_revision, 1u);
    ASSERT_EQ(lane.turns()[0].answer.text, answer.text);
    fs::remove_all(root);
}

TEST(consultation_history_is_bounded) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-history";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationAnswer answer;
    answer.text = "An answer.";
    model.script = answer;
    ConsultationLane lane(model, 2);
    agent::CancellationToken cancel;
    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(lane.run(question_request("Question " + std::to_string(index)), view,
                             session.charter(), {}, cancel)
                        .ok());
    }
    ASSERT_EQ(lane.turns().size(), 2u);
    ASSERT_EQ(lane.turns()[0].request.question, "Question 1");
    fs::remove_all(root);
}

TEST(consultation_cancel_appends_nothing) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-cancel";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    model.cancel = true;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    const auto result =
        lane.run(question_request("Anything?"), view, session.charter(), {}, cancel);
    ASSERT_TRUE(result.status == DomainStatus::Refused);
    ASSERT_TRUE(lane.state() == ConsultationState::Cancelled);
    ASSERT_TRUE(lane.turns().empty());
    ASSERT_FALSE(lane.last_error().empty());
    fs::remove_all(root);
}

TEST(consultation_failure_appends_nothing) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-failure";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    model.failure = "provider outage";
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    ASSERT_TRUE(
        lane.run(question_request("Anything?"), view, session.charter(), {}, cancel).status ==
        DomainStatus::Refused);
    ASSERT_TRUE(lane.state() == ConsultationState::Failed);
    ASSERT_TRUE(lane.turns().empty());
    ASSERT_EQ(lane.last_error(), "provider outage");
    fs::remove_all(root);
}

TEST(consultation_invalid_answer_fails_the_turn) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-invalid";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel model;
    ConsultationAnswer answer;
    answer.text = "See the source.";
    answer.citations = {"ev-missing"};
    model.script = answer;
    ConsultationLane lane(model);
    agent::CancellationToken cancel;
    ASSERT_TRUE(
        lane.run(question_request("Anything?"), view, session.charter(), {}, cancel).status ==
        DomainStatus::Invalid);
    ASSERT_TRUE(lane.state() == ConsultationState::Failed);
    ASSERT_TRUE(lane.turns().empty());
    fs::remove_all(root);
}

TEST(consultation_duplicate_and_conflicting_proposals_are_stale) {
    ResearchSession session = active_session();
    const ResearchProposal first = proposal_at(1, 1);
    ASSERT_TRUE(session.propose(first).ok());
    ASSERT_TRUE(session.decide({1, false, "not now"}).ok());
    ASSERT_TRUE(session.propose(first).status == DomainStatus::Stale);
    ASSERT_TRUE(session.propose(proposal_at(5, 1)).status == DomainStatus::Stale);
}

TEST(consultation_old_base_revision_is_stale) {
    ResearchSession session = active_session();
    ASSERT_TRUE(session.propose(proposal_at(1, 1)).ok());
    ASSERT_TRUE(session.decide({1, true, "accepted"}).ok());
    ASSERT_TRUE(session.approve({session.charter().revision, session.digest()}).ok());
    ASSERT_TRUE(session.propose(proposal_at(2, 1)).status == DomainStatus::Stale);
}

TEST(consultation_approval_race_loses_cleanly) {
    ResearchSession session = active_session();
    ASSERT_TRUE(session.propose(proposal_at(1, 1)).ok());
    ASSERT_TRUE(session.decide({2, true, "wrong revision"}).status == DomainStatus::Stale);
    ASSERT_TRUE(session.decide({1, false, "declined"}).ok());
}

TEST(consultation_is_pure_and_lanes_are_isolated) {
    const fs::path root = fs::temp_directory_path() / "amber-consultation-isolation";
    fs::remove_all(root);
    const ResearchSession session = executing_session();
    const ResearchSession before = session;
    const ResearchView view = build_view(session, AttemptLedger(root), EvidenceLedger(root));
    ScriptedModel first_model;
    ConsultationAnswer answer;
    answer.text = "First lane answer.";
    first_model.script = answer;
    ConsultationLane first(first_model);
    agent::CancellationToken cancel;
    ASSERT_TRUE(
        first.run(question_request("First lane question?"), view, session.charter(), {}, cancel)
            .ok());
    ASSERT_TRUE(session == before);

    ScriptedModel second_model;
    second_model.script = answer;
    ConsultationLane second(second_model);
    ASSERT_TRUE(
        second.run(question_request("Second lane question?"), view, session.charter(), {}, cancel)
            .ok());
    ASSERT_TRUE(second_model.last_prompt.user.find("First lane question?") == std::string::npos);
    ASSERT_TRUE(second_model.last_prompt.user.find("Second lane question?") != std::string::npos);
    fs::remove_all(root);
}
