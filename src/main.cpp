
#include <agent.h>
#include <agent/model_probe.h>
#include <agent/task.h>
#include <agent/task_inbox.h>
#include <agent/task_join.h>
#include <agent/config_paths.h>
#include <agent/task_store.h>
#include <agent/checkpoint_turn.h>
#include <agent/compressor.h>
#include <agent/context_shape.h>
#include <agent/global_config.h>
#include <agent/host_admission.h>
#include <agent/profiles.h>
#include <agent/providers.h>
#include <agent/experience.h>
#include <agent/data_path.h>
#include <agent/plugin_runtime.h>
#include <agent/bootstrap.h>
#include <agent/exit_ready.h>
#include <agent/log_retention.h>
#include <agent/session.h>
#include <agent/support_bundle.h>
#include <agent/version.h>
#include "agent/research_cli.h"
#include "agent/private_file.h"
#include "plugins/mcp/mcp_plugin.h"
#include "plugins/watch/watch_plugin.h"

#include <agent/mcp_commands.h>
#include <agent/skill_cli.h>
#include "update.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>
#include "agent/plugins_bundled.h"

namespace {

void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog << " [options] [prompt]\n\n"
              << "  --api-base URL     OpenAI-compatible base URL (env AMBER_API_BASE)\n"
              << "  --api-key KEY      API key (env AMBER_API_KEY)\n"
              << "  --model NAME       Model name (env AMBER_MODEL)\n"
              << "  --no-plugins       Run without the bundled plugins\n"
              << "  --wait-tasks SEC   After the turn, wait up to SEC for background\n"
              << "                     tasks; a completion brings one follow-up turn.\n"
              << "                     Exit 3 when tasks are still running (default 0).\n"
              << "  skills <verb>      Find, install, update and remove skills (run\n"
              << "                     'amber-cli skills' for the verb list; --json supported)\n"
              << "  --support-bundle DIR\n"
              << "                     Write a redacted local diagnostic bundle to DIR and exit\n"
              << "  update             Upgrade the installed package with the system package\n"
              << "                     manager, or with --print, show the command\n"
              << "  --system FILE      System prompt markdown file\n"
              << "  --tools FILE       Tools advertising markdown file\n"
              << "  --config FILE      KEY=VALUE config file\n"
              << "  --enable-plugin ID enable a discovered external plugin (repeatable)\n"
              << "  --prompt TEXT      User prompt (else read from stdin)\n"
              << "  --script FILE      JSON array of prompts; one session, in order\n"
              << "  --session NAME     resume the saved session NAME (or start it), then\n"
              << "                     save the finished conversation under that name\n"
              << "  --json-out FILE    Write a machine-readable run summary\n"
              << "  --yes              Auto-approve gated tools for this session\n"
              << "  --yolo             YOLO mode: run everything with no approval gate\n"
              << "  --version          Print version and exit\n"
              << "  -h, --help         Show this help\n";
}

} // namespace

namespace {

// The CLI's user-interaction port (§8). The terminal is a line at a time, so a
// question is a prompt on stdout and an answer from stdin; with no TTY there is
// nobody to ask, so every question fails closed, exactly like the bash tool's
// approval contract.
class CliUiServices : public agent::UiServices {
public:
    explicit CliUiServices(bool interactive) : interactive_(interactive) {}

    std::string ask_text(const agent::AskSpec& spec) override {
        return ask(spec, /*secret=*/false);
    }

    std::string ask_secret(const agent::AskSpec& spec) override {
        return ask(spec, /*secret=*/true);
    }

    int choose(const agent::ChooseSpec& spec) override {
        if (!interactive_ || spec.choices.empty())
            return -1;
        std::cout << spec.title << "\n";
        for (std::size_t i = 0; i < spec.choices.size(); ++i)
            std::cout << "  " << (i + 1) << ") " << spec.choices[i] << "\n";
        std::cout << "choice [1-" << spec.choices.size() << "]: " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line))
            return -1;
        try {
            const int n = std::stoi(line);
            return n >= 1 && n <= static_cast<int>(spec.choices.size()) ? n - 1 : -1;
        } catch (const std::exception&) {
            return -1;
        }
    }

    bool confirm(const agent::ConfirmSpec& spec) override {
        if (!interactive_)
            return false;
        std::cout << spec.title << "\n" << spec.message << "\n";
        std::cout << "proceed? [y/N]: " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line))
            return false;
        return !line.empty() && (line[0] == 'y' || line[0] == 'Y');
    }

    // The headless CLI has no input line; a caller gets false and shows the
    // text itself rather than believing it landed somewhere.
    bool fill_input(const std::string&) override { return false; }

    void notify(agent::UiLevel level, const std::string& message) override {
        const std::string prefix = level == agent::UiLevel::Info
                                       ? std::string()
                                       : std::string(agent::to_string(level)) + ": ";
        std::cerr << prefix << message << "\n";
    }

    // No UI thread exists here: the CLI prints as it goes, so posted work runs
    // where it was posted from. A plugin sees the same contract either way.
    void post_to_ui(std::function<void()> work) override {
        if (work)
            work();
    }

private:
    std::string ask(const agent::AskSpec& spec, bool secret) {
        if (!interactive_)
            return {};
        if (!spec.title.empty())
            std::cout << spec.title << "\n";
        std::cout << (spec.prompt.empty() ? "value" : spec.prompt) << ": " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line))
            return {};
        if (line.empty() && !spec.initial.empty())
            return spec.initial;
        (void)secret; // no echo control on a pipe; documented in the guide
        return line;
    }

    bool interactive_;
};

// --- CLI surface ------------------------------------------------------------

