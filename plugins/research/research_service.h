#ifndef AGENT_PLUGINS_RESEARCH_SERVICE_H
#define AGENT_PLUGINS_RESEARCH_SERVICE_H

// The host-neutral facade over one research session's durable files. Every
// command is load -> one domain operation -> save, so a half-applied command
// never reaches disk and a second writer is stopped by the store's lock. Reads
// build the view from the same snapshot and ledgers. No host, no model, no UI.

#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"
#include "plugins/research/research_ledger.h"
#include "plugins/research/research_observation.h"
#include "plugins/research/research_review.h"
#include "plugins/research/research_store.h"
#include "plugins/research/research_view.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace agent::plugins::research {

inline constexpr const char* kServiceRootName = "research";

class ResearchService {
public:
    explicit ResearchService(std::filesystem::path root);

    // Creates the session, submits the charter for approval and persists it.
    DomainResult start(ResearchCharter charter);
    DomainResult approve(std::string_view id, const CharterApproval& approval);
    DomainResult propose(std::string_view id, const ResearchProposal& proposal);
    DomainResult decide(std::string_view id, const ResearchDecision& decision);
    DomainResult adopt_plan(std::string_view id, const ResearchPlan& plan,
                            std::uint32_t expected_revision);
    DomainResult start_execution(std::string_view id);
    // Advance one approved fixture stage or recover a pending review transition.
    DomainResult advance_empirical(std::string_view id);
    DomainResult advance_observation(std::string_view id, const ObservationAccess& access);
    std::optional<ObservationReport> observation_report(std::string_view id) const;
    std::optional<ResearchReview> review(std::string_view id) const;
    DomainResult act(std::string_view id, const std::string& token,
                     const ObservationAccess& access);
    DomainResult propose_followup(std::string_view id, const std::string& token,
                                  const ObservationStudy& study);
    DomainResult pause(std::string_view id);
    DomainResult resume(std::string_view id);
    DomainResult cancel(std::string_view id, const std::string& reason);

    StoredResearch load(std::string_view id) const;
    ResearchView view(const ResearchSession& session,
                      std::size_t finding_limit = kDefaultFindingLimit) const;
    std::string status_text(const ResearchSession& session) const;

    // Writes the bibliography and status beside the session; an existing file
    // is never overwritten.
    DomainResult export_session(std::string_view id, const std::filesystem::path& dir) const;

private:
    DomainResult mutate(std::string_view id,
                        const std::function<DomainResult(ResearchSession&)>& op);

    std::filesystem::path root_;
    ResearchStore store_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_SERVICE_H
