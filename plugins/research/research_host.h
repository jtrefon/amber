#ifndef AGENT_PLUGINS_RESEARCH_HOST_H
#define AGENT_PLUGINS_RESEARCH_HOST_H

// The research plugin's host boundary over the durable attempt ledger. Every
// launch reserves before the host sees an effect, binds the returned task id
// once, and reconciles completions idempotently from owner-checked TaskService
// snapshots. The engine owns no thread, no second runtime and no duplicate task
// inventory; a null HostAdmissionPort is unavailable, never a fallback path.

#include "plugins/research/research_coordinator.h"
#include "plugins/research/research_domain.h"

#include "agent/extensions.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugins::research {

struct HostLaunchContext {
    std::string owner_id;
    std::string project_root;
    std::string worktree;
    std::uint64_t token_reserve = 0;
    std::uint64_t elapsed_seconds = 0;
    int max_turns = 0;
    std::vector<std::string> tools;
    bool owner_closed = false;
};

struct HostLaunchReport {
    DomainResult result;
    bool nonretryable = false;
    std::string attempt_id;
    std::string task_id;
};

class ResearchHostEngine {
public:
    explicit ResearchHostEngine(std::filesystem::path root);

    HostLaunchReport launch(const ResearchSession& session, const std::string& leg_id,
                            const std::string& attempt_id, const HostLaunchContext& context,
                            agent::HostAdmissionPort* port) const;
    DomainResult reconcile_attempt(const ResearchSession& session, std::string_view attempt_id,
                                   agent::HostAdmissionPort* port) const;
    DomainResult reconcile_all(agent::HostAdmissionPort* port) const;
    DomainResult close_owner(const std::string& owner_id, agent::HostAdmissionPort* port) const;
    DomainResult shutdown(agent::HostAdmissionPort* port) const;

    std::vector<std::string> open_research_ids() const;
    std::size_t open_attempts() const;

private:
    DomainResult stop_owned(const std::string& only_owner, agent::HostAdmissionPort* port) const;

    std::filesystem::path root_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_HOST_H
