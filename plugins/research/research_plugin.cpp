#include "plugins/research/research_plugin.h"

#include "agent/extensions.h"
#include "agent/run_scope.h"
#include "agent/task.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

namespace agent::plugins {

class ResearchCommandCapability : public agent::Capability {
public:
    explicit ResearchCommandCapability(ResearchPlugin& plugin) : plugin_(plugin) {}

    std::string name() const override { return "research"; }
    agent::CapabilityKind kind() const override { return agent::CapabilityKind::Command; }

    agent::InstallResult install(agent::PluginServices& services) override {
        plugin_.bind_services(services);
        agent::InstallResult result;
        result.ok = true;
        result.contribution = services.commands().add(services.owner(), plugin_.command_spec());
        return result;
    }

private:
    ResearchPlugin& plugin_;
};

ResearchPlugin::ResearchPlugin(std::filesystem::path root, agent::HostAdmissionPort* host)
    : root_(std::move(root)), host_override_(host) {}

ResearchPlugin::~ResearchPlugin() {
    shutdown();
}

std::filesystem::path ResearchPlugin::effective_root() const {
    if (!active_root_.empty())
        return active_root_;
    if (!root_.empty())
        return root_;
    return std::filesystem::path(Workspace::state_dir()) / research::kServiceRootName;
}

agent::HostAdmissionPort* ResearchPlugin::current_port() const {
    if (host_override_)
        return host_override_;
    return host_services_.admission;
}

bool ResearchPlugin::owner_closed(const std::string& owner_id) const {
    return std::find(closed_owners_.begin(), closed_owners_.end(), owner_id) !=
           closed_owners_.end();
}

research::ResearchCommands* ResearchPlugin::commands() {
    if (!commands_) {
        const std::filesystem::path root = effective_root();
        std::error_code ignored;
        std::filesystem::create_directories(root, ignored);
        active_root_ = root;
        service_ = std::make_unique<research::ResearchService>(root);
        if (!host_engine_)
            host_engine_ = std::make_unique<research::ResearchHostEngine>(root);
        commands_ = std::make_unique<research::ResearchCommands>(*service_, host_engine_.get());
    }
    return commands_.get();
}

void ResearchPlugin::bind_services(agent::PluginServices& services) {
    host_services_ = services.host ? *services.host : agent::HostServices{};
    live_config_ = services.config;
    admission_open_ = true;
    reconcile_host();
    const std::filesystem::path root = effective_root();
    active_work_ = std::filesystem::is_directory(root) &&
                   research::ResearchHostEngine(root).open_attempts() > 0;
}

research::HostLaunchContext ResearchPlugin::launch_context() const {
    research::HostLaunchContext context;
    const agent::TaskOwner owner = agent::task_owner_from_scope();
    context.owner_id = owner.owner_id;
    context.project_root =
        owner.project_root.empty() ? agent::Workspace::project_root() : owner.project_root;
    // Research sessions are project-scoped: a window's isolated worktree is
    // not claimed as an enforced isolation boundary, so the request leaves it
    // empty and runs in the project root with read-only tools.
    context.worktree.clear();
    context.tools = {"read"};
    const agent::Config cfg = live_config_ ? *live_config_ : agent::Config{};
    const int limit = cfg.max_tool_iterations > 0 ? cfg.max_tool_iterations : 1;
    context.max_turns = std::min(limit, 4);
    const std::uint64_t max_tokens =
        cfg.max_tokens > 0 ? static_cast<std::uint64_t>(cfg.max_tokens) : 1;
    context.token_reserve = max_tokens * static_cast<std::uint64_t>(context.max_turns);
    context.elapsed_seconds = 0;
    context.owner_closed = !admission_open_ || owner_closed(context.owner_id);
    return context;
}

void ResearchPlugin::reconcile_host() {
    agent::HostAdmissionPort* port = current_port();
    if (!port)
        return;
    const std::filesystem::path root = effective_root();
    if (!std::filesystem::is_directory(root))
        return;
    (void)research::ResearchHostEngine(root).reconcile_all(port);
}

void ResearchPlugin::stop_host_work() {
    agent::HostAdmissionPort* port = current_port();
    const std::filesystem::path root = effective_root();
    if (!std::filesystem::is_directory(root))
        return;
    (void)research::ResearchHostEngine(root).shutdown(port);
}

bool ResearchPlugin::initialize(const agent::PluginContext& ctx) {
    live_config_ = ctx.config;
    closed_owners_.clear();
    active_work_ = false;
    admission_open_ = true;
    return true;
}

void ResearchPlugin::shutdown() {
    admission_open_ = false;
    stop_host_work();
    commands_.reset();
    service_.reset();
    host_engine_.reset();
    view_ = research::ResearchView{};
    host_services_ = agent::HostServices{};
    live_config_ = nullptr;
    closed_owners_.clear();
    active_work_ = false;
    active_root_.clear();
}

void ResearchPlugin::close_owner(const std::string& owner_id) {
    if (owner_id.empty())
        return;
    if (!owner_closed(owner_id))
        closed_owners_.push_back(owner_id);
    const std::filesystem::path root = effective_root();
    if (std::filesystem::is_directory(root))
        (void)research::ResearchHostEngine(root).close_owner(owner_id, current_port());
    active_work_ = false;
    refresh();
}

void ResearchPlugin::tick() {
    if (active_work_) {
        reconcile_host();
        const std::filesystem::path root = effective_root();
        active_work_ = std::filesystem::is_directory(root) &&
                       research::ResearchHostEngine(root).open_attempts() > 0;
    }
    refresh();
}

void ResearchPlugin::refresh() {
    view_ = commands_ ? commands_->current_view() : research::ResearchView{};
}

std::vector<std::string> ResearchPlugin::panel_lines() const {
    std::vector<std::string> lines;
    if (view_.status.id.empty()) {
        lines.emplace_back("no research session yet: /research start <charter.json>");
        return lines;
    }
    lines.push_back("research " + view_.status.id + ": " +
                    research::state_name(view_.status.state) + ", charter rev " +
                    std::to_string(view_.status.charter_revision));
    lines.push_back("legs " + std::to_string(view_.legs.size()) + ", evidence " +
                    std::to_string(view_.evidence_count) + ", decisions " +
                    std::to_string(view_.status.decision_count));
    for (const research::LegView& leg : view_.legs) {
        lines.push_back("leg " + leg.id + ": " + research::leg_state_name(leg.state) +
                        ", attempts " + std::to_string(leg.attempts));
    }
    if (view_.status.proposal_revision.has_value()) {
        lines.push_back("proposal rev " + std::to_string(*view_.status.proposal_revision) + ": " +
                        view_.status.proposal_summary);
    }
    return lines;
}

std::string ResearchPlugin::status_text() const {
    if (view_.status.id.empty())
        return {};
    return "research " + view_.status.id + " " + research::state_name(view_.status.state);
}

namespace {

nlohmann::json research_subtree() {
    return nlohmann::json::parse(R"({
        "status": {"help": "Show the session state and charter revision", "man": "Usage: /research status [id]"},
        "legs": {"help": "List legs, attempts and open attempts", "man": "Usage: /research legs [id]"},
        "inspect": {"help": "Show the charter, decisions and pending proposal", "man": "Usage: /research inspect [id]"},
        "start": {"help": "Create a session from a charter file", "man": "Usage: /research start <charter.json>"},
        "approve": {"help": "Approve the charter at a revision", "man": "Usage: /research approve <revision> <digest>"},
        "plan": {"help": "Adopt a plan file", "man": "Usage: /research plan <plan.json>"},
        "propose": {"help": "Submit a revisioned proposal", "man": "Usage: /research propose <proposal.json>"},
        "decide": {"help": "Accept or reject the pending proposal", "man": "Usage: /research decide <revision> accept|reject <reason>"},
        "run": {"help": "Start execution of the adopted plan", "man": "Usage: /research run [id]"},
        "pause": {"help": "Pause at the next safe point", "man": "Usage: /research pause [id]"},
        "resume": {"help": "Resume a paused session", "man": "Usage: /research resume [id]"},
        "cancel": {"help": "Cancel the session", "man": "Usage: /research cancel <reason>"},
        "export": {"help": "Write the bibliography and status beside the session", "man": "Usage: /research export <dir>"},
        "launch": {"help": "Launch a ready leg through the host task service", "man": "Usage: /research launch <leg> <attempt>"},
        "reconcile": {"help": "Reconcile open attempts against host task snapshots", "man": "Usage: /research reconcile [id]"}
    })");
}

} // namespace