// Config fields a CLI flag sets. They are applied after amber.conf so an
// explicit flag beats the project file, and before --config/env so those
// higher-priority layers still win.
struct CliConfigOverrides {
    std::optional<std::string> api_base;
    std::optional<std::string> api_key;
    std::optional<std::string> model;
    std::optional<std::string> system_prompt_path;
    std::optional<std::string> tools_prompt_path;
    std::optional<bool> stream;
};

// What the command line asked for, beyond the Config it fills in.
struct CliArgs {
    std::string prompt;
    std::string script;
    std::string json_out;
    std::string config_file;
    std::string session;
    bool auto_approve = false;
    bool mcp_list_only = false;
    bool no_plugins = false;
    // Seconds to wait for background work after the turn; 0 samples only.
    int wait_tasks_s = 0;
    std::string mcp_connect_name;
    std::string mcp_prompt_server;
    std::string mcp_prompt_name;
    std::string mcp_prompt_args;
    std::vector<std::string> enable_plugins;
    CliConfigOverrides overrides;
};

using NextArg = std::function<std::string(const char*)>;

// Flags that consume the following argument.
// --wait-tasks accepts 0..86400; a malformed value stays -1 for the parser.
int parse_wait_tasks(const std::string& value) {
    std::size_t used = 0;
    long seconds = 0;
    try {
        seconds = std::stol(value, &used);
    } catch (const std::exception&) {
        return -1;
    }
    return (used == value.size() && seconds >= 0 && seconds <= 86400) ? static_cast<int>(seconds)
                                                                      : -1;
}

bool apply_value_flag(const std::string& a, const NextArg& next, CliArgs& out) {
    if (a == "--api-base")
        out.overrides.api_base = next("");
    else if (a == "--api-key")
        out.overrides.api_key = next("");
    else if (a == "--model")
        out.overrides.model = next("");
    else if (a == "--system")
        out.overrides.system_prompt_path = next("");
    else if (a == "--tools")
        out.overrides.tools_prompt_path = next("");
    else if (a == "--config")
        out.config_file = next("");
    else if (a == "--wait-tasks")
        out.wait_tasks_s = parse_wait_tasks(next(""));
    else if (a == "--prompt")
        out.prompt = next("");
    else if (a == "--script")
        out.script = next("");
    else if (a == "--session")
        out.session = next("");
    else if (a == "--json-out")
        out.json_out = next("");
    else if (a == "--mcp-connect")
        out.mcp_connect_name = next("");
    else if (a == "--enable-plugin")
        out.enable_plugins.push_back(next(""));
    else
        return false;
    return true;
}

// Flags that stand alone.
bool apply_switch_flag(const std::string& a, agent::Config& cfg, CliArgs& out) {
    if (a == "--no-plugins")
        out.no_plugins = true;
    else if (a == "--yes")
        out.auto_approve = true;
    else if (a == "--yolo") {
        cfg.mode = agent::AgentMode::Yolo;
        out.auto_approve = true;
    } else if (a == "--no-stream")
        out.overrides.stream = false;
    else if (a == "--mcp-list")
        out.mcp_list_only = true;
    else
        return false;
    return true;
}

// The trailing words of the prompt: the first positional wins and the rest are
// appended, so `amber write a file` works.
void append_prompt_word(CliArgs& out, const std::string& word) {
    if (out.prompt.empty())
        out.prompt = word;
    else
        out.prompt += " " + word;
}

// The trailing `k=v` words of a --mcp invocation, up to the next flag.
std::string collect_mcp_args(int argc, char** argv, int& i) {
    std::string out;
    while (i + 1 < argc && argv[i + 1][0] != '-')
        out += std::string(argv[++i]) + " ";
    return out;
}

// Parse the command line. Returns an exit code when a flag asked to stop
// (--version/--help), otherwise nullopt.
std::optional<int> parse_args(int argc, char** argv, agent::Config& cfg, CliArgs& out) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* def) -> std::string { return i + 1 < argc ? argv[++i] : def; };
        if (a == "--version") {
            std::cout << "amber-cli " << agent::kVersion << " (" << agent::kBuildDate << ")\n";
            return 0;
        }
        if (a == "-h" || a == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (a == "--mcp") {
            out.mcp_prompt_server = next("");
            out.mcp_prompt_name = next("");
            out.mcp_prompt_args = collect_mcp_args(argc, argv, i);
            continue;
        }
        if (apply_value_flag(a, next, out) || apply_switch_flag(a, cfg, out))
            continue;
        append_prompt_word(out, a);
    }
    if (out.wait_tasks_s < 0) {
        std::cerr << "error: --wait-tasks expects a number of seconds (0-86400)\n";
        return 2;
    }
    return std::nullopt;
}

// The user's global config, kept so its model choice can outrank the project
// default after that file is loaded.
// MCP surfaces (headless): --mcp-list, --mcp <server> <prompt> [k=v ...],
// --mcp-connect <name>. Returns the exit code, or -1 when none was requested.
namespace {

// "a=1 b=2" -> {"a": "1", "b": "2"}
json parse_kv_args(const std::string& spec) {
    json out = json::object();
    std::stringstream ss(spec);
    std::string kv;
    while (ss >> kv) {
        const size_t eq = kv.find('=');
        if (eq != std::string::npos && eq > 0)
            out[kv.substr(0, eq)] = kv.substr(eq + 1);
    }
    return out;
}

} // namespace

