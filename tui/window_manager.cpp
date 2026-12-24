#include "window_manager.h"
#include "window.h"

#include <agent.h>
#include <agent/compressor.h>
#include <agent/session.h>
#include <agent/plugin_runtime.h>
#include <agent/experience.h>
#include <agent/skill_catalog.h>
#include <agent/workspace.h>

#include <utility>

namespace tui {

namespace {

std::unique_ptr<agent::MemoryRetriever>
make_retriever(const std::shared_ptr<agent::MemoryStore>& store,
               const agent::ExperienceConfig& cfg) {
    if (!store)
        return nullptr;
    return std::make_unique<agent::MemoryRetriever>(*store, cfg);
}

} // namespace

WindowManager::WindowManager(agent::Config& cfg, agent::ToolRegistry& reg,
                             agent::PluginRuntime* plugin_runtime)
    : cfg_(cfg), reg_(reg), plugin_runtime_(plugin_runtime) {}

Window& WindowManager::new_window(const std::string& title, const std::string& project_root) {
    auto w = std::make_unique<Window>();
    w->kind = Window::Kind::Chat;
    w->id = next_id_++;
    w->owner_id = agent::SessionStore::new_id();
    w->project_root = project_root;
    w->title = title;
    agent::ScopedProjectRoot project_guard(project_root);
    auto agent_cfg = cfg_;
    if (!project_root.empty()) {
        agent_cfg.load_workspace_defaults(project_root + "/amber.conf");
        agent_cfg.load(agent::Workspace::settings_path_for(project_root));
    }
    w->agent = make_agent(std::move(agent_cfg));
    // state_dir_for() reduces the project root to an alphanumeric slug plus a
    // fixed hash under XDG state; the file access cannot escape that directory.
    if (project_root.empty()) {
        // codeql[cpp/path-injection]
        w->agent->policy().init(agent::Workspace::policy_path());
    } else {
        // codeql[cpp/path-injection]
        w->agent->policy().init(agent::Workspace::policy_path_for(project_root));
    }
    wire_agent(*w, project_root);
    windows_.push_back(std::move(w));
    set_active(windows_.size() - 1);
    return *windows_.back();
}

std::unique_ptr<agent::IAgent> WindowManager::make_agent(agent::Config agent_cfg) {
    // The gate reads the LIVE config on every check (threshold_exceeded uses
    // agent_cfg.context_size), so it is safe to build from the current cfg:
    // a late /set model or an autodetect window reaches the gate through the
    // agent's cfg_ the next time Agent::resolve_window runs.
    auto comp_cfg = agent::load_compression_config(agent_cfg);
    auto gate = agent::make_compression_gate(comp_cfg);
    auto compressor = agent::make_compressor();
    auto exp_cfg = agent::load_experience_config(agent_cfg);
    // Skills and learned memories are per-project data shared across every
    // window on this project (see shared_skills/shared_store).
    auto mem_store = shared_store(exp_cfg);
    auto retriever = make_retriever(mem_store, exp_cfg);
    // cfg_ is the shared template — its cancel_token flag is shared too.
    // Give this window's agent a fresh flag so cancelling one run can
    // never cancel a sibling's.
    agent_cfg.cancel_token = agent::CancellationToken{};
    agent::AgentDeps deps;
    deps.compressor = std::move(compressor);
    deps.gate = std::move(gate);
    deps.memory_store = std::move(mem_store);
    deps.retriever = std::move(retriever);
    deps.skills = shared_skills();
    return std::make_unique<agent::Agent>(std::move(agent_cfg), reg_, agent::AgentHooks{},
                                          std::move(deps));
}

void WindowManager::wire_agent(Window& w, const std::string& project_root) {
    // The watch plugin routes a background report back to the window that
    // started it. The owner id is persisted with the window and survives a
    // restart, unlike the in-process window index.
    if (!project_root.empty())
        w.agent->set_project_root(project_root);
    w.agent->set_owner_id(w.owner_id);
    // Shaping is per-process, like the task list: the tool pushes a plan and the
    // agent whose history carries those ids applies it. A window in a runtime
    // with no queue simply has no `context` tool installed.
    if (plugin_runtime_)
        w.agent->set_shape_queue(plugin_runtime_->host_services().shape);
    // Attach the harness bus so plugins observe this window's turns. Without a
    // runtime (tests, headless hosts) the agent simply publishes nothing.
    if (plugin_runtime_) {
        w.agent->set_events(plugin_runtime_->events());
        w.agent->set_prompt_registry(plugin_runtime_->prompts());
    }
}

Window& WindowManager::new_resource_window(const std::string& kind, const std::string& id,
                                           const std::string& title) {
    auto w = std::make_unique<Window>();
    w->kind = Window::Kind::Resource;
    w->id = next_id_++;
    w->title = title;
    w->read_only = true;
    w->resource_kind = kind;
    w->resource_id = id;
    windows_.push_back(std::move(w));
    set_active(windows_.size() - 1);
    return *windows_.back();
}

Window& WindowManager::new_background_resource_window(const std::string& kind,
                                                      const std::string& id,
                                                      const std::string& title) {
    auto w = std::make_unique<Window>();
    w->kind = Window::Kind::Resource;
    w->id = next_id_++;
    w->title = title;
    w->read_only = true;
    w->resource_kind = kind;
    w->resource_id = id;
    w->automatic_viewer = true;
    windows_.push_back(std::move(w));
    return *windows_.back();
}

void WindowManager::finish_viewer(const std::string& kind, const std::string& id) {
    for (auto& window : windows_)
        if (window->automatic_viewer && window->resource_kind == kind && window->resource_id == id)
            window->review_pending = true;
}

void WindowManager::tick_viewers(std::chrono::steady_clock::time_point now) {
    using namespace std::chrono;
    for (size_t i = windows_.size(); i > 0; --i) {
        const auto index = i - 1;
        auto& viewer = *windows_[index];
        if (!viewer.review_pending || index == active_)
            continue;
        if (!viewer.review_deadline)
            viewer.review_deadline = now + seconds(10);
        const auto left = ceil<seconds>(*viewer.review_deadline - now).count();
        if (left > 0) {
            viewer.review_seconds = static_cast<int>(left);
            continue;
        }
        windows_.erase(windows_.begin() + static_cast<std::ptrdiff_t>(index));
        if (index < active_)
            --active_;
        if (index < last_chat_)
            --last_chat_;
    }
}

bool WindowManager::close_resource_window(const std::string& kind, const std::string& id) {
    for (size_t i = 0; i < windows_.size(); ++i) {
        const Window& window = *windows_[i];
        if (window.kind != Window::Kind::Resource || window.resource_kind != kind ||
            window.resource_id != id)
            continue;
        if (windows_.size() == 1)
            return false; // never leave the manager without a window
        const bool focused = active_ == i;
        windows_.erase(windows_.begin() + static_cast<std::ptrdiff_t>(i));
        if (i < last_chat_)
            --last_chat_;
        if (i < active_)
            --active_;
        else if (focused)
            active_ = std::min(last_chat_, windows_.size() - 1);
        return true;
    }
    return false;
}

void WindowManager::set_active(size_t idx) noexcept {
    active_ = idx;
    if (idx >= windows_.size())
        return;
    windows_[idx]->review_deadline.reset();
    windows_[idx]->review_seconds = 0;
    windows_[idx]->ever_focused = true;
    windows_[idx]->attention = Window::Attention::None;
    if (windows_[idx]->kind == Window::Kind::Chat)
        last_chat_ = idx;
}

Window* WindowManager::by_owner_id(const std::string& owner_id) {
    if (owner_id.empty())
        return nullptr;
    for (auto& window : windows_)
        if (window->kind == Window::Kind::Chat && window->owner_id == owner_id)
            return window.get();
    return nullptr;
}

bool WindowManager::focus_resource(const std::string& kind, const std::string& id) {
    for (size_t i = 0; i < windows_.size(); ++i) {
        if (windows_[i]->kind == Window::Kind::Resource && windows_[i]->resource_kind == kind &&
            windows_[i]->resource_id == id) {
            set_active(i);
            return true;
        }
    }
    return false;
}

Window& WindowManager::open_welcome_window() {
    auto w = std::make_unique<Window>();
    w->id = next_id_++;
    w->title = "amber";
    // A task started from the mural needs an owner that survives a crash: the
    // workspace may never be saved, so a generated id would be gone by the next
    // start. "amber" is stable, cannot collide with a generated session id, and
    // is persisted with the window on a clean exit.
    w->owner_id = "amber";
    w->read_only = true;
    w->welcome_art = true;
    windows_.push_back(std::move(w));
    active_ = windows_.size() - 1;
    return *windows_.back();
}

Window& WindowManager::ensure_chat_window() {
    if (!win().read_only)
        return win();
    for (size_t i = 0; i < windows_.size(); ++i) {
        if (!windows_[i]->read_only) {
            active_ = i;
            return win();
        }
    }
    return new_window("chat");
}

Window& WindowManager::win() {
    return *windows_[active_];
}
const Window& WindowManager::win() const {
    return *windows_[active_];
}

std::shared_ptr<agent::SkillCatalog> WindowManager::shared_skills() {
    const std::string root = agent::Workspace::project_root();
    std::scoped_lock lk(pool_mtx_);
    auto& p = catalogs_[root];
    if (!p) {
        auto exp = agent::load_experience_config(cfg_);
        p = std::make_shared<agent::SkillCatalog>(cfg_);
        if (auto store = store_for(root, exp))
            p->discover(store->top_skills(exp.max_skills, ""));
    }
    return p;
}

std::shared_ptr<agent::MemoryStore>
WindowManager::shared_store(const agent::ExperienceConfig& exp_cfg) {
    std::scoped_lock lk(pool_mtx_);
    return store_for(agent::Workspace::project_root(), exp_cfg);
}

std::shared_ptr<agent::MemoryStore>
WindowManager::store_for(const std::string& root, const agent::ExperienceConfig& exp_cfg) {
    auto& p = stores_[root];
    if (!p)
        p = agent::make_memory_store(exp_cfg);
    return p;
}

Window* WindowManager::by_id(size_t id) {
    for (auto& w : windows_)
        if (w && w->id == id)
            return w.get();
    return nullptr;
}

} // namespace tui
