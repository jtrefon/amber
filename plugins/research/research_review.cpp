#include "plugins/research/research_service.h"
#include "plugins/research/research_empirical.h"
#include "agent/sha256.h"

#include <nlohmann/json.hpp>

namespace agent::plugins::research {
namespace {
using Json = nlohmann::json;

void observation_gaps(ResearchReview& review, const ObservationReport& report) {
    for (const auto& id : report.unavailable)
        review.gaps.push_back(id + " unavailable");
    for (const auto& id : report.unresolved)
        review.gaps.push_back(id + " matches neither statement");
    for (const auto& id : report.duplicates)
        review.gaps.push_back(id + " duplicates earlier content");
    if (report.independent_publishers < 2)
        review.gaps.emplace_back("Fewer than two distinct publishers with unique documents.");
}

ResearchReview observations(const ObservationReport& report, bool executing) {
    ResearchReview review;
    review.evidence_complete = !executing;
    review.uncertainty =
        "Exact line matches only. Publisher attribution does not prove independence.";
    review.counterevidence = report.contradicting;
    observation_gaps(review, report);
    review.alternatives = {"Check whether sources cover different dates or populations.",
                           "Check whether publishers rely on the same underlying report."};
    if (executing) {
        review.action = ReviewAction::Continue;
        review.reason = "Check the next approved source for support and counterevidence.";
    } else if (report.conflict) {
        review.action = ReviewAction::Pivot;
        review.reason = "Both statements occur. Narrow the question or distinguish the conditions.";
    } else if (report.incomplete) {
        review.action = ReviewAction::Replan;
        review.reason = "Evidence is insufficient. Propose a revised set of independent sources.";
    } else {
        review.action = ReviewAction::Conclude;
        review.reason = report.assessment == ObservationAssessment::Supported
                            ? "The reviewed sources support the specified statement."
                            : "The reviewed sources contradict the specified statement.";
    }
    return review;
}

std::string cite(const ResearchReview& review) {
    std::string text = review.reason + " " + review.uncertainty;
    for (const auto& gap : review.gaps)
        text += " " + gap + ".";
    for (const auto& id : review.evidence)
        text += " [" + id + "]";
    return text;
}

std::optional<ResearchReview> assess(const ResearchService& service,
                                     const std::filesystem::path& root,
                                     const ResearchSession& session) {
    const auto& charter = session.charter();
    if (charter.evaluator == "observation-v1") {
        const auto report = service.observation_report(charter.id);
        if (!report)
            return std::nullopt;
        return observations(*report, session.phase() == ResearchPhase::Execute);
    }
    return ThresholdExperiment::assess(root, session);
}

std::optional<ResearchReview> evaluate(const ResearchService& service,
                                       const std::filesystem::path& root,
                                       const ResearchSession& session) {
    const auto phase = session.phase();
    if ((phase != ResearchPhase::Execute && phase != ResearchPhase::Review) || !session.approval())
        return std::nullopt;
    auto review = assess(service, root, session);
    if (!review)
        return std::nullopt;
    const auto& charter = session.charter();
    AttemptLedger ledger(root);
    const auto scan = ledger.scan(charter.id);
    Json binding =
        Json::array({charter_binding_sha256(charter), *phase, session.decisions().size()});
    for (const auto& row : scan.records) {
        if (row.charter_revision != charter.revision)
            continue;
        review->evidence.push_back(row.attempt_id);
        binding.push_back({row.attempt_id, row.summary, row.outcome});
    }
    if (review->action != ReviewAction::Conclude && !ledger.time_available(session)) {
        review->action = ReviewAction::Stop;
        review->reason =
            "The study clock is unavailable or exhausted. No further work is authorized.";
    }
    binding.push_back(review->action);
    review->token = agent::sha256_hex(binding.dump());
    return review;
}

ResearchProposal followup(const ResearchSession& session, const ResearchReview& review,
                          ResearchCharter charter) {
    ResearchProposal proposal;
    proposal.revision = static_cast<std::uint32_t>(session.decisions().size() + 1);
    proposal.base_charter_revision = session.charter().revision;
    proposal.summary = cite(review);
    proposal.charter = std::move(charter);
    proposal.impact =
        "Reacquire the revised sources under fresh approval. Earlier evidence remains historical.";
    proposal.alternatives = review.alternatives;
    if (!review.gaps.empty()) {
        std::string gaps = "Gaps";
        for (const auto& gap : review.gaps)
            gaps += ". " + gap;
        proposal.objections.push_back(gaps);
    }
    if (!review.counterevidence.empty()) {
        std::string contrary = "Counterevidence";
        for (const auto& id : review.counterevidence)
            contrary += " [" + id + "]";
        proposal.objections.push_back(contrary);
    }
    return proposal;
}
} // namespace

std::optional<ResearchReview> ResearchService::review(std::string_view id) const {
    const auto stored = load(id);
    if (!stored.session)
        return std::nullopt;
    return evaluate(*this, root_, *stored.session);
}

DomainResult ResearchService::act(std::string_view id, const std::string& token,
                                  const ObservationAccess& access) {
    const auto stored = load(id);
    if (!stored.session)
        return stored.result;
    const auto& session = *stored.session;
    const auto current = evaluate(*this, root_, session);
    if (!current || current->token != token)
        return DomainResult::stale("review no longer matches the study");
    if (current->action == ReviewAction::Continue)
        return session.charter().evaluator == "observation-v1" ? advance_observation(id, access)
                                                               : advance_empirical(id);
    if (current->action == ReviewAction::Replan || current->action == ReviewAction::Pivot)
        return DomainResult::refused(
            "a revised charter requires an explicit proposal and approval");
    return mutate(id, [&](ResearchSession& active) {
        if (!(session == active))
            return DomainResult::stale("study changed before review confirmation");
        if (current->action == ReviewAction::Stop)
            return active.cancel(cite(*current));
        return active.complete(cite(*current));
    });
}

DomainResult ResearchService::propose_followup(std::string_view id, const std::string& token,
                                               const ObservationStudy& study) {
    auto charter = study.charter(std::string(id));
    if (!charter)
        return DomainResult::invalid("invalid follow-up study");
    return mutate(id, [&](ResearchSession& session) {
        auto current = evaluate(*this, root_, session);
        if (!current || current->token != token)
            return DomainResult::stale("review no longer matches the study");
        if (current->action != ReviewAction::Replan && current->action != ReviewAction::Pivot)
            return DomainResult::refused("the review does not request a new charter");
        const auto& old = session.charter();
        if (current->action == ReviewAction::Replan && charter->question != old.question)
            return DomainResult::refused("a replan must retain the question");
        charter->revision = old.revision;
        if (*charter == old)
            return DomainResult::refused("the proposed study has not changed");
        ++charter->revision;
        return session.propose(followup(session, *current, *charter));
    });
}
} // namespace agent::plugins::research