// Auto-detect model / context window, filling only values the user did not set
// explicitly. Cache-first: a fresh catalog answers from disk instantly; a stale
// or missing one revalidates here — the CLI is headless, so one bounded fetch
// per TTL is the paid round-trip.
void detect_model(agent::Config& cfg) {
    bool stale = true;
    if (auto e = agent::model_catalog_read(cfg))
        stale = !agent::model_catalog_fresh(*e);
    const agent::ServerInfo info = agent::apply_server_autodetect(cfg, stale);
    if (info.ok)
        std::cerr << "[server] model=" << cfg.model << " n_ctx=" << cfg.context_size << "\n";
}

bool validate_config(const agent::Config& cfg) {
    const auto errs = cfg.validate();
    if (errs.empty())
        return true;
    std::cerr << "error: invalid configuration:\n";
    for (const auto& e : errs)
        std::cerr << "  - " << e << "\n";
    return false;
}

// Machine-readable summary of one headless run. The e2e driver reads this;
// stdout stays the human surface.
struct RunTelemetry {
    std::string out_path;
    std::vector<std::string> prompts;
    std::vector<agent::json> tool_calls;
    long prompt_tokens = 0;
    long completion_tokens = 0;
    long cache_read_tokens = 0;
    long cache_write_tokens = 0;
    long wall_ms = 0;
    int exit_code = 0;
    int compactions = 0;
    std::string final_text;
};

void write_run_telemetry(const std::string& path, const RunTelemetry& t, const agent::Config& cfg) {
    agent::json out = agent::json::object();
    out["schema_version"] = 1;
    out["exit_code"] = t.exit_code;
    out["engine_version"] = agent::kVersion;
    out["model"] = cfg.model;
    out["workspace"] = agent::Workspace::project_root();
    out["prompts"] = t.prompts;
    out["final_text"] = t.final_text;
    out["tool_calls"] = t.tool_calls;
    out["usage"] = {{"prompt_tokens", t.prompt_tokens},
                    {"completion_tokens", t.completion_tokens},
                    {"cache_read_tokens", t.cache_read_tokens},
                    {"cache_write_tokens", t.cache_write_tokens}};
    out["wall_ms"] = t.wall_ms;
    out["compactions"] = t.compactions;
    std::ofstream f(path);
    f << out.dump(2) << "\n";
}

// Prompts come from --script (JSON array), --prompt/positional, or stdin.
bool read_prompts(const CliArgs& args, std::vector<std::string>& prompts) {
    if (!args.script.empty()) {
        std::ifstream f(args.script);
        if (!f) {
            std::cerr << "error: cannot open script " << args.script << "\n";
            return false;
        }
        agent::json j;
        try {
            f >> j;
        } catch (const std::exception&) {
            std::cerr << "error: script is not valid JSON\n";
            return false;
        }
        if (!j.is_array() || j.empty()) {
            std::cerr << "error: script must be a non-empty array of strings\n";
            return false;
        }
        for (const auto& e : j) {
            if (!e.is_string()) {
                std::cerr << "error: script entries must be strings\n";
                return false;
            }
            prompts.push_back(e.get<std::string>());
        }
        return true;
    }
    std::string prompt = args.prompt;
    if (prompt.empty())
        std::getline(std::cin, prompt);
    if (prompt.empty()) {
        std::cerr << "error: no prompt provided\n";
        return false;
    }
    prompts.push_back(std::move(prompt));
    return true;
}

// Resolve the prompt files next to the binary, or as the user wrote them.
void resolve_prompt_paths(agent::Config& cfg, const char* argv0) {
    cfg.system_prompt_path = agent::resolve_data_path(
        cfg.system_prompt_path.empty() ? "prompts/system.md" : cfg.system_prompt_path, argv0);
    cfg.tools_prompt_path = agent::resolve_data_path(
        cfg.tools_prompt_path.empty() ? "prompts/tools.md" : cfg.tools_prompt_path, argv0);
}

// Fail fast: the agent cannot work without its critical data files.
bool check_bootstrap_files(const agent::Config& cfg, const char* argv0) {
    const auto missing = agent::missing_bootstrap_files(cfg, argv0, false);
    if (missing.empty())
        return true;
    std::fprintf(stderr, "error: critical data files missing:\n");
    for (const auto& m : missing)
        std::fprintf(stderr, "  - %s\n", m.c_str());
    return false;
}

// --- Headless hooks ---------------------------------------------------------

void hook_status(const std::string& s) {
    std::cerr << "[status] " << s << "\n";
}

// Live streaming: surface tokens as they arrive so a long generation shows
// progress instead of appearing to hang.
void hook_token(const std::string& t) {
    std::cout << t << std::flush;
}

void hook_reasoning(const std::string& t) {
    std::cerr << "[think] " << t;
}

void hook_tool_call(const std::string& n, const agent::json&) {
    std::cerr << "[tool] " << n << "\n";
}

void hook_tool_result(const std::string& n, const agent::ToolResult& r, const agent::json&) {
    std::string s = "[tool] " + n + " ";
    if (!r.ok) {
        std::string err = r.error;
        if (err.size() > 80) {
            err.resize(77);
            err += "...";
        }
        std::cerr << s << "\u2716 " << err << "\n";
        return;
    }
    // Build a compact summary from meta when the tool reports one.
    if (r.meta.count("path") && r.meta["path"].is_string()) {
        std::string p = r.meta["path"].get<std::string>();
        const long start = r.meta.value("start", 1L);
        const long lines = r.meta.value("lines", 1L);
        if (p.size() > 30)
            p = "..." + p.substr(p.size() - 27);
        s += "\u2713 " + p + ":" + std::to_string(start) + "-" + std::to_string(start + lines - 1) +
             " (" + std::to_string(lines) + " lines)";
    } else {
        int lines = 1;
        for (char c : r.output)
            if (c == '\n')
                ++lines;
        s += "\u2713 (" + std::to_string(lines) + " lines)";
    }
    std::cerr << s << "\n";
}

