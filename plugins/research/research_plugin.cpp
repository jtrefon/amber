#include "plugins/research/research_plugin.h"

#include "agent/extensions.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <system_error>
#include <utility>

namespace agent::plugins {

ResearchPlugin::ResearchPlugin(std::filesystem::path root) : root_(std::move(root)) {}
ResearchPlugin::~ResearchPlugin() = default;

research::ResearchCommands* ResearchPlugin::commands() {
    if (!commands_) {
        std::filesystem::path root = root_;
        if (root.empty())
            root = std::filesystem::path(Workspace::state_dir()) / research::kServiceRootName;
        std::error_code ignored;
        std::filesystem::create_directories(root, ignored);
        service_ = std::make_unique<research::ResearchService>(root);
        commands_ = std::make_unique<research::ResearchCommands>(*service_);
    }
    return commands_.get();
}

bool ResearchPlugin::initialize(const PluginContext&) {
    // The state root is created on the first command, not at startup: a run
    // that never touches research must leave the workspace state untouched.
    return true;
}

void ResearchPlugin::shutdown() {
    commands_.reset();
    service_.reset();
    view_ = research::ResearchView{};
}

void ResearchPlugin::tick() {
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
        "export": {"help": "Write the bibliography and status beside the session", "man": "Usage: /research export <dir>"}
    })");
}

} // namespace

CommandSpec ResearchPlugin::command_spec() {
    CommandSpec spec;
    spec.name = "research";
    spec.help = "Bounded, evidence-led research sessions";
    spec.man =
        "Usage: /research status|legs|inspect|start|approve|plan|run|pause|resume|cancel|export";
    spec.subtree = research_subtree();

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
    caps.push_back(std::make_unique<CommandCapability>(command_spec()));
    caps.push_back(std::make_unique<PanelCapability>(panel_spec()));
    caps.push_back(std::make_unique<StatusSegmentCapability>(
        "research", 45, 70,
        [this](const StatusSnapshot&) { return StatusText{status_text(), StatusTone::Dim}; }));
    return caps;
}

} // namespace agent::plugins
