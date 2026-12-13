#ifndef AGENT_PLUGINS_RESEARCH_PLUGIN_H
#define AGENT_PLUGINS_RESEARCH_PLUGIN_H

// The bundled research surface: the /research command namespace, a read-only
// panel and a status segment over one persisted session. The plugin holds no
// agent and performs no model call; execution and consultation arrive through
// the host port in a later slice.

#include "agent/extensions.h"
#include "agent/plugin_core.h"
#include "plugins/research/research_commands.h"
#include "plugins/research/research_service.h"

#include <memory>
#include <string>
#include <vector>

namespace agent::plugins {

class ResearchPlugin : public IPlugin {
public:
    ResearchPlugin();
    ~ResearchPlugin() override;

    std::string id() const override { return "research"; }
    std::string version() const override { return "0.1.0"; }
    std::string name() const override { return "Research"; }
    std::string description() const override { return "Bounded, evidence-led research sessions"; }

    bool initialize(const PluginContext& ctx) override;
    void shutdown() override;
    void tick() override;
    std::vector<std::unique_ptr<Capability>> capabilities() override;

private:
    CommandSpec command_spec();
    PanelSpec panel_spec();
    research::ResearchCommands* commands();
    void refresh();
    std::vector<std::string> panel_lines() const;
    std::string status_text() const;

    std::unique_ptr<research::ResearchService> service_;
    std::unique_ptr<research::ResearchCommands> commands_;
    research::ResearchView view_;
};

} // namespace agent::plugins

#endif // AGENT_PLUGINS_RESEARCH_PLUGIN_H