// Approval gate for side-effecting tools (bash). With --yes, grant for the
// session. Otherwise prompt on a TTY; if stdin is not interactive, deny
// (fail-safe: never run shell commands unattended).
std::function<agent::Approval(const std::string&, const agent::json&, const std::string&)>
make_approval_hook(bool auto_approve, bool tty) {
    return [auto_approve, tty](const std::string&, const agent::json&,
                               const std::string& summary) -> agent::Approval {
        if (auto_approve)
            return agent::Approval::AllowSession;
        if (!tty) {
            std::cerr << "[denied] " << summary
                      << "  (approval required; re-run with --yes to allow)\n";
            return agent::Approval::Deny;
        }
        std::cerr << "\n[approval] the agent wants to " << summary << "\n"
                  << "  allow? [y]es once / [a]llow session / [g]rant always / [N]o: "
                  << std::flush;
        std::string line;
        if (!std::getline(std::cin, line) || line.empty())
            return agent::Approval::Deny;
        const char c = static_cast<char>(std::tolower(line[0]));
        if (c == 'y')
            return agent::Approval::AllowOnce;
        if (c == 'a')
            return agent::Approval::AllowSession;
        if (c == 'g')
            return agent::Approval::AlwaysAllow;
        return agent::Approval::Deny;
    };
}

// API-key request (HTTP 401/403, or a keyless key-requiring provider). Prompt on
// a TTY and persist to the active provider's config file so the next run starts
// authenticated; non-TTY headless runs fail closed (never block on stdin).
std::function<std::string(const std::string&)> make_api_key_hook(agent::Config& cfg, bool tty) {
    return [&cfg, tty](const std::string& reason) -> std::string {
        if (!tty) {
            std::cerr << "[auth] " << reason
                      << "  (re-run with --api-key <key> or set it in ~/.config/amber/)\n";
            return "";
        }
        std::cerr << "\n[auth] " << reason << "\n  API key: " << std::flush;
        std::string key;
        if (!std::getline(std::cin, key))
            return "";
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t' || key.back() == '\r' ||
                                key.back() == '\n'))
            key.pop_back();
        if (key.empty())
            return "";
        // Persist to the active provider's <name>.conf (overlays the preset on
        // the next run) and to the global config.
        auto providers = agent::make_default_provider_service(cfg);
        const std::string name = cfg.provider_name.empty() ? "custom" : cfg.provider_name;
        auto existing = providers->find(name);
        agent::Provider p;
        p.name = name;
        p.api_base = cfg.api_base;
        p.api_key = key;
        p.requires_key = true;
        p.default_model = cfg.model;
        p.builtin = existing ? existing->builtin : false;
        providers->save(p);
        cfg.api_key = key;
        cfg.save_global(agent::global_config_path());
        std::cerr << "[auth] key saved for provider '" << name << "'\n";
        return key;
    };
}

// --- Headless host ----------------------------------------------------------

// Everything a headless run needs to exist for its duration, in construction
// order: the plugin runtime is built from the registry, config and workspace,
// and the compression pipeline from the config.
struct CliHost {
    agent::ToolRegistry registry;
    agent::Workspace workspace;
    agent::PluginRuntime plugin_runtime;
    // Declared before the job service so a completion sink can finish its task
    // while the jobs are still being torn down.
    agent::TaskService tasks;
    agent::JobService jobs;
    agent::TodoStore todos;
    agent::ShapeQueue shapes;
    // Declared before the executor so the executor joins its workers before
    // the restricted admission registries are released.
    agent::HostAdmission admission;
    agent::SubAgentExecutor subagents;
    agent::PluginManager plugins;
    agent::HostServices host_services;
    CliUiServices cli_ui;
    // True once a token reached stdout this run: the reply was already shown as
    // it arrived, so printing it again at the end would double the answer.
    bool streamed = false;
    agent::CompressionConfig comp_cfg;
    std::unique_ptr<agent::CompressionGate> gate;
    std::unique_ptr<agent::CompressionStrategy> compressor;
    agent::ExperienceConfig exp_cfg;
    std::unique_ptr<agent::MemoryStore> mem_store;
    std::unique_ptr<agent::MemoryRetriever> retriever;

    CliHost(agent::Config& cfg, bool tty)
        : plugin_runtime(registry, cfg, workspace), tasks(plugin_runtime.events()),
          host_services{&jobs, &todos, &subagents, &cfg.cancel_token, &shapes, &tasks, &admission},
          cli_ui(tty), comp_cfg(agent::load_compression_config(cfg)),
          gate(agent::make_compression_gate(comp_cfg)), compressor(agent::make_compressor()),
          exp_cfg(agent::load_experience_config(cfg)), mem_store(agent::make_memory_store(exp_cfg)),
          retriever(mem_store ? std::make_unique<agent::MemoryRetriever>(*mem_store, exp_cfg)
                              : nullptr) {
        // Tools (including the core set) are plugin contributions now: the tool
        // plugins build them from the host services above.
        subagents.set_config(cfg);
        subagents.set_parallel(cfg.subagent_parallel);
        subagents.set_max(cfg.subagent_max);
        subagents.set_tasks(&tasks);
        subagents.set_artifact_root(agent::task_artifacts_dir(agent::cache_dir()));
        admission.attach(tasks, subagents, registry);
    }
};

