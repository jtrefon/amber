#ifndef AGENT_PLUGINS_RESEARCH_COMMANDS_H
#define AGENT_PLUGINS_RESEARCH_COMMANDS_H

// The text surface behind /research. Each handler is one command leaf: it
// parses its own argument, performs exactly one service operation and returns
// the text the host prints. No UI, no model, no clock. The plugin binds these
// to CommandSpec handlers; tests call them directly.

#include "plugins/research/research_host.h"
#include "plugins/research/research_service.h"

#include <optional>
#include <string_view>

#include <string>

namespace agent::plugins::research {

// Host-facing file adapters. Both validate the parsed document before it is
// used, and neither invents a value the file did not carry.
DomainResult parse_charter_json(std::string_view bytes, ResearchCharter& charter);
DomainResult parse_plan_json(std::string_view bytes, ResearchPlan& plan);
DomainResult parse_proposal_json(std::string_view bytes, ResearchProposal& proposal);
std::optional<std::string> read_bounded_file(const std::string& path, std::size_t cap);

class ResearchCommands {
public:
    explicit ResearchCommands(ResearchService& service, ResearchHostEngine* host = nullptr);

    std::string status(const std::string& arg);
    std::string legs(const std::string& arg);
    std::string inspect(const std::string& arg);
    std::string start(const std::string& arg);
    std::string approve(const std::string& arg);
    std::string plan(const std::string& arg);
    std::string propose(const std::string& arg);
    std::string decide(const std::string& arg);
    std::string run(const std::string& arg);
    std::string pause(const std::string& arg);
    std::string resume(const std::string& arg);
    std::string cancel(const std::string& arg);
    std::string export_session(const std::string& arg);
    std::string launch(const std::string& arg, agent::HostAdmissionPort* port,
                       const HostLaunchContext& context);
    std::string reconcile(const std::string& arg, agent::HostAdmissionPort* port);

    // The session the panel and status segment describe: the one the last
    // command opened, or the id persisted as current.
    const std::string& current_id() const noexcept { return current_; }
    ResearchView current_view(std::size_t finding_limit = kDefaultFindingLimit) const;

private:
    std::string resolve_id(const std::string& arg) const;
    DomainResult remember(const std::string& id);

    ResearchService& service_;
    ResearchHostEngine* host_ = nullptr;
    std::string current_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_COMMANDS_H
