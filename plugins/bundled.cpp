#include "agent/plugins_bundled.h"

#include "agent/plugin_runtime.h"

#include "plugins/amber_self/amber_self_plugin.h"
#include "plugins/git_timeline/git_timeline_plugin.h"
#include "plugins/project_instructions/project_instructions_plugin.h"
#include "plugins/project_index/project_index_plugin.h"
#include "plugins/research/research_plugin.h"
#include "plugins/coding/coding_plugin.h"
#include "plugins/anthropic/anthropic_plugin.h"
#include "plugins/cache/cache_plugin.h"
#include "plugins/clock/clock_plugin.h"
#include "plugins/commandcode/commandcode_plugin.h"
#include "plugins/custom/custom_plugin.h"
#include "plugins/deepseek/deepseek_plugin.h"
#include "plugins/gemini/gemini_plugin.h"
#include "plugins/hello/hello_plugin.h"
#include "plugins/kilocode/kilocode_plugin.h"
#include "plugins/mcp/mcp_plugin.h"
#include "plugins/metrics/metrics_plugin.h"
#include "plugins/opencode_go/opencode_go_plugin.h"
#include "plugins/opencode_zen/opencode_zen_plugin.h"
#include "plugins/openrouter/openrouter_plugin.h"
#include "plugins/search_grep/search_grep_plugin.h"
#include "plugins/search_semantic/search_semantic_plugin.h"
#include "plugins/tool_bash/tool_bash_plugin.h"
#include "plugins/tool_checkpoint/tool_checkpoint_plugin.h"
#include "plugins/tool_context/tool_context_plugin.h"
#include "plugins/tool_plan/tool_plan_plugin.h"
#include "plugins/tool_process/tool_process_plugin.h"
#include "plugins/tool_tasks/tool_tasks_plugin.h"
#include "plugins/tool_rate/tool_rate_plugin.h"
#include "plugins/tool_read/tool_read_plugin.h"
#include "plugins/tool_search/tool_search_plugin.h"
#include "plugins/tool_skills/tool_skills_plugin.h"
#include "plugins/tool_delegate/tool_delegate_plugin.h"
#include "plugins/tool_write/tool_write_plugin.h"
#include "plugins/watch/watch_plugin.h"
#include "plugins/web/web_plugin.h"