// Bring up the plugin runtime — the same one the TUI uses, so a headless run
// gets the same bundled plugins, persisted state and registries.
void start_plugin_runtime(CliHost& host, agent::Config& cfg, bool no_plugins) {
    host.plugins.discover();
    agent::add_bundled_plugins(host.plugin_runtime);
    host.plugin_runtime.add_external(host.plugins);
    // Attach before activating: the tool plugins construct their tools from
    // these services, and every plugin reads the live config, which is the one
    // the whole run uses.
    host.plugin_runtime.attach_host_services(host.host_services);
    // A plugin's questions go to the terminal when there is one; with no TTY
    // there is nobody to ask, so they fail closed rather than block.
    host.plugin_runtime.attach_ui_services(&host.cli_ui);
    host.plugin_runtime.attach_config(cfg);
    if (!no_plugins) {
        host.plugin_runtime.start();
        // Selection ran before plugins registered. A preset field the provider
        // file cannot store is still empty until it is read again here.
        agent::adopt_provider_preset(cfg);
        // The benchmark driver asks the headless host to wait for MCP's
        // auto-connect worker so a scenario's first turn sees the tool set.
        // Interactive hosts keep the non-blocking startup.
        if (const char* wait = std::getenv("AMBER_MCP_WAIT_MS")) {
            const int ms = std::atoi(wait);
            if (ms > 0)
                if (auto* mcp = agent::plugins::mcp_plugin_from(host.plugin_runtime))
                    mcp->wait_ready(ms);
        }
        return;
    }
    // The core tools are plugin contributions, so skipping activation would
    // leave the agent with no tools at all. --no-plugins is meant to skip the
    // plugin tier, not to strip the harness of its built-ins.
    agent::register_default_tools(host.registry, host.jobs, host.todos, cfg.cancel_token,
                                  host.subagents, {&host.plugin_runtime.prompts(), &host.tasks});
}

// The one-shot MCP surfaces read the same plugin a session uses, brought up the
// same way — so they honour the plugin's state (`/set plugin mcp off` takes
// them with it) instead of constructing a second client path. Returns the exit
// code, or -1 when neither surface was requested.
int run_mcp_surfaces(agent::Config& cfg, const CliArgs& args, bool no_plugins) {
    if (!args.mcp_list_only && args.mcp_prompt_server.empty())
        return -1;
    try {
        CliHost host(cfg, isatty(STDIN_FILENO) != 0);
        start_plugin_runtime(host, cfg, no_plugins);
        agent::plugins::McpPlugin* mcp = agent::plugins::mcp_plugin_from(host.plugin_runtime);
        if (!mcp) {
            std::cerr << "error: the mcp plugin is off or unavailable"
                         " (enable it with /set plugin mcp on)\n";
            return 1;
        }
        if (args.mcp_list_only) {
            for (const auto& l : mcp->list_lines())
                std::cout << l << "\n";
            return 0;
        }
        std::string text;
        const std::string err = mcp->prompt_text(args.mcp_prompt_server, args.mcp_prompt_name,
                                                 parse_kv_args(args.mcp_prompt_args), text);
        if (!err.empty()) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << text;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}

void apply_cli_config_overrides(agent::Config& cfg, const CliArgs& args) {
    const CliConfigOverrides& overrides = args.overrides;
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

// The project config is a base layer: a selected provider owns the endpoint
// (load_workspace_defaults), an explicit CLI flag beats the project file, a
// model saved to the global config outranks the project's, and --config plus
// env vars layer on top.
void load_run_config(agent::Config& cfg, const CliArgs& args, const agent::GlobalConfig& global) {
    std::ifstream def("amber.conf");
    if (def)
        cfg.load_workspace_defaults("amber.conf");
    agent::apply_global_model(cfg, global);
    apply_cli_config_overrides(cfg, args);
    // An explicit --config may edit the connection, but a profile name alone
    // would desync the name from the connection; the global config and the
    // project pin are the two paths that select a profile.
    const std::string selected_profile = cfg.profile_name;
    if (!args.config_file.empty())
        cfg.load(args.config_file);
    cfg.profile_name = selected_profile;
    // Existing installs migrate into a `default` profile on first run, from the
    // config files. The environment is applied after: an AMBER_API_KEY is a
    // per-invocation override, not a credential to persist. The CLI does not
    // apply a project's .amber/profile: that is a window/host concern.
    (void)agent::ensure_default_profile(cfg);
    cfg.apply_environment();
}

// Wrap the display hooks with the telemetry sinks. Kept separate from the
// host wiring so the order is explicit: display first, record second.
void attach_telemetry(agent::AgentHooks& hooks, RunTelemetry* telemetry) {
    if (!telemetry)
        return;
    const auto base_call = hooks.on_tool_call;
    hooks.on_tool_call = [base_call, telemetry](const std::string& name, const agent::json& args) {
        if (base_call)
            base_call(name, args);
        telemetry->tool_calls.push_back(
            {{"name", name}, {"args", args}, {"status", "pending"}, {"error", ""}});
    };
    const auto base_result = hooks.on_tool_result;
    hooks.on_tool_result = [base_result, telemetry](const std::string& name,
                                                    const agent::ToolResult& res,
                                                    const agent::json& args) {
        if (base_result)
            base_result(name, res, args);
        for (auto it = telemetry->tool_calls.rbegin(); it != telemetry->tool_calls.rend(); ++it) {
            if ((*it)["name"] == name && (*it)["status"] == "pending") {
                (*it)["status"] = res.ok ? "ok" : "error";
                (*it)["error"] = res.error;
                break;
            }
        }
    };
    hooks.on_compression = [telemetry](const agent::CompressionResult& result) {
        if (result.error.empty())
            ++telemetry->compactions;
    };
    hooks.on_usage = [telemetry](const agent::UsageSample& s) {
        if (s.prompt_tokens > 0)
            telemetry->prompt_tokens += s.prompt_tokens;
        if (s.completion_tokens > 0)
            telemetry->completion_tokens += s.completion_tokens;
        if (s.cache_read_tokens > 0)
            telemetry->cache_read_tokens += s.cache_read_tokens;
        if (s.cache_write_tokens > 0)
            telemetry->cache_write_tokens += s.cache_write_tokens;
    };
}

// The headless hooks, installed in the order the executor needs: set_hooks
// copies, so the sub-agent executor sees the status hook only.
agent::AgentHooks apply_headless_hooks(CliHost& host, agent::Config& cfg, bool auto_approve,
                                       bool tty, RunTelemetry* telemetry) {
    agent::AgentHooks hooks;
    hooks.on_status = hook_status;
    host.subagents.set_hooks(hooks);
    hooks.on_token = [&host](const std::string& t) {
        host.streamed = true;
        hook_token(t);
    };
    hooks.on_reasoning = hook_reasoning;
    hooks.on_tool_call = hook_tool_call;
    hooks.on_tool_result = hook_tool_result;
    hooks.on_approval = make_approval_hook(auto_approve, tty);
    hooks.on_api_key = make_api_key_hook(cfg, tty);
    attach_telemetry(hooks, telemetry);
    return hooks;
}

// A --session id becomes a file name, so it is validated before it reaches the
// store: no separators and no parent-directory component.
bool valid_session_id(const std::string& id) {
    if (id.empty() || id.size() > 96 || id == "." || id == "..")
        return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.';
    });
}

