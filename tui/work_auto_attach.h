#ifndef AMBER_TUI_WORK_AUTO_ATTACH_H
#define AMBER_TUI_WORK_AUTO_ATTACH_H

#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "agent/job.h"
#include "agent/task.h"

namespace tui {

// One change the tick should apply: open a background viewer for newly running
// work, or close the viewer of work that reached a terminal state.
struct AutoAttachStep {
    enum class Action { Open, Close, Forget, Review };
    Action action = Action::Open;
    std::string kind; // "job" | "agent" | "watch"
    std::string id;
    std::string title; // Open only
    std::string key;   // bookkeeping key ("job:<id>" / "agent:<id>")
};

// Pure decision table for `work.auto_attach`:
//   - newly running work opens one background viewer;
//   - terminal jobs and agents enter timed review. A watch closes only when the
//     user never looked at it (`ever_focused`), otherwise it is left standing
//     with the final output.
// Focus is never part of a step, by construction.
// `watch_id` resolves a watch task to the id its viewer reads. `all` opens that
// viewer; an empty id leaves the watch on the work board. Other modes ignore it.
std::vector<AutoAttachStep> plan_auto_attach(
    const std::string& mode, const std::vector<agent::JobInfo>& jobs,
    const std::vector<agent::TaskRecord>& tasks, const std::unordered_set<std::string>& attached,
    const std::function<bool(const std::string& kind, const std::string& id)>& ever_focused,
    const std::function<std::string(const std::string& task_id)>& watch_id = {});

} // namespace tui

#endif // AMBER_TUI_WORK_AUTO_ATTACH_H