void ResearchPlugin::bind_command_handlers(CommandSpec& spec) {
    auto bind = [this](std::string (research::ResearchCommands::*method)(const std::string&)) {
        return [this, method](const std::string& arg) {
            std::string out = (commands()->*method)(arg);
            refresh();
            return out;
        };
    };
    spec.handlers["status"] = bind(&research::ResearchCommands::status);
    spec.handlers["legs"] = bind(&research::ResearchCommands::legs);
    spec.handlers["inspect"] = bind(&research::ResearchCommands::inspect);
    spec.handlers["start"] = bind(&research::ResearchCommands::start);
    spec.handlers["approve"] = bind(&research::ResearchCommands::approve);
    spec.handlers["plan"] = bind(&research::ResearchCommands::plan);
    spec.handlers["propose"] = bind(&research::ResearchCommands::propose);
    spec.handlers["decide"] = bind(&research::ResearchCommands::decide);
    spec.handlers["run"] = bind(&research::ResearchCommands::run);
    spec.handlers["pause"] = bind(&research::ResearchCommands::pause);
    spec.handlers["resume"] = bind(&research::ResearchCommands::resume);
    spec.handlers["cancel"] = bind(&research::ResearchCommands::cancel);
    spec.handlers["export"] = bind(&research::ResearchCommands::export_session);
    spec.handlers["launch"] = [this](const std::string& arg) {
        const std::string out = commands()->launch(arg, current_port(), launch_context());
        if (out.rfind("launched ", 0) == 0)
            active_work_ = true;
        refresh();
        return out;
    };
    spec.handlers["reconcile"] = [this](const std::string& arg) {
        const std::string out = commands()->reconcile(arg, current_port());
        reconcile_host();
        const std::filesystem::path root = effective_root();
        active_work_ = std::filesystem::is_directory(root) &&
                       research::ResearchHostEngine(root).open_attempts() > 0;
        refresh();
        return out;
    };
}

CommandSpec ResearchPlugin::command_spec() {
    CommandSpec spec;
    spec.name = "research";
    spec.help = "Bounded, evidence-led research sessions";
    spec.man =
        "Usage: /research status|legs|inspect|start|approve|plan|run|pause|resume|cancel|export|"
        "launch|reconcile";
    spec.subtree = research_subtree();
    bind_command_handlers(spec);
    return spec;
}

PanelSpec ResearchPlugin::panel_spec() {
    PanelSpec panel;
    panel.id = "research";
    panel.title = "Research";
    panel.lines = [this](int) { return panel_lines(); };
    return panel;
}

std::vector<std::unique_ptr<Capability>> ResearchPlugin::capabilities() {
    std::vector<std::unique_ptr<Capability>> caps;
    caps.push_back(std::make_unique<ResearchCommandCapability>(*this));
    caps.push_back(std::make_unique<PanelCapability>(panel_spec()));
    caps.push_back(std::make_unique<StatusSegmentCapability>(
        "research", 45, 70,
        [this](const StatusSnapshot&) { return StatusText{status_text(), StatusTone::Dim}; }));
    return caps;
}

} // namespace agent::plugins