bool load_session_into(agent::IAgent& agent, const std::string& id, std::string& err) {
    if (!valid_session_id(id)) {
        err = "--session needs a name of letters, digits, '-', '_' or '.'";
        return false;
    }
    agent::SessionStore store;
    agent::Session session;
    if (store.load(id, session))
        agent.set_context(std::move(session.messages));
    return true;
}

void save_session(const agent::IAgent& agent, const std::string& id, const agent::Config& cfg) {
    const auto& messages = agent.context().get_all();
    agent::Session session;
    session.id = id;
    session.model = cfg.model;
    session.messages.assign(messages.begin(), messages.end());
    session.derive_title();
    agent::SessionStore store;
    store.save(session);
}

// SIGINT/SIGTERM request the run token instead of killing the process, so the
// turn ends at the same clean boundary as /stop. A lock-free atomic is what a
// signal handler may touch; the token itself is that atomic.
std::atomic<bool>* g_cancel_flag = nullptr;

void cancel_from_signal(int) {
    if (g_cancel_flag)
        g_cancel_flag->store(true, std::memory_order_relaxed);
}

// Record the post-turn snapshot on every exit, including a thrown turn: the
// files the agent changed before failing are exactly what the user needs to
// undo.
class CheckpointAfterTurn {
public:
    CheckpointAfterTurn(agent::CheckpointTurn* turn, std::string prompt)
        : turn_(turn), prompt_(std::move(prompt)) {}
    ~CheckpointAfterTurn() {
        if (turn_)
            turn_->after(prompt_);
    }
    CheckpointAfterTurn(const CheckpointAfterTurn&) = delete;
    CheckpointAfterTurn& operator=(const CheckpointAfterTurn&) = delete;

private:
    agent::CheckpointTurn* turn_;
    std::string prompt_;
};

// One turn on the persistent headless agent. Streamed tokens already reached
// stdout; a buffered reply (or a harness stop) is printed once here.
std::string run_turn(agent::IAgent& agent, CliHost& host, const std::string& prompt,
                     agent::CheckpointTurn* checkpoints) {
    if (checkpoints)
        checkpoints->before();
    CheckpointAfterTurn after(checkpoints, prompt);
    host.streamed = false;
    const std::string reply = agent.run(prompt);
    if (host.streamed)
        std::cout << "\n";
    else
        std::cout << "\n" << reply << "\n";
    return reply;
}

// The one-shot delivery contract. `--wait-tasks` waits for the tasks owned by
// the main conversation; a completion brings one follow-up turn on the same
// context. Without the wait, completions are printed and a still-running task
// is a named exit 3, never a silent drop.
int finish_tasks(agent::Config& cfg, CliHost& host, agent::IAgent& agent, agent::TaskInbox& inbox,
                 int wait_seconds, agent::CheckpointTurn* checkpoints) {
    const agent::JoinResult joined = agent::join_tasks(
        host.tasks, host.plugin_runtime.events(), "cli",
        {std::chrono::seconds(wait_seconds > 0 ? wait_seconds : 0), wait_seconds > 0},
        cfg.cancel_token);
    auto completions = inbox.take("cli");
    std::vector<std::string> ids;
    ids.reserve(completions.size());
    for (const auto& completion : completions)
        ids.push_back(completion.task_id);
    if (!completions.empty()) {
        const std::string digest = agent::format_task_digest(completions);
        if (wait_seconds > 0) {
            std::cerr << "[tasks] " << completions.size()
                      << " completion(s); following up (tasks output <id> for evidence)\n";
            run_turn(agent, host, digest, checkpoints);
        } else {
            std::cerr << digest;
        }
        inbox.ack("cli", ids);
    }
    if (!joined.still_running.empty()) {
        std::cerr << "[tasks] still running (records persisted):";
        for (const auto& id : joined.still_running)
            std::cerr << " " << id;
        std::cerr << "\n";
        return 3;
    }
    return 0;
}

