#include "agent/host_admission.h"

#include "agent/subagent.h"

#include <algorithm>
#include <filesystem>
#include <utility>

namespace agent {

HostAdmissionResult HostAdmissionResult::ok(std::string task) {
    HostAdmissionResult result;
    result.accepted = true;
    result.task_id = std::move(task);
    return result;
}

HostAdmissionResult HostAdmissionResult::refused(HostAdmissionFailure failure, bool retryable,
                                                 std::string error) {
    HostAdmissionResult result;
    result.failure = failure;
    result.retryable = retryable;
    result.error = std::move(error);
    return result;
}

bool HostWorkSnapshot::terminal() const noexcept {
    switch (state) {
    case HostWorkState::Queued:
    case HostWorkState::Running:
        return false;
    default:
        return true;
    }
}

namespace {

HostWorkState host_state_of(TaskState state) noexcept {
    switch (state) {
    case TaskState::Queued:
        return HostWorkState::Queued;
    case TaskState::Running:
        return HostWorkState::Running;
    case TaskState::Succeeded:
        return HostWorkState::Succeeded;
    case TaskState::Failed:
        return HostWorkState::Failed;
    case TaskState::Cancelled:
        return HostWorkState::Cancelled;
    case TaskState::TimedOut:
        return HostWorkState::TimedOut;
    case TaskState::Interrupted:
        return HostWorkState::Interrupted;
    case TaskState::Unknown:
        return HostWorkState::Unknown;
    }
    return HostWorkState::Unknown;
}

bool has_control(const std::string& text) {
    return std::any_of(text.begin(), text.end(),
                       [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool owner_scoped(const TaskRecord& record, const std::string& owner_id) {
    return !owner_id.empty() && record.owner.owner_id == owner_id;
}

bool supported_tool(const ToolRegistry& tools, const std::string& name, std::shared_ptr<Tool>& out,
                    ToolMeta& meta) {
    out = tools.find(name);
    if (!out)
        return false;
    meta = tools.meta_for(name);
    const bool readable = meta.role == ToolRole::Read || meta.role == ToolRole::Search;
    return readable && out->is_read_only();
}

bool readonly_tool(const ToolRegistry& tools, const std::string& name, ToolRegistry& restricted) {
    std::shared_ptr<Tool> tool;
    ToolMeta meta;
    if (!supported_tool(tools, name, tool, meta))
        return false;
    restricted.register_shared_tool(std::move(tool), {}, std::move(meta));
    return true;
}

} // namespace

void HostAdmission::attach(TaskService& tasks, SubAgentExecutor& subagents,
                           const ToolRegistry& host_tools) noexcept {
    tasks_ = &tasks;
    subagents_ = &subagents;
    host_tools_ = &host_tools;
}

HostAdmissionResult HostAdmission::build_restricted(const HostWorkRequest& request,
                                                    std::unique_ptr<ToolRegistry>& registry) const {
    const bool owner_ok = !request.owner_id.empty() && !has_control(request.owner_id);
    const bool correlation_ok = !request.correlation_id.empty() &&
                                request.correlation_id.size() <= 256 &&
                                !has_control(request.correlation_id);
    if (!owner_ok || !correlation_ok || request.project_root.empty())
        return HostAdmissionResult::refused(
            HostAdmissionFailure::Invalid, false,
            "host admission needs an owner, correlation and project");
    if (!request.worktree.empty() && request.worktree != request.project_root)
        return HostAdmissionResult::refused(HostAdmissionFailure::UnsupportedScope, false,
                                            "host admission does not support an isolated worktree");
    registry = std::make_unique<ToolRegistry>();
    for (const std::string& name : request.tools) {
        if (!readonly_tool(*host_tools_, name, *registry))
            return HostAdmissionResult::refused(HostAdmissionFailure::UnsupportedScope, false,
                                                "host admission cannot grant restricted tool '" +
                                                    name + "'");
    }
    return HostAdmissionResult::ok({});
}

void HostAdmission::prune_locked() {
    for (auto it = registries_.begin(); it != registries_.end();) {
        const auto record = tasks_->get(it->first);
        if (!record || task_state_terminal(record->state))
            it = registries_.erase(it);
        else
            ++it;
    }
}

HostAdmissionResult HostAdmission::submit(const HostWorkRequest& request) {
    if (!tasks_ || !subagents_ || !host_tools_)
        return HostAdmissionResult::refused(HostAdmissionFailure::Unavailable, false,
                                            "host admission is not attached");
    std::unique_ptr<ToolRegistry> registry;
    HostAdmissionResult allowed = build_restricted(request, registry);
    if (!allowed.accepted)
        return allowed;
    SpawnRequest spawn;
    spawn.goal = request.goal;
    spawn.context = request.context;
    spawn.expect = request.expect;
    spawn.label = request.label;
    spawn.max_turns = request.max_turns;
    spawn.owner.owner_id = request.owner_id;
    spawn.owner.project_root = request.project_root;
    spawn.owner.worktree = request.worktree;
    spawn.mode_ceiling = AgentMode::Write;
    std::string err;
    const std::string task_id = subagents_->spawn(std::move(spawn), *registry, err);
    if (task_id.empty()) {
        if (err.find("do not retry") != std::string::npos)
            return HostAdmissionResult::refused(HostAdmissionFailure::LimitReached, false, err);
        if (err.rfind("delegate: ", 0) == 0)
            return HostAdmissionResult::refused(HostAdmissionFailure::Invalid, false, err);
        return HostAdmissionResult::refused(HostAdmissionFailure::Unavailable, true, err);
    }
    const auto record = tasks_->get(task_id);
    if (!record || !owner_scoped(*record, request.owner_id)) {
        tasks_->cancel(task_id, "host admission ownership mismatch", CancellationToken{});
        return HostAdmissionResult::refused(HostAdmissionFailure::Invalid, false,
                                            "host admission could not verify the task owner");
    }
    {
        std::scoped_lock lk(mtx_);
        registries_[task_id] = std::move(registry);
        prune_locked();
    }
    return HostAdmissionResult::ok(task_id);
}

HostWorkSnapshot HostAdmission::snapshot(const std::string& task_id,
                                         const std::string& owner_id) const {
    HostWorkSnapshot out;
    if (!tasks_ || task_id.empty() || owner_id.empty())
        return out;
    const auto record = tasks_->get(task_id);
    if (!record || !owner_scoped(*record, owner_id))
        return out;
    out.found = true;
    out.task_id = record->id;
    out.owner_id = record->owner.owner_id;
    out.state = host_state_of(record->state);
    out.prompt_tokens = record->prompt_tokens;
    out.completion_tokens = record->completion_tokens;
    out.usage_measured = record->usage_measured;
    out.summary = record->result.summary;
    out.error = record->error;
    out.artifact_path = record->result.artifact_path;
    out.created_ms = record->created_ms;
    out.ended_ms = record->ended_ms;
    return out;
}

HostCancelOutcome HostAdmission::cancel(const std::string& task_id, const std::string& owner_id) {
    if (!tasks_ || task_id.empty() || owner_id.empty())
        return HostCancelOutcome::NotFound;
    const auto before = tasks_->get(task_id);
    if (!before)
        return HostCancelOutcome::NotFound;
    if (!owner_scoped(*before, owner_id))
        return HostCancelOutcome::NotOwner;
    if (task_state_terminal(before->state))
        return before->state == TaskState::Cancelled ? HostCancelOutcome::Cancelled
                                                     : HostCancelOutcome::NotFound;
    (void)tasks_->cancel(task_id, "host admission cancelled", CancellationToken{});
    const auto after = tasks_->get(task_id);
    if (!after)
        return HostCancelOutcome::NotFound;
    if (after->state == TaskState::Cancelled)
        return HostCancelOutcome::Cancelled;
    return HostCancelOutcome::Unknown;
}

std::size_t HostAdmission::active_registries() const {
    std::scoped_lock lk(mtx_);
    return registries_.size();
}

} // namespace agent
