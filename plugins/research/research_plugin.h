#ifndef AGENT_PLUGINS_RESEARCH_PLUGIN_H
#define AGENT_PLUGINS_RESEARCH_PLUGIN_H

// The bundled research surface: the /research command namespace, a read-only
// panel and a status segment over one persisted session, plus the host-admitted
// leg launch path. The plugin holds no agent and performs no model call itself:
// a leg runs through the host's TaskService/SubAgentExecutor admission port,
// and the plugin owns only the durable attempt/binding reconciliation.

#include "agent/extensions.h"
#include "agent/plugin_core.h"
#include "plugins/research/research_commands.h"
#include "plugins/research/research_host.h"
#include "plugins/research/research_service.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace agent::plugins {

class ResearchPlugin : public IPlugin {
public:
    // The root is injectable for tests; an empty root means
    // <state_dir>/research, resolved on the first command. The optional host
    // port is a test seam; a hosted plugin reads HostServices::admission.
    explicit ResearchPlugin(std::filesystem::path root = {},
                            agent::HostAdmissionPort* host = nullptr);
    ~ResearchPlugin() override;

    std::string id() const override { return "research"; }
    std::string version() const override { return "0.1.0"; }
    std::string name() const override { return "Research"; }
    std::string description() const override { return "Bounded, evidence-led research sessions"; }

    bool initialize(const PluginContext& ctx) override;
    void shutdown() override;
    void tick() override;
    std::vector<std::unique_ptr<Capability>> capabilities() override;

    // Pure builders and the current status text, public so the capability and
    // the view can be exercised without a host.
    CommandSpec command_spec();
    PanelSpec panel_spec();
    std::string status_text() const;

    // Owner close: stop admission for that window/session, cancel its owned
    // attempts or record unknown, and keep durable state for recovery.
    void close_owner(const std::string& owner_id);

private:
    friend class ResearchCommandCapability;
    void bind_services(PluginServices& services);
    std::filesystem::path effective_root() const;
    agent::HostAdmissionPort* current_port() const;
    research::HostLaunchContext launch_context() const;
    void reconcile_host();
    void stop_host_work();
    bool owner_closed(const std::string& owner_id) const;
    void bind_command_handlers(CommandSpec& spec);
    research::ResearchCommands* commands();
    void refresh();
    void shutdown_impl();
    std::vector<std::string> panel_lines() const;

    std::unique_ptr<research::ResearchService> service_;
    std::unique_ptr<research::ResearchCommands> commands_;
    std::unique_ptr<research::ResearchHostEngine> host_engine_;
    research::ResearchView view_;
    std::filesystem::path root_;
    std::filesystem::path active_root_;
    agent::HostServices host_services_{};
    const agent::Config* live_config_ = nullptr;
    agent::HostAdmissionPort* host_override_ = nullptr;
    std::vector<std::string> closed_owners_;
    bool active_work_ = false;
    bool admission_open_ = true;
};

} // namespace agent::plugins

#endif // AGENT_PLUGINS_RESEARCH_PLUGIN_H