std::int64_t wall_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Attach the durable inventory, restore the previous process's records, prune,
// and seed the inbox. The watch producer is acked through the same hook the TUI
// uses, so a completion is delivered once and its journal agrees.
void restore_cli_tasks(CliHost& host, agent::TaskStore& store, agent::TaskInbox& inbox) {
    host.tasks.attach_store(&store);
    host.tasks.restore_from_store();
    store.prune(wall_now_ms());
    if (auto* watch =
            dynamic_cast<agent::plugins::WatchPlugin*>(host.plugin_runtime.find("watch"))) {
        inbox.set_ack_hook([watch](const agent::TaskCompletion& completion) {
            if (completion.kind == agent::TaskKind::Watch)
                watch->ack(completion.backend_id.empty() ? completion.task_id
                                                         : completion.backend_id);
        });
    }
    inbox.seed_undelivered();
}

// One headless run: the agent gets the plugin runtime's events and prompt
// registry, streams its reply to stdout, and reports failure as an exit code.
// Bind the run to its conversation id: a fresh one per process unless the
// host named a saved session to continue.
bool prepare_cli_agent(agent::Agent& agent, const CliArgs& args, std::string& err) {
    agent.set_owner_id("cli");
    if (args.session.empty()) {
        agent.set_session_id(agent::SessionStore::new_id());
        return true;
    }
    if (!load_session_into(agent, args.session, err))
        return false;
    agent.set_session_id(args.session);
    return true;
}

void install_cancel_handlers(agent::Config& cfg) {
    g_cancel_flag = cfg.cancel_token.flag.get();
    std::signal(SIGINT, cancel_from_signal);
    std::signal(SIGTERM, cancel_from_signal);
}

// Stop between turns: a cancel during --script leaves the remaining prompts
// unsent rather than clearing the token and carrying on.
bool run_prompts(agent::IAgent& agent, CliHost& host, const std::vector<std::string>& prompts,
                 const agent::Config& cfg, RunTelemetry* telemetry,
                 agent::CheckpointTurn* checkpoints) {
    for (const auto& prompt : prompts) {
        const std::string reply = run_turn(agent, host, prompt, checkpoints);
        if (telemetry)
            telemetry->final_text = reply;
        if (cfg.cancel_token.is_requested())
            return true;
    }
    return false;
}

agent::AgentDeps take_cli_deps(CliHost& host) {
    agent::AgentDeps deps;
    deps.compressor = std::move(host.compressor);
    deps.gate = std::move(host.gate);
    deps.memory_store = std::move(host.mem_store);
    deps.retriever = std::move(host.retriever);
    return deps;
}

int finish_cli_run(CliHost& host, agent::Config& cfg, agent::Agent& agent, agent::TaskInbox& inbox,
                   const CliArgs& args, agent::CheckpointTurn* checkpoints) {
    // A cancelled turn skips the task join: the user asked to stop, and a
    // completion that arrives after cancellation must not start another.
    const bool cancelled = cfg.cancel_token.is_requested();
    const int rc =
        cancelled ? 130 : finish_tasks(cfg, host, agent, inbox, args.wait_tasks_s, checkpoints);
    if (!args.session.empty())
        save_session(agent, args.session, cfg);
    g_cancel_flag = nullptr;
    // Join the watch workers before the inventory they finish into is
    // destroyed: the runtime is declared before TaskService, so its destructor
    // would otherwise run after it.
    host.plugin_runtime.shutdown();
    host.tasks.shutdown();
    if (cancelled)
        std::cerr << "cancelled\n";
    return rc;
}

int run_agent_turn(agent::Config& cfg, CliHost& host, const agent::AgentHooks& hooks,
                   const std::vector<std::string>& prompts, const CliArgs& args,
                   RunTelemetry* telemetry) {
    // The headless restart contract. The store is local to the run: a one-shot
    // process attaches it, restores the previous inventory, and marks what is
    // still running on the way out. A hermetic host attaches no store, so bench
    // and probe runs write nothing.
    agent::TaskStore store(agent::Workspace::state_dir(), agent::cache_dir());
    agent::TaskInbox inbox(host.plugin_runtime.events(), host.tasks);
    restore_cli_tasks(host, store, inbox);
    try {
        agent::Agent agent(cfg, host.registry, hooks, take_cli_deps(host));
        agent.policy().init(agent::Workspace::policy_path());
        agent.set_shape_queue(&host.shapes);
        agent.set_events(host.plugin_runtime.events());
        agent.set_prompt_registry(host.plugin_runtime.prompts());
        agent.set_inbox(&inbox);
        std::string session_err;
        if (!prepare_cli_agent(agent, args, session_err)) {
            std::cerr << "error: " << session_err << "\n";
            host.plugin_runtime.shutdown();
            host.tasks.shutdown();
            return 1;
        }
        install_cancel_handlers(cfg);
        const auto snapshot = agent.config_snapshot();
        agent::CheckpointTurn checkpoints(
            agent::Workspace::project_root(), snapshot ? snapshot->session_id : std::string(),
            [](const std::string& line) { std::cerr << line << "\n"; });
        run_prompts(agent, host, prompts, cfg, telemetry, &checkpoints);
        return finish_cli_run(host, cfg, agent, inbox, args, &checkpoints);
    } catch (const std::exception& e) {
        host.plugin_runtime.shutdown();
        host.tasks.shutdown();
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}

// Retention before the turn: a one-shot process has no idle tick, and a detached
// worker would be killed by exit before it finished. A scan is a directory walk,
// and the bounds keep the deletions bounded, so this does not delay the run in
// any way a user can feel.
void prune_logs_before_run(const agent::Config& cfg) {
    const agent::RetentionReport report =
        agent::prune_logs(agent::Workspace::state_dir() + "/logs", cfg.log_retention_policy(),
                          std::time(nullptr), {});
    if (report.removed > 0)
        std::fprintf(stderr, "log retention: removed %zu log file(s)\n", report.removed);
    for (const auto& error : report.errors)
        std::fprintf(stderr, "log retention: %s\n", error.c_str());
}

// The run is over on both paths, so the announcement belongs here rather than at
// one return: a harness waits for the process to say it finished, instead of
// guessing how long a one-shot turn takes on the machine it is running on.
int run_agent_once(agent::Config& cfg, CliHost& host, const agent::AgentHooks& hooks,
                   const std::vector<std::string>& prompts, const CliArgs& args,
                   RunTelemetry* telemetry) {
    prune_logs_before_run(cfg);
    if (telemetry)
        telemetry->prompts = prompts;
    const auto started = std::chrono::steady_clock::now();
    const int rc = run_agent_turn(cfg, host, hooks, prompts, args, telemetry);
    if (telemetry) {
        telemetry->wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        telemetry->exit_code = rc;
        if (!telemetry->out_path.empty())
            write_run_telemetry(telemetry->out_path, *telemetry, cfg);
    }
    agent::announce_exit_ready();
    return rc;
}

} // namespace

