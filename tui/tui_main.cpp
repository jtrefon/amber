
#include <agent.h>

#include "agent/private_file.h"
#include "agent/exit_ready.h"
#include "agent/config_paths.h"
#include "agent/workspace.h"
#include "agent/model_probe.h"
#include "agent/profiles.h"
#include "agent/context_shape.h"
#include "agent/global_config.h"
#include "agent/host_admission.h"
#include "agent/plugin_runtime.h"
#include "agent/task.h"
#include "agent/task_store.h"
#include "agent/bootstrap.h"
#include "agent/data_path.h"

#include "tui.h"
#include "gallery_screen.h"

#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include "agent/plugins_bundled.h"

namespace {

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "\n"
                 "  amber — interactive terminal UI for the amber agent.\n"
                 "\n"
                 "Options:\n"
                 "  -v, --version      Print version and exit\n"
                 "  -h, --help         Show this help\n"
                 "  --config <file>    Load an explicit config file\n"
                 "  --api-base <url>   LLM API base URL\n"
                 "  --api-key <key>    LLM API key\n"
                 "  --model <name>     LLM model\n"
                 "  --system <file>    System prompt path\n"
                 "  --tools <file>     Tools prompt path\n"
                 "  --no-stream        Disable streaming responses\n"
                 "  --gallery          Render the component gallery (dev screen)\n",
                 argv0);
}

// ncursesw (wide-char) only operates in UTF-8 mode once the process locale is
// set; without this it stays in the "C" locale and drops/mangles every
// multi-byte glyph (em dash, bullets, box-drawing, CJK), which read as "missing
// letters" and broken output across the whole session. Try the environment
// locale first, then fall back to explicit UTF-8 locales so a malformed/missing
// LC_CTYPE (e.g. bare "UTF-8") does not silently break wcwidth() and smear every
// non-ASCII glyph.
void setup_locale() {
    if (!std::setlocale(LC_ALL, ""))
        std::setlocale(LC_ALL, "C.UTF-8");
    if (!std::setlocale(LC_ALL, ""))
        std::setlocale(LC_ALL, "en_US.UTF-8");
}

// Version/help must work even when the data files the UI needs are missing or
// misplaced, so they are handled before any config or bootstrap work. Otherwise
// `amber -v` on a broken install dies with "critical data files missing" instead
// of answering. Returns an exit code when a flag asked to stop.
std::optional<int> handle_version_help(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-v" || a == "--version") {
            std::printf("amber %s (%s)\n", agent::kVersion, agent::kBuildDate);
            return 0;
        }
        if (a == "-h" || a == "--help") {
            print_usage(argv[0]);
            return 0;
        }
    }
    return std::nullopt;
}

// Config fields a TUI flag sets. They are applied after amber.conf so an
// explicit flag beats the project file; --config and the environment still
// layer above them.
struct TuiConfigOverrides {
    std::optional<std::string> api_base;
    std::optional<std::string> api_key;
    std::optional<std::string> model;
    std::optional<std::string> system_prompt_path;
    std::optional<std::string> tools_prompt_path;
    std::optional<bool> stream;
};

struct TuiCliArgs {
    std::string config_file;
    bool gallery = false;
    TuiConfigOverrides overrides;
};

// Consume the next argument as this flag's value. Returns false — leaving the
// target alone — when the flag is the last argument, which is how a trailing
// value-less flag has always been ignored here.
bool take_value(int argc, char** argv, int& i, std::string& out) {
    if (i + 1 >= argc)
        return false;
    out = argv[++i];
    return true;
}

bool take_value(int argc, char** argv, int& i, std::optional<std::string>& out) {
    if (i + 1 >= argc)
        return false;
    out = argv[++i];
    return true;
}

// Flags that consume the next argument. Unknown flags stay ignored, as before.
void parse_tui_args(int argc, char** argv, TuiCliArgs& args) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--config")
            take_value(argc, argv, i, args.config_file);
        else if (a == "--api-base")
            take_value(argc, argv, i, args.overrides.api_base);
        else if (a == "--api-key")
            take_value(argc, argv, i, args.overrides.api_key);
        else if (a == "--model")
            take_value(argc, argv, i, args.overrides.model);
        else if (a == "--system")
            take_value(argc, argv, i, args.overrides.system_prompt_path);
        else if (a == "--tools")
            take_value(argc, argv, i, args.overrides.tools_prompt_path);
        else if (a == "--no-stream")
            args.overrides.stream = false;
        else if (a == "--gallery")
            args.gallery = true;
    }
}