namespace agent {

void add_bundled_plugins(PluginRuntime& runtime) {
    for (auto& plugin : make_bundled_plugins())
        runtime.add(std::move(plugin), /*bundled=*/true);
}

std::vector<std::shared_ptr<IPlugin>> make_bundled_plugins() {
    std::vector<std::shared_ptr<IPlugin>> plugins;
    // Observability
    // Context: the project's own standing instructions (AGENTS.md), read once
    // and carried in the system prompt, so the agent works to the project's
    // conventions instead of re-deriving them.
    plugins.push_back(std::make_shared<plugins::ProjectInstructionsPlugin>());
    // The project index: amber's own notes about this project -- how it runs,
    // where its parts and artefacts live, which library entries apply. Written
    // by the index tools and confirmed by the user, never derived silently.
    plugins.push_back(std::make_shared<plugins::ProjectIndexPlugin>());
    // Research: a bounded, evidence-led session with its own durable state,
    // commands and panel. It holds no agent and performs no model call.
    plugins.push_back(std::make_shared<plugins::ResearchPlugin>());
    // Domains: an activity's own prose, switchable, so the harness stays
    // generic. Coding ships enabled; the other domains are named in the
    // developer guide and arrive the same way when they are built.
    plugins.push_back(std::make_shared<plugins::CodingPlugin>());
    plugins.push_back(std::make_shared<plugins::MetricsPlugin>());
    // Cache: a recent-reuse gauge. A bundled plugin so the status segment and
    // command can arrive through the same capability path as any other
    // observability contribution; it self-hides when the provider reports no
    // cache counters.
    plugins.push_back(std::make_shared<plugins::CachePlugin>());
    // Watch: background command/PR watches with a one-shot read-only observer.
    // A separate plugin so a user can switch off the observability layer while
    // keeping the tool set, and so its prompt/status/command surfaces unwind
    // together.
    plugins.push_back(std::make_shared<plugins::WatchPlugin>());
    // Web access: the built-in HTTP fetch/search provider. Its provider setting
    // makes the external CDP browser an explicit alternative, not a second
    // always-on web surface.
    plugins.push_back(std::make_shared<plugins::WebPlugin>());
    // Interface: the bar's right edge is a registered region, so the clock is
    // a contribution like any other rather than a reservation the renderer
    // makes before it knows what else the bar holds.
    plugins.push_back(std::make_shared<plugins::ClockPlugin>());
    // Tools: one plugin per tunable unit, so a user can switch off exactly the
    // tool they want to experiment with - "search off" is the pilot the tools
    // spec names. Each carries its own metadata (category, description) and its
    // own documentation, and each arrives through the same capability path an
    // extension would use, so the path cannot rot. They need host services
    // (attach_host_services) to construct their tools.
    plugins.push_back(std::make_shared<plugins::ToolSearchPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolReadPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolRatePlugin>());
    plugins.push_back(std::make_shared<plugins::ToolWritePlugin>());
    plugins.push_back(std::make_shared<plugins::ToolBashPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolProcessPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolTasksPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolCheckpointPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolContextPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolPlanPlugin>());
    plugins.push_back(std::make_shared<plugins::ToolDelegatePlugin>());
    // The skill tools: one plugin, three views of the same catalog, and the
    // prose that documents them. They resolve the running agent's catalog
    // through the run scope, so the plugin holds no host state at all.
    plugins.push_back(std::make_shared<plugins::ToolSkillsPlugin>());
    // Search backends: each is its own plugin, so the mode a user wants to
    // experiment with (or drop) is one toggle away, and the search tool resolves
    // whichever set is enabled rather than a compiled-in pair.
    plugins.push_back(std::make_shared<plugins::SearchGrepPlugin>());
    plugins.push_back(std::make_shared<plugins::SearchSemanticPlugin>());
    // Providers: every provider amber ships is a plugin, so each can be
    // switched off and each owns its presets, protocol, and provider-specific
    // features. The core declares none.
    plugins.push_back(std::make_shared<plugins::CustomPlugin>());
    plugins.push_back(std::make_shared<plugins::OpenRouterPlugin>());
    plugins.push_back(std::make_shared<plugins::KilocodePlugin>());
    plugins.push_back(std::make_shared<plugins::AnthropicPlugin>());
    plugins.push_back(std::make_shared<plugins::GeminiPlugin>());
    plugins.push_back(std::make_shared<plugins::OpencodeGoPlugin>());
    plugins.push_back(std::make_shared<plugins::OpencodeZenPlugin>());
    plugins.push_back(std::make_shared<plugins::CommandcodePlugin>());
    plugins.push_back(std::make_shared<plugins::DeepseekPlugin>());
    // Example command plugin: registers the /hello namespace. Small enough to
    // read in one sitting and the reference for the command capability.
    plugins.push_back(std::make_shared<plugins::HelloPlugin>());
    // MCP: the client as a plugin. Its servers' tool sets are discovered, not
    // declared, so it contributes through the tool-source port; its command
    // surface, status segment and prompt block travel with it.
    plugins.push_back(std::make_shared<plugins::McpPlugin>());
    // Self-knowledge: registers the amber-config skill, so the agent can answer
    // "where does amber keep this?" and change amber's own settings without
    // guessing at paths. The body is rendered from agent::config_paths().
    plugins.push_back(std::make_shared<plugins::AmberSelfPlugin>());
    // The timeline playbook: snapshots with an indexed subject, and the history
    // moves that find and undo them. A skill rather than resident prose, so the
    // depth loads only when the work needs it.
    plugins.push_back(std::make_shared<plugins::GitTimelinePlugin>());
    return plugins;
}

} // namespace agent
