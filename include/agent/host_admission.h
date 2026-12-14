#ifndef AGENT_HOST_ADMISSION_H
#define AGENT_HOST_ADMISSION_H

#include "agent/extensions.h"
#include "agent/registry.h"
#include "agent/task.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace agent {

class SubAgentExecutor;

// The host implementation of HostAdmissionPort over the one TaskService
// inventory and the existing SubAgentExecutor. Each admitted worker gets a
// restricted registry built from the host's own read-only tools and a Write
// mode ceiling, so a Yolo host mode cannot bypass inherited approvals or
// escalate a restricted leg. The executor remains the only worker runtime; this
// class owns no thread and no second status table.
class HostAdmission : public HostAdmissionPort {
public:
    HostAdmission() = default;
    ~HostAdmission() override = default;

    HostAdmission(const HostAdmission&) = delete;
    HostAdmission& operator=(const HostAdmission&) = delete;

    // Attach the host-owned collaborators. Call after the executor has its
    // TaskService and config. The host keeps all three alive for this object's
    // lifetime; declare this object before the executor so the executor joins
    // its workers before the restricted registries are released.
    void attach(TaskService& tasks, SubAgentExecutor& subagents,
                const ToolRegistry& host_tools) noexcept;

    HostAdmissionResult submit(const HostWorkRequest& request) override;
    HostWorkSnapshot snapshot(const std::string& task_id,
                              const std::string& owner_id) const override;
    HostCancelOutcome cancel(const std::string& task_id, const std::string& owner_id) override;

    std::size_t active_registries() const;

private:
    HostAdmissionResult build_restricted(const HostWorkRequest& request,
                                         std::unique_ptr<ToolRegistry>& registry) const;
    void prune_locked();

    mutable std::mutex mtx_;
    bool attached_ = false;
    TaskService* tasks_ = nullptr;
    SubAgentExecutor* subagents_ = nullptr;
    const ToolRegistry* host_tools_ = nullptr;
    // Restricted registries stay alive while their worker can still reference
    // them. A terminal TaskService record means the executor's child has
    // finished; prune_locked() releases those on the next submit/snapshot.
    std::map<std::string, std::unique_ptr<ToolRegistry>> registries_;
};

} // namespace agent

#endif // AGENT_HOST_ADMISSION_H