// First run with no config: write a commented default so there is a file to
// edit. Never touches an existing config.
void write_default_config_once(const CliArgs& args) {
    if (args.config_file.empty() && agent::ensure_global_config())
        std::cerr << "info: wrote default config to " << agent::global_config_path() << "\n";
}

// A malformed or stale setting falls back to its default; say which one, so a
// legacy config is a visible warning rather than a silent behaviour change.
void report_config_warnings(const agent::Config& cfg) {
    for (const auto& warning : cfg.warnings)
        std::cerr << "config: " << warning << "\n";
}

// The acquisition surface is not an agent run: it needs no model, no plugins
// and no config, so it answers before any of that is loaded. Returns -1 when
// this is an ordinary run.
int run_skills_surface(int argc, char** argv) {
    if (argc <= 1 || std::string(argv[1]) != "skills")
        return -1;
    const std::vector<std::string> args(argv + 2, argv + argc);
    return agent::run_skill_cli(args, std::cout, std::cerr);
}

// The research surface answers before config is loaded: it reads only the
// persisted session under the project state, never a provider.
int run_research_surface(int argc, char** argv) {
    if (argc <= 1 || std::string(argv[1]) != "--research")
        return -1;
    const std::vector<std::string> args(argv + 2, argv + argc);
    return agent::run_research_cli(args, std::cout, std::cerr);
}

int run_support_bundle_surface(int argc, char** argv) {
    if (argc <= 1 || std::string(argv[1]) != "--support-bundle")
        return -1;
    const std::vector<std::string> args(argv + 2, argv + argc);
    return agent::run_support_bundle_cli(args, std::cout, std::cerr, agent::SupportBundleOptions{});
}

// Surfaces that own the whole invocation, each parsing argv itself. They answer
// before any config is loaded, and -1 means this is an ordinary agent run.
int run_subcommands(int argc, char** argv) {
    if (const int rc = run_support_bundle_surface(argc, argv); rc >= 0)
        return rc;
    if (const int rc = run_update_surface(argc, argv); rc >= 0)
        return rc;
    if (const int rc = run_research_surface(argc, argv); rc >= 0)
        return rc;
    return run_skills_surface(argc, argv);
}

bool enable_requested_plugins(CliHost& host, const std::vector<std::string>& ids) {
    for (const std::string& id : ids) {
        if (!host.plugin_runtime.set_state(id, true)) {
            std::cerr << "error: unknown plugin: " << id << "\n";
            return false;
        }
    }
    return true;
}

int run_configured(agent::Config& cfg, CliArgs& args, const agent::GlobalConfig& global,
                   const char* argv0) {
    load_run_config(cfg, args, global);
    agent::secure_private_state_async();
    if (const int rc = run_mcp_surfaces(cfg, args, args.no_plugins); rc >= 0)
        return rc;
    detect_model(cfg);
    if (!validate_config(cfg))
        return 2;
    std::vector<std::string> prompts;
    if (!read_prompts(args, prompts))
        return 1;
    resolve_prompt_paths(cfg, argv0);
    if (!check_bootstrap_files(cfg, argv0))
        return 2;

    const bool tty = isatty(STDIN_FILENO) != 0;
    CliHost host(cfg, tty);
    RunTelemetry telemetry;
    telemetry.out_path = args.json_out;
    const agent::AgentHooks hooks =
        apply_headless_hooks(host, cfg, args.auto_approve, tty, &telemetry);
    start_plugin_runtime(host, cfg, args.no_plugins);
    if (!enable_requested_plugins(host, args.enable_plugins))
        return 1;
    // --mcp-connect attaches one server to THIS session before the run: the
    // connect is the run's, not a second client's.
    if (!args.mcp_connect_name.empty()) {
        agent::plugins::McpPlugin* mcp = agent::plugins::mcp_plugin_from(host.plugin_runtime);
        if (!mcp) {
            std::cerr << "error: the mcp plugin is off or unavailable"
                         " (enable it with /set plugin mcp on)\n";
            return 1;
        }
        const std::string err = mcp->connect(args.mcp_connect_name);
        if (!err.empty()) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
    }
    return run_agent_once(cfg, host, hooks, prompts, args, &telemetry);
}

int main(int argc, char** argv) try {
    if (const int rc = run_subcommands(argc, argv); rc >= 0)
        return rc;

    agent::Config cfg;
    CliArgs args;
    const agent::GlobalConfig global = agent::apply_global_selection(cfg);
    write_default_config_once(args);
    report_config_warnings(cfg);
    if (std::optional<int> rc = parse_args(argc, argv, cfg, args))
        return *rc;
    report_config_warnings(cfg);
    return run_configured(cfg, args, global, argv[0]);
} catch (const std::exception& e) {
    std::cerr << "fatal: " << e.what() << "\n";
    return 1;
}
