#include "plugins/research/research_service.h"

#include "plugins/research/research_files.h"

#include <system_error>
#include <utility>

namespace agent::plugins::research {
namespace {

constexpr const char* kStateNames[] = {"draft",          "awaiting charter approval",
                                       "active",         "awaiting decision",
                                       "paused",         "interrupted",
                                       "completed",      "failed",
                                       "cancelled"};

std::string state_name(ResearchState state) {
    return kStateNames[static_cast<std::size_t>(state)];
}

} // namespace

ResearchService::ResearchService(std::filesystem::path root)
    : root_(std::move(root)), store_(root_) {}

DomainResult ResearchService::start(ResearchCharter charter) {
    DomainResult valid = validate_charter(charter);
    if (!valid.ok())
        return valid;
    std::optional<ResearchSession> session = ResearchSession::create(std::move(charter));
    if (!session.has_value())
        return DomainResult::invalid("the charter was refused");
    DomainResult submitted = session->submit_for_approval();
    if (!submitted.ok())
        return submitted;
    return store_.save(*session);
}

DomainResult ResearchService::mutate(std::string_view id,
                                     const std::function<DomainResult(ResearchSession&)>& op) {
    StoredResearch stored = store_.load(id);
    if (!stored.result.ok())
        return stored.result;
    DomainResult applied = op(*stored.session);
    if (!applied.ok())
        return applied;
    return store_.save(*stored.session);
}

DomainResult ResearchService::approve(std::string_view id, CharterApproval approval) {
    return mutate(id, [approval](ResearchSession& session) { return session.approve(approval); });
}

DomainResult ResearchService::adopt_plan(std::string_view id, ResearchPlan plan,
                                         std::uint32_t expected_revision) {
    return mutate(id, [plan, expected_revision](ResearchSession& session) {
        return session.adopt_plan(plan, expected_revision);
    });
}

DomainResult ResearchService::start_execution(std::string_view id) {
    return mutate(id, [](ResearchSession& session) { return session.start_execution(); });
}

DomainResult ResearchService::propose(std::string_view id, ResearchProposal proposal) {
    return mutate(id, [proposal](ResearchSession& session) { return session.propose(proposal); });
}

DomainResult ResearchService::decide(std::string_view id, ResearchDecision decision) {
    return mutate(id, [decision](ResearchSession& session) { return session.decide(decision); });
}

DomainResult ResearchService::pause(std::string_view id) {
    return mutate(id, [](ResearchSession& session) { return session.pause(); });
}

DomainResult ResearchService::resume(std::string_view id) {
    return mutate(id, [](ResearchSession& session) { return session.resume(); });
}

DomainResult ResearchService::cancel(std::string_view id, std::string reason) {
    return mutate(id, [reason](ResearchSession& session) { return session.cancel(reason); });
}

StoredResearch ResearchService::load(std::string_view id) const { return store_.load(id); }

ResearchView ResearchService::view(const ResearchSession& session, std::size_t finding_limit) const {
    return build_view(session, AttemptLedger(root_), EvidenceLedger(root_), finding_limit);
}

std::string ResearchService::status_text(const ResearchSession& session) const {
    const ResearchStatus status = session.status();
    std::string out = "research " + status.id + ": " + state_name(status.state) + ", charter rev " +
                      std::to_string(status.charter_revision) + " (" + status.charter_digest +
                      ")\n";
    out += "legs " + std::to_string(status.legs.size()) + ", decisions " +
           std::to_string(status.decision_count);
    if (status.proposal_revision.has_value())
        out += ", proposal rev " + std::to_string(*status.proposal_revision);
    out += "\n";
    for (const std::string& leg : status.legs)
        out += "leg " + leg + "\n";
    return out;
}

DomainResult ResearchService::export_session(std::string_view id,
                                             const std::filesystem::path& dir) const {
    StoredResearch stored = store_.load(id);
    if (!stored.result.ok())
        return stored.result;
    std::error_code ignored;
    if (!std::filesystem::is_directory(dir, ignored))
        return DomainResult::invalid("the export directory does not exist");
    const std::string research_id = stored.session->charter().id;
    const std::string bibliography = EvidenceLedger(root_).bibliography(research_id);
    if (!commit_exclusive(dir / (research_id + "-bibliography.md"), bibliography))
        return DomainResult::refused("the bibliography export already exists");
    if (!commit_exclusive(dir / (research_id + "-status.txt"), status_text(*stored.session)))
        return DomainResult::refused("the status export already exists");
    return DomainResult::accepted();
}

} // namespace agent::plugins::research