// Global settings: the provider the user selected (~/.config/amber/config) is
// applied by agent::apply_global_selection, shared with the CLI and the
// benchmark. Project-level amber.conf is a base layer here: it pins data paths,
// and its endpoint applies only when no provider is selected -- it cannot
// redirect the provider domain's traffic.
void apply_global_config(agent::Config& cfg) {
    (void)agent::apply_global_selection(cfg);
    std::ifstream sf2("amber.conf");
    if (sf2)
        cfg.load_workspace_defaults("amber.conf");
    // First run with no profiles directory: capture the user's configured
    // connection as `default`. The environment and the project pin are not the
    // source: an AMBER_API_KEY belongs to this process (writing it to disk is
    // not what it asked for), and a project pin selects an account for that
    // project rather than naming the user's default.
    (void)agent::ensure_default_profile(cfg);
    for (const auto& warning : cfg.warnings)
        std::fprintf(stderr, "config: %s\n", warning.c_str());
}

// Explicit CLI flags are the user's own override; they land after the project
// file and before --config and the environment.
void apply_tui_cli_overrides(agent::Config& cfg, const TuiCliArgs& args) {
    const TuiConfigOverrides& overrides = args.overrides;
    if (overrides.api_base) {
        cfg.api_base = *overrides.api_base;
        cfg.api_base_from_provider = false;
    }
    if (overrides.api_key)
        cfg.api_key = *overrides.api_key;
    if (overrides.model) {
        cfg.model = *overrides.model;
        cfg.model_explicit = true;
    }
    if (overrides.system_prompt_path)
        cfg.system_prompt_path = *overrides.system_prompt_path;
    if (overrides.tools_prompt_path)
        cfg.tools_prompt_path = *overrides.tools_prompt_path;
    if (overrides.stream)
        cfg.stream = *overrides.stream;
}

// Project-local overrides (non-LLM settings) live in the per-project state dir
// while provider config remains global.
void apply_local_settings(agent::Config& cfg) {
    const std::string path = agent::Workspace::settings_path();
    std::ifstream sf(path);
    // The settings file carries non-LLM project overrides; a profile name there
    // would select a profile without applying its connection. The one-line
    // <project>/.amber/profile is the project mechanism.
    const std::string selected_profile = cfg.profile_name;
    if (sf)
        cfg.load(path);
    cfg.profile_name = selected_profile;
    // A project pins its account in one line (.amber/profile). It applies after
    // the global profile and before the environment, so an explicit AMBER_*
    // override still wins for this process.
    std::string profile_note;
    (void)agent::apply_project_profile(cfg, agent::Workspace::project_root(), &profile_note);
    cfg.apply_environment();
    if (!profile_note.empty())
        std::fprintf(stderr, "profile: %s\n", profile_note.c_str());
    for (const auto& warning : cfg.warnings)
        std::fprintf(stderr, "config: %s\n", warning.c_str());
}

// The TUI tolerates an unresolved model — the background catalog refresh or
// /set model can fix it in-app — so it is dropped from the validation errors
// rather than gating startup on a network round-trip.
bool validate_for_tui(const agent::Config& cfg) {
    auto errs = cfg.validate();
    errs.erase(std::remove(errs.begin(), errs.end(), "model is empty"), errs.end());
    if (errs.empty())
        return true;
    std::fprintf(stderr, "error: invalid configuration:\n");
    for (const auto& e : errs)
        std::fprintf(stderr, "  - %s\n", e.c_str());
    return false;
}

// Resolve the prompt files next to the binary, or as the user wrote them.
void resolve_prompt_paths(agent::Config& cfg, const char* argv0) {
    cfg.system_prompt_path = agent::resolve_data_path(
        cfg.system_prompt_path.empty() ? "prompts/system.md" : cfg.system_prompt_path, argv0);
    cfg.tools_prompt_path = agent::resolve_data_path(
        cfg.tools_prompt_path.empty() ? "prompts/tools.md" : cfg.tools_prompt_path, argv0);
}

// Everything the TUI needs to exist for its lifetime, in construction order: the
// runtime is built from the registry, config and workspace, and the tool plugins
// construct the built-in tools from the host services, so those are attached
// before activation. Activation itself happens in the Tui constructor, which is
// where the live config lands.
struct TuiHost {
    agent::ToolRegistry registry;
    agent::Workspace workspace;
    agent::PluginRuntime plugin_runtime;
    // Declared before the job service so a completion sink can finish its task
    // while the jobs are still being torn down.
    agent::TaskService tasks;
    // The durable record store. Declared after the inventory it persists; the
    // host attaches it before the UI exists so a restart can restore records.
    agent::TaskStore task_store;
    agent::JobService jobs;
    agent::TodoStore todos;
    agent::ShapeQueue shapes;
    // Declared before the executor so the executor joins its workers before
    // the restricted admission registries are released.
    agent::HostAdmission admission;
    agent::SubAgentExecutor subagents;
    agent::PluginManager plugins;
    agent::HostServices host_services;

    explicit TuiHost(agent::Config& cfg)
        : plugin_runtime(registry, cfg, workspace), tasks(plugin_runtime.events()),
          task_store(agent::Workspace::state_dir(), agent::cache_dir()),
          host_services{&jobs, &todos, &subagents, &cfg.cancel_token, &shapes, &tasks, &admission} {
        subagents.set_config(cfg);
        subagents.set_parallel(cfg.subagent_parallel);
        subagents.set_max(cfg.subagent_max);
        subagents.set_tasks(&tasks);
        subagents.set_artifact_root(agent::task_artifacts_dir(agent::cache_dir()));
        admission.attach(tasks, subagents, registry);
        plugins.discover();
        // The v2 runtime: bundled plugins register here, their state comes from
        // ~/.config/amber/plugins/<id>/plugin.conf, and activation installs what
        // each declares into the shared registries.
        agent::add_bundled_plugins(plugin_runtime);
        plugin_runtime.add_external(plugins);
        plugin_runtime.attach_host_services(host_services);
    }
};

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The restart contract: records load before any window exists, a task that was
// Running in the last process becomes Unknown (never "still running"), and a
// Queued task becomes Cancelled because nothing ever started it. The startup
// prune is bounded and runs before the first paint.
void restore_task_inventory(TuiHost& host) {
    host.tasks.attach_store(&host.task_store);
    host.tasks.restore_from_store();
    host.task_store.prune(now_ms());
}

// Own the UI for one process: restore the inventory, run until quit, then mark
// whatever is still running as Interrupted before the store is torn down.
int run_tui(TuiHost& host, agent::Config& cfg) {
    restore_task_inventory(host);
    {
        tui::Tui tui(cfg, host.registry, host.jobs, host.subagents, host.plugins,
                     host.plugin_runtime);
        tui.run();
    }
    // The plugin runtime owns the watch workers; join them while the task
    // inventory they report into is still alive.
    host.plugin_runtime.shutdown();
    host.tasks.shutdown();
    // After the destructor: the terminal is restored, the sessions and the
    // workspace are saved. A harness waits for this instead of for a timeout.
    agent::announce_exit_ready();
    return 0;
}

} // namespace

int main(int argc, char** argv) try {
    setup_locale();
    if (std::optional<int> rc = handle_version_help(argc, argv))
        return *rc;

    agent::Config cfg;
    TuiCliArgs args;
    parse_tui_args(argc, argv, args);
    if (args.gallery) {
        const int rc = tui::run_gallery_screen();
        agent::announce_exit_ready();
        return rc;
    }
    apply_global_config(cfg);
    apply_tui_cli_overrides(cfg, args);
    const std::string selected_profile = cfg.profile_name;
    if (!args.config_file.empty())
        cfg.load(args.config_file);
    cfg.profile_name = selected_profile;

    // First run with no config: write a commented default so there is a file to
    // edit. Never touches an existing config.
    if (args.config_file.empty() && agent::ensure_global_config())
        std::fprintf(stderr, "info: wrote default config to %s\n",
                     agent::global_config_path().c_str());
    apply_local_settings(cfg);
    agent::secure_private_state_async();

    // Startup is paint-first: the model catalog is read from the disk cache only,
    // so no network I/O ever blocks this path. A missing or stale catalog
    // revalidates on a background worker from Tui::detect_server().
    agent::apply_cached_server_autodetect(cfg);
    if (!validate_for_tui(cfg))
        return 2;
    resolve_prompt_paths(cfg, argv[0]);

    // Fail fast before the UI: prompts and the command tree are critical.
    if (auto missing = agent::missing_bootstrap_files(cfg, argv[0], true); !missing.empty()) {
        std::fprintf(stderr, "error: critical data files missing:\n");
        for (const auto& m : missing)
            std::fprintf(stderr, "  - %s\n", m.c_str());
        return 2;
    }

    TuiHost host(cfg);
    return run_tui(host, cfg);
} catch (const std::exception& e) {
    // Tui's destructor has already run endwin() by the time this executes, so
    // the terminal is restored and a plain message is safe.
    std::fprintf(stderr, "fatal: %s\n", e.what());
    return 1;
}
