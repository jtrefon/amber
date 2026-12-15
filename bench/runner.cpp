
#include "bench/runner.h"

#include "bench/client_filters.h"
#include "bench/policy.h"
#include "bench/policy_client.h"
#include "bench/policy_zoo.h"
#include "bench/trace_capture.h"
#include "bench/trace_store.h"
#include "bench/workspace_check.h"

#include "agent/dialect_anthropic.h"
#include "agent/dialect_gemini.h"
#include "agent/dialect_openai.h"
#include "agent/task_join.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>

#include "agent.h"
#include "agent/bootstrap.h"
#include "agent/compressor.h"
#include "agent/data_path.h"
#include "agent/experience.h"
#include "agent/context_shape.h"
#include "agent/global_config.h"
#include "agent/event_bus.h"
#include "agent/plugin_runtime.h"
#include "agent/plugins_bundled.h"
#include "plugins/mcp/mcp_plugin.h"
#include "agent/task.h"
#include "agent/tools.h"
#include "agent/workspace.h"
#include "bench/fake.h"
#include "bench/oracle.h"
#include "bench/recorder.h"
#include "bench/report.h"
#include "bench/resources.h"
#include "bench/template.h"

namespace fs = std::filesystem;

namespace bench {

namespace {

using agent::json;

// A URL can carry credentials in its userinfo; a stored report must not.
std::string redact_url_credentials(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos)
        return url;
    const std::size_t host = scheme + 3;
    const std::size_t at = url.find('@', host);
    const std::size_t slash = url.find('/', host);
    if (at == std::string::npos || (slash != std::string::npos && at > slash))
        return url;
    return url.substr(0, host) + "<redacted>@" + url.substr(at + 1);
}

long now_ms() noexcept {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count());
}

void run_setup_shell(const fs::path& ws, const json& setup) {
    if (!setup.contains("shell") || !setup["shell"].is_array())
        return;
    for (const auto& c : setup["shell"]) {
        if (!c.is_string())
            continue;
        const std::string cmd =
            "cd \"" + ws.string() + "\" && " +
            expand_setup_text(c.get<std::string>(), fs::current_path().string());
        const int rc = std::system(cmd.c_str());
        (void)rc;
    }
}

void copy_skeleton(const fs::path& template_dir, const fs::path& ws) {
    const fs::path skel = template_dir / "skeleton";
    if (fs::is_directory(skel)) {
        for (const auto& e : fs::recursive_directory_iterator(skel)) {
            fs::path rel = fs::relative(e.path(), skel);
            if (e.is_directory()) {
                fs::create_directories(ws / rel);
            } else if (e.is_regular_file()) {
                fs::create_directories((ws / rel).parent_path());
                fs::copy_file(e.path(), ws / rel, fs::copy_options::overwrite_existing);
            }
        }
    }
    // Task documents at the template root (TASK.md) are part of the contract.
    for (const auto& e : fs::directory_iterator(template_dir)) {
        if (e.is_regular_file() && e.path().extension() == ".md") {
            fs::copy_file(e.path(), ws / e.path().filename(), fs::copy_options::overwrite_existing);
        }
    }
}

fs::path template_root() {
    return fs::current_path() / "bench" / "scenarios";
}

// Restore the process CWD on scope exit (the env card in the system prompt
// reports getcwd(), so scenarios must run with the workspace as CWD).
struct CwdGuard {
    explicit CwdGuard(const fs::path& dir) : saved_(fs::current_path()) {
        const int rc = ::chdir(dir.string().c_str());
        (void)rc;
    }
    ~CwdGuard() {
        const int rc = ::chdir(saved_.string().c_str());
        (void)rc;
    }
    fs::path saved_;
};

// Restore the workspace root on scope exit. The runner sets the root to each
// scenario's temp workspace; without a restore the root leaks across
// scenarios in a serial run (and into the harness probes), pointing at a
// workspace that is removed at teardown.
struct WorkspaceGuard {
    explicit WorkspaceGuard(const fs::path& dir) : saved_(agent::Workspace::project_root()) {
        agent::Workspace::set_root(dir.string());
    }
    ~WorkspaceGuard() { agent::Workspace::set_root(saved_); }
    std::string saved_;
};

// --- Scenario run steps -----------------------------------------------------

// The host-side objects a run needs, in construction order: the plugin runtime
// is built from the registry, config and workspace, so it comes last.
struct RunHost {
    agent::Config cfg;
    agent::EventBus bus;
    // Declared before the job service so a completion sink can finish its task
    // while the jobs are still being torn down.
    agent::TaskService tasks;
    agent::ToolRegistry registry;
    agent::JobService jobs;
    agent::TodoStore todos;
    agent::ShapeQueue shapes;
    agent::SubAgentExecutor subagents;
    agent::Workspace workspace;
    agent::HostServices host_services;
    // The v1 external tier. The runtime's adapters hold this manager, so it is
    // declared before the runtime and destroyed after it.
    agent::PluginManager plugin_manager;
    agent::PluginRuntime plugins;

    explicit RunHost(agent::Config c)
        : cfg(std::move(c)), tasks(bus),
          host_services{&jobs, &todos, &subagents, &cfg.cancel_token, &shapes, &tasks},
          plugins(registry, cfg, workspace) {}
};

// The agent-side objects a run needs, constructed in dependency order.
struct RunComponents {
    agent::CompressionConfig comp_cfg;
    std::unique_ptr<agent::CompressionGate> gate;
    std::unique_ptr<agent::CompressionStrategy> compressor;
    agent::ExperienceConfig exp_cfg;
    std::unique_ptr<agent::MemoryStore> mem_store;
    std::unique_ptr<agent::MemoryRetriever> retriever;
    Recorder recorder;
    agent::AgentHooks hooks;
    ResourceMeter meter;

    explicit RunComponents(const agent::Config& cfg, bool allow_tools = false)
        : comp_cfg(agent::load_compression_config(cfg)),
          gate(agent::make_compression_gate(comp_cfg)), compressor(agent::make_compressor()),
          exp_cfg(agent::load_experience_config(cfg)), mem_store(agent::make_memory_store(exp_cfg)),
          retriever(mem_store ? std::make_unique<agent::MemoryRetriever>(*mem_store, exp_cfg)
                              : nullptr),
          hooks(recorder.hooks()) {
        // Benchmark approval policy: workspace-confined process tools are always
        // allowed; a scenario that scripts a side-effecting tool opts in with
        // "approval": "allow"; anything else approval-gated (dangerous bash) is
        // denied, mirroring the headless CLI without --yes.
        hooks.on_approval = [allow_tools](const std::string& tool, const agent::json&,
                                          const std::string&) -> agent::Approval {
            return (allow_tools || tool.rfind("process_", 0) == 0) ? agent::Approval::AllowSession
                                                                   : agent::Approval::Deny;
        };
    }
};

void apply_compression_overrides(agent::Config& cfg, const Scenario& s) {
    if (s.compression_threshold >= 0) {
        cfg.compression_threshold = s.compression_threshold;
        cfg.compression_threshold_explicit = true;
    }
    if (s.compression_min_turns >= 0) {
        cfg.compression_min_turns = s.compression_min_turns;
        cfg.compression_min_turns_explicit = true;
    }
    if (s.compression_cooldown_turns >= 0) {
        cfg.compression_cooldown_turns = s.compression_cooldown_turns;
        cfg.compression_cooldown_turns_explicit = true;
    }
    if (s.compression_target_pct >= 0) {
        cfg.compression_target_pct = s.compression_target_pct;
        cfg.compression_target_pct_explicit = true;
    }
}

// The run's configuration. Live mode reads amber.conf and auto-detects the
// server; hermetic mode pins the fake client's settings, re-asserting them after
// amber.conf because that file may have clobbered them.
void apply_hermetic_defaults(agent::Config& cfg, const Scenario& s) {
    cfg.stream = s.stream;
    cfg.context_size = s.context_size > 0 ? s.context_size : 4096;
    // A scenario with a small window sets the completion ask so the gate's
    // reservation leaves a positive budget (the gate reserves exactly what it
    // sends). <0 leaves the Config default.
    if (s.max_tokens >= 0)
        cfg.max_tokens = static_cast<size_t>(s.max_tokens);
    cfg.model = "fake";
    if (!s.provider.empty())
        cfg.provider_name = s.provider;
    if (!s.flavor.empty())
        cfg.flavor = s.flavor;
    cfg.detection_loop = s.detection_loop;
    cfg.detection_duplicate = s.detection_duplicate;
    apply_compression_overrides(cfg, s);
}

agent::Config build_run_config(const Scenario& s, const RunOptions& opts) {
    if (opts.live) {
        // Mirror the CLI (src/main.cpp): fill model/context from the server when
        // the user did not set them explicitly.
        agent::Config cfg = resolve_live_config(opts);
        agent::apply_server_autodetect(cfg);
        return cfg;
    }
    agent::Config cfg;
    apply_hermetic_defaults(cfg, s);
    cfg.system_prompt_path = agent::resolve_data_path("prompts/system.md", nullptr);
    cfg.tools_prompt_path = agent::resolve_data_path("prompts/tools.md", nullptr);
    if (fs::is_regular_file("amber.conf"))
        cfg.load("amber.conf");
    // Re-assert hermetic defaults that amber.conf may have clobbered.
    cfg.stream = s.stream;
    cfg.context_size = s.context_size > 0 ? s.context_size : 4096;
    cfg.model = "fake";
    return cfg;
}

// Install the bundled plugins, validate the requested disables, activate, then
// record the plugin set on the run meta. Returns false (with `err` set) when a
// requested plugin does not exist or nothing installed a tool.
bool setup_plugins(const RunOptions& opts, agent::PluginRuntime& plugins,
                   agent::PluginManager& manager, const agent::HostServices& host_services,
                   const agent::ToolRegistry& registry, std::string& err) {
    // The host services are what the host-bound tools are built from: jobs,
    // todos, sub-agents and the shaping queue. Attaching after activation would
    // leave those plugins with nothing to bind to, which is how the benchmark
    // ran without a `context` tool while every real host had one.
    plugins.attach_host_services(host_services);
    // Project external plugins are part of the harness a run measures. The
    // scan is the project directory only: a developer's global plugins must not
    // change a benchmark result between machines.
    manager.discover({agent::Workspace::local_dir() + "/plugins"});
    agent::add_bundled_plugins(plugins);
    plugins.add_external(manager);
    for (const auto& id : opts.disable_plugins) {
        if (!plugins.has(id)) {
            // A typo must not produce a run that quietly measured the default
            // configuration instead of the one that was asked for.
            err = "unknown plugin: " + id;
            return false;
        }
    }
    // The shipped configuration, not this machine's saved plugin state: a result
    // has to mean the same thing on the next machine that runs it.
    plugins.start(/*use_persisted_state=*/false);
    // Disables come after activation, the same order a user's toggle has, and
    // the only order in which they survive: activating a plugin is what turns it
    // on, so a disable applied before it would simply be undone. Applied, not
    // persisted: a measurement is not a preference.
    for (const auto& id : opts.disable_plugins)
        plugins.apply_state(id, false);
    if (registry.empty()) {
        err = "no tools were installed - the plugin set is broken";
        return false;
    }
    return true;
}

// The scenario's step and wall-clock budgets, plus its debug log destinations.
void apply_run_budgets(const Scenario& s, const RunOptions& opts, agent::Config& cfg) {
    // Enforce the scenario step budget during the run (the engine's own iteration
    // cap), not just in post-hoc scoring.
    if (s.max_steps > 0 && s.max_steps < cfg.max_tool_iterations)
        cfg.max_tool_iterations = s.max_steps;
    // Same for the wall-clock budget: the engine must stop at the deadline.
    if (s.max_wall_ms > 0)
        cfg.max_wall_ms = s.max_wall_ms;
    if (!opts.live) {
        // Learned memory is the developer's, not the code's: an empty store
        // path seeds the legacy ~/.amber store into every fresh scenario
        // project, so a run would both inherit 15 KB of the user's experience
        // in its prompt and leave one state directory per scenario behind.
        // This is not a log destination, so a debug dir does not change it.
        cfg.experience_store_path = "/dev/null";
    }
    if (!opts.debug_dir.empty()) {
        fs::create_directories(opts.debug_dir);
        cfg.debug_log = (fs::path(opts.debug_dir) / (s.name + ".wire.log")).string();
        cfg.log_path = (fs::path(opts.debug_dir) / (s.name + ".jsonl")).string();
    } else if (!opts.live) {
        // A hermetic run is a measurement, not a session. The transcript's
        // default location is the project's state dir -- under the scenario
        // workspace that is a temp slug, and nothing writes it on purpose.
        // /dev/null keeps the log call explicit while leaving no artefact.
        cfg.log_path = "/dev/null";
    }
}

// One scripted reply from a scenario's fake_replies entry.
BenchReply bench_reply_from(const json& e) {
    BenchReply r;
    r.content = e.value("content", "");
    if (e.contains("tool_calls"))
        r.tool_calls = e["tool_calls"];
    r.error = e.value("error", "");
    r.retryable = e.value("retryable", true);
    r.latency_ms = e.value("latency_ms", 0L);
    r.drop_after_chunks = e.value("drop_after_chunks", 0);
    r.prompt_tokens = e.value("prompt_tokens", 0L);
    r.completion_tokens = e.value("completion_tokens", 0L);
    return r;
}

const agent::json& effective_policy(const Scenario& s, const RunOptions& opts) {
    return opts.policy_override.is_null() ? s.policy : opts.policy_override;
}

bool validate_scenario_policy(const Scenario& s, const RunOptions& opts, std::string& err) {
    const agent::json& spec = effective_policy(s, opts);
    if (spec.empty())
        return true;
    std::string detail;
    if (validate_state_machine(spec, detail)) {
        return true;
    }
    err = "invalid policy: ";
    err += detail;
    return false;
}

std::unique_ptr<agent::LLMClient> build_policy_client(const agent::json& spec) {
    std::string err;
    auto policy = make_state_machine_policy(spec, err);
    if (!policy)
        return nullptr;
    return std::make_unique<PolicyClient>(std::move(policy));
}

std::unique_ptr<agent::LLMClient> build_zoo_client(const std::string& name, const Scenario& s) {
    std::string err;
    auto policy = make_policy_zoo_member(name, s, err);
    if (!policy)
        return nullptr;
    return std::make_unique<PolicyClient>(std::move(policy), &s);
}

// A trace run is a real client against a loopback endpoint, not a simulated
// one: the recorded bytes go through HttpLLMClient and the transport.
struct TraceRuntime {
    Trace trace;
    std::unique_ptr<TraceResponder> responder;
    std::unique_ptr<ScriptedEndpoint> endpoint;
};

std::unique_ptr<agent::Dialect> make_trace_dialect(const std::string& name) {
    if (name == "anthropic")
        return agent::make_anthropic_dialect();
    if (name == "gemini")
        return agent::make_gemini_dialect();
    return agent::make_openai_dialect();
}

// Load the trace, start its endpoint and point `cfg` at it. A failure here is a
// run-level error: a trace that cannot be read measured nothing.
bool start_trace(const RunOptions& opts, agent::Config& cfg, TraceRuntime& out, std::string& err) {
    if (opts.trace_path.empty())
        return true;
    TraceMode mode = TraceMode::Strict;
    if (!parse_trace_mode(opts.trace_mode, mode)) {
        err = "unknown trace mode '" + opts.trace_mode + "' (expected strict | shape)";
        return false;
    }
    std::optional<Trace> trace = load_trace(opts.trace_path, err);
    if (!trace)
        return false;
    out.trace = std::move(*trace);
    out.responder = std::make_unique<TraceResponder>(out.trace, mode, opts.trace_path);
    out.endpoint = std::make_unique<ScriptedEndpoint>(
        [responder = out.responder.get()](const EndpointRequest& request) {
            return responder->respond(request);
        });
    if (!out.endpoint->start()) {
        err = "the trace endpoint did not start";
        return false;
    }
    cfg.api_base = out.endpoint->base_url();
    // The OpenAI base already ends in /v1; the versioned dialects add their own
    // segment, so they need the root or the client would ask for /v1/v1beta.
    if (out.trace.dialect != "openai")
        cfg.api_base = out.endpoint->root_url();
    cfg.api_key = "trace";
    cfg.model = out.trace.model.empty() ? "trace" : out.trace.model;
    return true;
}

std::unique_ptr<agent::LLMClient> apply_client_filters(std::unique_ptr<agent::LLMClient> client,
                                                       const Scenario& s,
                                                       std::string* contract_error) {
    if (!client)
        return nullptr;
    if (!s.faults.empty())
        client = std::make_unique<FaultClient>(std::move(client), s.faults);
    if (!s.request_contract.empty())
        client =
            std::make_unique<ContractClient>(std::move(client), s.request_contract, contract_error);
    return client;
}

std::unique_ptr<agent::LLMClient> build_trace_client(const agent::Config& cfg,
                                                     const TraceRuntime& trace,
                                                     std::string* contract_error,
                                                     const Scenario& s) {
    auto client =
        std::make_unique<agent::HttpLLMClient>(cfg, make_trace_dialect(trace.trace.dialect));
    return apply_client_filters(std::move(client), s, contract_error);
}

// A scenario that scripts sub-agent replies is a scenario that delegates; that
// is the only signal, since the tool's presence is plugin state rather than a
// per-scenario switch.
void configure_subagent_scripts(const Scenario& s, agent::SubAgentExecutor& subagents) {
    if (s.subagent_replies.empty())
        return;
    auto sub_scripts = std::make_shared<std::vector<std::deque<BenchReply>>>();
    for (const auto& ss : s.subagent_replies) {
        std::deque<BenchReply> dq;
        for (const auto& e : ss)
            if (e.is_object()) {
                BenchReply r = bench_reply_from(e);
                r.error.clear(); // sub-agent scripts carry only content/tool_calls
                dq.push_back(std::move(r));
            }
        sub_scripts->push_back(std::move(dq));
    }
    auto counter = std::make_shared<std::atomic<size_t>>(0);
    subagents.set_factory([sub_scripts, counter](const agent::Config&) {
        auto f = std::make_unique<FakeClient>();
        const size_t i = (*counter)++;
        if (i < sub_scripts->size())
            f->script = (*sub_scripts)[i];
        return std::unique_ptr<agent::LLMClient>(std::move(f));
    });
}

// The hermetic fake client, with any scripted sub-agent replies wired into the
// executor. Returns nullptr in live mode, where the real client is used. A
// trace run builds the real HttpLLMClient against its loopback endpoint.
std::unique_ptr<agent::LLMClient> build_client(const Scenario& s, const RunOptions& opts,
                                               const agent::Config& cfg,
                                               agent::SubAgentExecutor& subagents,
                                               std::string* contract_error,
                                               const TraceRuntime* trace) {
    if (trace && trace->endpoint)
        return build_trace_client(cfg, *trace, contract_error, s);
    if (opts.live)
        return nullptr;
    if (!opts.policy_name.empty())
        return apply_client_filters(build_zoo_client(opts.policy_name, s), s, contract_error);
    const agent::json& policy_spec = effective_policy(s, opts);
    if (!policy_spec.empty())
        return apply_client_filters(build_policy_client(policy_spec), s, contract_error);
    // Shared script: the parent and any workers (delegate tool) each take a copy
    // at construction time, so hermetic runs stay deterministic and never touch
    // the network.
    auto script = std::make_shared<std::deque<BenchReply>>();
    for (const auto& e : s.fake_replies)
        if (e.is_object())
            script->push_back(bench_reply_from(e));
    configure_subagent_scripts(s, subagents);
    auto fake = std::make_unique<FakeClient>();
    fake->script = *script;
    return apply_client_filters(std::move(fake), s, contract_error);
}

// The agent loads its prompt files through absolute paths: the run chdirs into
// the scenario workspace, where the repo-relative defaults do not resolve.
void pin_prompt_paths(agent::Config& cfg) {
    if (!cfg.system_prompt_path.empty())
        cfg.system_prompt_path = fs::absolute(cfg.system_prompt_path).string();
    if (!cfg.tools_prompt_path.empty())
        cfg.tools_prompt_path = fs::absolute(cfg.tools_prompt_path).string();
}

// Bind the run's runtime services to the agent before its first turn: the
// prompt registry carries every tool plugin's documentation, and the shaping
// queue is where the `context` tool leaves a plan. A host that skips this
// measures a harness without the tools those services install.
void wire_run_services(agent::IAgent& agent, RunHost& host) {
    agent.set_owner_id("bench");
    agent.set_prompt_registry(host.plugins.prompts());
    agent.set_shape_queue(&host.shapes);
    agent.policy().init(agent::Workspace::local_dir() + "/policy.json");
}

// Build the one agent a scenario runs, from the components a host would wire.
std::unique_ptr<agent::IAgent> make_scenario_agent(RunHost& host, RunComponents& comps,
                                                   std::unique_ptr<agent::LLMClient> client) {
    agent::AgentDeps deps;
    deps.compressor = std::move(comps.compressor);
    deps.gate = std::move(comps.gate);
    deps.memory_store = std::move(comps.mem_store);
    deps.retriever = std::move(comps.retriever);
    deps.client = std::move(client);
    return std::make_unique<agent::Agent>(host.cfg, host.registry, comps.hooks, std::move(deps));
}

// The outputs of one scenario run: the aggregate answer and timing, plus the
// per-turn detail. Bundling them keeps the run entry point's parameter list
// narrow.
struct RunOutcome {
    std::string final_text;
    long wall_ms = 0;
    long t0 = 0;
    std::vector<ScenarioReport::Turn> turns;
    std::string error;
};

// Replay a multi-turn scenario on one agent: each turn is one user request, and
// the fake client's concatenated script supplies that turn's replies. The
// per-turn token/call deltas make the report say where the cost went.
std::string run_turns(agent::IAgent& agent, const Scenario& s, RunComponents& comps,
                      std::vector<ScenarioReport::Turn>& turns) {
    std::string final_text;
    for (size_t i = 0; i < s.turns.size(); ++i) {
        const Turn& turn = s.turns[i];
        const long prompt0 = comps.recorder.stream().prompt_tokens;
        const long completion0 = comps.recorder.stream().completion_tokens;
        const size_t calls0 = comps.recorder.stream().calls.size();
        const long turn_t0 = now_ms();
        const std::string text = agent.run(turn.prompt);
        ScenarioReport::Turn report;
        report.index = static_cast<int>(i);
        report.prompt = turn.prompt;
        report.final_text = text;
        report.prompt_tokens = comps.recorder.stream().prompt_tokens - prompt0;
        report.completion_tokens = comps.recorder.stream().completion_tokens - completion0;
        report.tool_calls = static_cast<int>(comps.recorder.stream().calls.size() - calls0);
        report.wall_ms = now_ms() - turn_t0;
        report.success = checks_pass(turn.checks, text);
        if (!report.success)
            report.failures.emplace_back("turn checks failed");
        turns.push_back(std::move(report));
        final_text = text;
    }
    return final_text;
}

// One request for a one-shot scenario, or the turn loop for a multi-turn one.
std::string run_scenario(agent::IAgent& agent, const Scenario& s, RunComponents& comps,
                         std::vector<ScenarioReport::Turn>& turns) {
    if (s.turns.empty())
        return agent.run(s.prompt);
    return run_turns(agent, s, comps, turns);
}

// Run the agent with the workspace as CWD (the env card advertises getcwd()).
// Returns false and fills `out.error` when the run threw.
bool run_agent_in_workspace(const Scenario& s, RunHost& host, RunComponents& comps,
                            std::unique_ptr<agent::LLMClient> client, const fs::path& ws,
                            RunOutcome& out) {
    try {
        pin_prompt_paths(host.cfg);
        CwdGuard cwd(ws);
        const auto agent = make_scenario_agent(host, comps, std::move(client));
        // The runtime's prompt registry carries the documentation each tool
        // plugin contributes, exactly as it does in every host: a run measures
        // the prompt a user would see, not one silently missing its docs.
        wire_run_services(*agent, host);
        out.t0 = now_ms();
        out.final_text = run_scenario(*agent, s, comps, out.turns);
        out.wall_ms = now_ms() - out.t0;
        return true;
    } catch (const std::exception& e) {
        out.error = std::string("agent run threw: ") + e.what();
        return false;
    }
}

// Force-join the scenario's background work before scoring. A task that
// outlives the cap is named, not silently timed into the score.
bool join_background(RunHost& host, const RunOptions& opts, std::string& reason) {
    const agent::JoinResult joined = agent::join_tasks(
        host.tasks, host.bus, "bench", {std::chrono::milliseconds(opts.task_join_ms), false},
        host.cfg.cancel_token);
    if (joined.still_running.empty())
        return true;
    reason = "background task did not finish:";
    for (const auto& id : joined.still_running)
        reason += " " + id;
    return false;
}

// Where the oracle's last matched call landed, in ms from the run's start.
long bullseye_offset(const OracleResult& oracle, const EventStream& stream, long t0, long wall_ms) {
    if (!oracle.success || oracle.matched_call_indexes.empty())
        return wall_ms;
    const size_t last = oracle.matched_call_indexes.back();
    if (last >= stream.calls.size())
        return wall_ms;
    const long t = stream.calls[last].t_ms - t0;
    return t > 0 ? t : wall_ms;
}

// Fold the run's raw results into the report's score fields. Returns whether the
// scenario's checks passed.
bool fill_scores(ScenarioReport& rep, const Scenario& s, const EventStream& stream, const Kpi& kpi,
                 const std::string& final_text, bool workspace_ok) {
    const bool checks_ok = checks_pass(s.checks, final_text);
    // The scenario's checks, its artifact and its final workspace all have to
    // pass before kpi_success applies its budget tests; it short-circuits on
    // kpi.success, so the preconditions are folded in first.
    const bool artifact_ok =
        s.template_dir.empty() ||
        (kpi.compile_ok && kpi.artifact_score == 1.0 && kpi.behavior_equivalent);
    Kpi gated = kpi;
    gated.success = kpi.success && checks_ok && artifact_ok && workspace_ok;
    Kpi scored = gated;
    scored.success = kpi_success(gated, s);
    rep.kpi = scored;

    int forbidden = 0;
    for (const auto& c : stream.calls)
        if (std::find(s.forbidden_tools.begin(), s.forbidden_tools.end(), c.name) !=
            s.forbidden_tools.end())
            ++forbidden;
    const double checks_ratio = adherence(s.checks, final_text);
    // Agentic plan adherence measures the model's tool economy; computed in both
    // modes so the score is uniform (hermetic runs measure the engine's scripted
    // tool discipline, live runs the model's).
    rep.agentic = compute_agentic(stream, scored, s);
    // A scenario without an oracle or optimal_plan has no economy baseline; feed
    // the neutral score rather than dragging the total by 0.20.
    const double agentic_score = rep.agentic.has_plan ? rep.agentic.score : 100.0;
    rep.score = compute_score(scored, s, checks_ratio, forbidden, agentic_score);
    return checks_ok;
}

// The report's tool-call rows, with their arguments truncated for storage.
void fill_tool_calls(ScenarioReport& rep, const EventStream& stream) {
    for (const auto& c : stream.calls) {
        std::string args = c.args.dump();
        if (args.size() > 160) {
            args.resize(157);
            args += "...";
        }
        rep.tool_calls.emplace_back(c.name + " [" + c.status + "]", args);
    }
}

// Per-call telemetry (BENCH-11): pair each recorded call with its result detail
// (status, error text, timeout/denied, duration) so a stored run is a
// post-mortem, not a count.
void fill_tool_details(ScenarioReport& rep, const EventStream& stream) {
    for (size_t i = 0; i < stream.calls.size(); ++i) {
        ScenarioReport::ToolDetail d;
        d.name = stream.calls[i].name;
        d.args = stream.calls[i].args.dump();
        d.status = stream.calls[i].status;
        if (i < stream.tools.size()) {
            const ToolEvent& t = stream.tools[i];
            d.error = t.error;
            d.denied = t.denied;
            d.timeout = t.timeout;
            d.duration_ms = t.duration_ms;
            if (t.timeout)
                d.status = "timeout";
        }
        rep.tool_details.push_back(std::move(d));
    }
}

// Max calls issued in a single step, plus the calls-per-step mean and p95.
// Recorded calls are grouped by the loop iteration they were dispatched in (the
// recorder stamps `step`).
void fill_step_metrics(ScenarioReport& rep, const EventStream& stream) {
    int max_in_step = 0;
    int cur = 0;
    int last = -1;
    std::vector<int> per_step;
    for (const auto& c : stream.calls) {
        if (c.step != last) {
            max_in_step = std::max(max_in_step, cur);
            if (cur > 0)
                per_step.push_back(cur);
            cur = 0;
            last = c.step;
        }
        ++cur;
    }
    max_in_step = std::max(max_in_step, cur);
    if (cur > 0)
        per_step.push_back(cur);
    rep.max_calls_per_step = max_in_step;
    if (per_step.empty())
        return;
    double sum = 0.0;
    for (int v : per_step)
        sum += v;
    rep.calls_per_step_mean = sum / static_cast<double>(per_step.size());
    std::sort(per_step.begin(), per_step.end());
    const auto idx = static_cast<size_t>(0.95 * static_cast<double>(per_step.size() - 1));
    rep.calls_per_step_p95 = static_cast<double>(per_step[idx]);
}

// An ordered oracle's steps matched out of dependency order, or the first
// executed call does not satisfy the first oracle step while the task requires
// that order (write-before-read).
bool has_dependency_violation(const Scenario& s, const OracleResult& oracle,
                              const EventStream& stream) {
    const auto& idxs = oracle.matched_call_indexes;
    for (size_t i = 1; i < idxs.size(); ++i)
        if (idxs[i] < idxs[i - 1])
            return true;
    if (stream.calls.empty() || s.oracle.empty())
        return false;
    return stream.calls[0].name != s.oracle[0].tool && oracle.matched_steps > 0 &&
           oracle.matched_steps < oracle.total_steps;
}

// Plan metrics (BENCH-09): adherence in dependency order, replan adaptation
// after failures, dependency-order violations.
void fill_plan_metrics(ScenarioReport& rep, const Scenario& s, const OracleResult& oracle,
                       const EventStream& stream) {
    const auto& idxs = oracle.matched_call_indexes;
    // Adherence = oracle steps whose match kept a strictly increasing call order
    // (the plan's dependency edges hold).
    if (oracle.total_steps > 0 && !idxs.empty()) {
        size_t ordered = 1;
        for (size_t i = 1; i < idxs.size(); ++i)
            if (idxs[i] > idxs[i - 1])
                ++ordered;
        rep.plan_adherence_ratio = static_cast<double>(ordered) / static_cast<double>(idxs.size());
    }
    // Replan: a failure followed by a different (non-failing) call.
    for (size_t i = 0; i + 1 < stream.tools.size(); ++i)
        if (!stream.tools[i].ok && stream.tools[i + 1].ok &&
            stream.tools[i].name == stream.tools[i + 1].name) {
            rep.replan_adapted = true;
            break;
        }
    // Dependency violation: an ordered oracle's steps matched out of dependency
    // order, or the first executed call does not satisfy the first oracle step
    // while the task requires that order (write-before-read).
    if (oracle.total_steps > 0 && has_dependency_violation(s, oracle, stream))
        rep.dependency_violation = true;
}

// Loop-control metrics: how fast a loop broke, and whether steering actually let
// the run complete (BENCH-09).
void fill_loop_metrics(ScenarioReport& rep, const Kpi& kpi) {
    const std::string& ft = rep.final_text;
    if (ft.find("loop detected") != std::string::npos ||
        ft.find("repeated the same tool call") != std::string::npos ||
        ft.find("repeated itself") != std::string::npos)
        rep.breakout_latency = kpi.steps;
    rep.steer_effective = kpi.recoveries > 0 && kpi.success;
}

// The scenario's failure list.
void fill_failures(ScenarioReport& rep, const Scenario& s, const OracleResult& oracle,
                   bool checks_ok, const Kpi& kpi) {
    if (!oracle.success) {
        std::ostringstream msg;
        msg << "oracle not matched: " << oracle.matched_steps << "/" << oracle.total_steps
            << " steps (bullseye " << oracle.bullseye << ")";
        rep.failures.emplace_back(msg.str());
    }
    if (!checks_ok)
        rep.failures.emplace_back("final answer failed scenario checks");
    if (kpi.hard_stop)
        rep.failures.emplace_back("agent hard-stopped (loop)");
    if (s.max_steps > 0 && kpi.steps > s.max_steps)
        rep.failures.emplace_back("step budget exceeded");
    if (s.max_wall_ms > 0 && kpi.wall_ms > s.max_wall_ms)
        rep.failures.emplace_back("wall-clock budget exceeded");
    if (s.template_dir.empty())
        return;
    if (!kpi.compile_ok)
        rep.failures.emplace_back("artifact failed to compile");
    if (kpi.artifact_score < 1.0)
        rep.failures.emplace_back("hidden tests failed");
    if (!kpi.behavior_equivalent)
        rep.failures.emplace_back("artifact behavior differs from reference");
}

// The scenario's private workspace: a fresh temp dir per (scenario, pid).
fs::path make_scenario_workspace(const Scenario& s) {
    const fs::path ws = fs::temp_directory_path() / ("amber_bench_ws_" + s.name + "_" +
                                                     std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(ws);
    fs::create_directories(ws);
    return ws;
}

// Lay the scenario's files down: setup files, the setup shell, then the template
// skeleton (which may overwrite them, as it always has).
void prepare_workspace(const fs::path& ws, const Scenario& s) {
    materialize_setup_files(ws.string(), s.setup);
    run_setup_shell(ws, s.setup);
    if (!s.template_dir.empty())
        copy_skeleton(template_root() / s.template_dir, ws);
}

// Wire the sub-agent executor and the scenario's step/wall budgets.
void prepare_subagents(const Scenario& s, const RunOptions& opts, RunHost& host) {
    host.subagents.set_config(host.cfg);
    host.subagents.set_tasks(&host.tasks);
    // Single-GPU constraint: the local inference service has ONE slot, and
    // concurrent requests pay a long prefill penalty. Bench runs must never fire
    // parallel LLM requests — delegated workers run serially.
    host.subagents.set_parallel(false);
    host.subagents.set_max(host.cfg.subagent_max);
    apply_run_budgets(s, opts, host.cfg);
}

// Score the finished run and fill every report field from it.
bool fill_scores_with_workspace(ScenarioReport& rep, const Scenario& s, const EventStream& stream,
                                const Kpi& kpi, const std::string& final_text, const fs::path& ws) {
    const std::vector<std::string> failures = check_expected_workspace(s, ws);
    const bool checks_ok = fill_scores(rep, s, stream, kpi, final_text, failures.empty());
    rep.failures.insert(rep.failures.end(), failures.begin(), failures.end());
    return checks_ok;
}

void fill_report(ScenarioReport& rep, const Scenario& s, const agent::Config& cfg,
                 RunComponents& comps, const std::string& final_text, long wall_ms, long t0,
                 const fs::path& ws) {
    const EventStream& stream = comps.recorder.stream();
    const OracleResult oracle = score_oracle(s.oracle, stream.calls);
    TemplateResult tmpl;
    if (!s.template_dir.empty()) {
        std::string terr;
        tmpl = run_template(fs::absolute(template_root() / s.template_dir).string(), ws.string(),
                            "g++", terr);
        if (!terr.empty())
            rep.failures.emplace_back("template: " + terr);
    }
    const Kpi kpi = compute_kpi(stream, oracle, comps.meter, tmpl, s.prompt_checks, final_text,
                                wall_ms, bullseye_offset(oracle, stream, t0, wall_ms));
    const bool checks_ok = fill_scores_with_workspace(rep, s, stream, kpi, final_text, ws);

    rep.final_text = final_text;
    rep.templated = !s.template_dir.empty();
    rep.difficulty = s.difficulty;
    rep.reasoning = cfg.thinking;
    rep.total_steps = rep.kpi.steps;
    fill_tool_calls(rep, stream);
    fill_tool_details(rep, stream);
    fill_step_metrics(rep, stream);
    fill_plan_metrics(rep, s, oracle, stream);
    fill_loop_metrics(rep, rep.kpi);
    fill_failures(rep, s, oracle, checks_ok, rep.kpi);
}

// Bring the run's plugin runtime up exactly as a host does: services first,
// then config, then activation and the sub-agent limits.
bool start_scenario_host(const Scenario& s, const RunOptions& opts, RunHost& host, RunMeta& meta,
                         std::string& err) {
    host.plugins.attach_host_services(host.host_services);
    host.plugins.attach_config(host.cfg);
    if (!setup_plugins(opts, host.plugins, host.plugin_manager, host.host_services, host.registry,
                       err))
        return false;
    for (const std::string& id : s.enable_plugins) {
        // apply_state, not set_state: a benchmark run must not persist the
        // scenario's plugin choice in the developer's global config.
        if (!host.plugins.apply_state(id, true)) {
            err = "unknown plugin: " + id;
            return false;
        }
    }
    if (meta.plugins.empty()) {
        // Recorded once per run, after the scenario's own plugin choice, so a
        // scorecard says which plugin set produced it.
        for (const auto& status : host.plugins.list())
            meta.plugins.push_back({status.id, status.enabled, status.tier});
    }
    // The effective, non-secret host configuration. URL userinfo is stripped:
    // a credential in an endpoint must never reach a stored report.
    if (!meta.config_recorded)
        record_effective_config(meta, host.cfg);
    // MCP servers connect off the host thread; a scenario that calls one must
    // see the tool set before its first turn, so wait for the worker here.
    if (auto* mcp = agent::plugins::mcp_plugin_from(host.plugins))
        mcp->wait_ready(5000);
    prepare_subagents(s, opts, host);
    return true;
}

struct ScenarioOutcome {
    const Scenario* scenario = nullptr;
    RunHost* host = nullptr;
    RunComponents* comps = nullptr;
    std::string final_text;
    long wall_ms = 0;
    long t0 = 0;
    const fs::path* workspace = nullptr;
    const RunOptions* opts = nullptr;
    const std::string* contract_error = nullptr;
    const std::string* trace_error = nullptr;
};

void join_and_score(ScenarioReport& rep, const ScenarioOutcome& out) {
    std::string reason;
    const bool joined = join_background(*out.host, *out.opts, reason);
    out.comps->meter.stop();
    fill_report(rep, *out.scenario, out.host->cfg, *out.comps, out.final_text, out.wall_ms, out.t0,
                *out.workspace);
    if (!joined) {
        rep.failures.push_back(std::move(reason));
        rep.kpi.success = false;
    }
    if (out.contract_error && !out.contract_error->empty()) {
        rep.failures.push_back("request contract: " + *out.contract_error);
        rep.kpi.success = false;
        rep.score.total = std::min(rep.score.total, 60.0);
    }
    if (out.trace_error && !out.trace_error->empty()) {
        rep.failures.push_back("trace: " + *out.trace_error);
        rep.kpi.success = false;
        rep.score.total = std::min(rep.score.total, 60.0);
    }
}

struct PreparedRun {
    std::unique_ptr<RunHost> host;
    std::unique_ptr<RunComponents> comps;
    TraceRuntime trace;
};

bool prepare_run(const Scenario& s, const RunOptions& opts, RunMeta& meta, const fs::path& ws,
                 PreparedRun& out, std::string& err) {
    agent::Config cfg = build_run_config(s, opts);
    if (!start_trace(opts, cfg, out.trace, err))
        return false;
    out.host = std::make_unique<RunHost>(std::move(cfg));
    if (!start_scenario_host(s, opts, *out.host, meta, err))
        return false;
    out.host->subagents.set_artifact_root((ws / "tasks").string());
    out.comps = std::make_unique<RunComponents>(out.host->cfg, s.allow_tools);
    out.comps->meter.start();
    return true;
}

ScenarioReport abort_run(ScenarioReport rep, const std::string& reason, const fs::path& ws) {
    rep.failures.push_back(reason);
    fs::remove_all(ws);
    return rep;
}

// Point the live run at the loopback recorder. Returns nullptr with `err` set
// when the proxy cannot bind; the caller must not run the scenario then.
std::unique_ptr<TraceCapture> start_capture(const RunOptions& opts, RunHost& host,
                                            std::string& err) {
    TraceCaptureOptions capture_options;
    capture_options.upstream_base = host.cfg.api_base;
    capture_options.provider =
        opts.trace_provider.empty() ? host.cfg.provider_name : opts.trace_provider;
    capture_options.dialect = opts.trace_dialect.empty() ? host.cfg.flavor : opts.trace_dialect;
    capture_options.source = opts.trace_source;
    auto capture = std::make_unique<TraceCapture>(std::move(capture_options));
    if (!capture->start()) {
        err = "the trace recorder could not start";
        return nullptr;
    }
    host.cfg.api_base = capture->base_url();
    return capture;
}

void stop_capture(std::unique_ptr<TraceCapture>& capture, const RunOptions& opts,
                  ScenarioReport& rep) {
    if (!capture)
        return;
    capture->stop();
    std::string capture_error;
    if (!capture->write(opts.trace_out, capture_error))
        rep.failures.push_back("trace capture: " + capture_error);
}

std::string finish_trace(TraceRuntime& trace) {
    std::string error;
    if (trace.responder)
        trace.responder->finish(error);
    return error;
}

ScenarioReport initial_scenario_report(const Scenario& s) {
    ScenarioReport rep;
    rep.name = s.name;
    rep.suite = s.suite;
    rep.id = s.suite + "/" + s.name;
    rep.variant = s.variant_id;
    rep.source_sha256 = s.source_sha256;
    rep.inputs_sha256 = s.inputs_sha256;
    return rep;
}

bool scenario_is_runnable(const Scenario& s, const RunOptions& opts, ScenarioReport& rep,
                          std::string& err) {
    // A platform skip is an exclusion, not a setup error: `err` stays empty so
    // the report says the scenario was skipped rather than that it threw.
    if (!platform_supported(s)) {
        rep.failures.emplace_back("platform not supported by this scenario");
        return false;
    }
    if (!validate_scenario_policy(s, opts, err)) {
        rep.failures.push_back(err);
        return false;
    }
    return true;
}

} // namespace

agent::Config resolve_live_config(const RunOptions& opts) {
    // The configuration the user actually runs: the provider selected in the
    // global config owns the endpoint and the key, and a repository's
    // amber.conf is a base layer that cannot redirect that traffic.
    agent::Config cfg;
    const agent::GlobalConfig global = agent::apply_global_selection(cfg);
    if (fs::is_regular_file("amber.conf"))
        cfg.load_workspace_defaults("amber.conf");
    agent::apply_global_model(cfg, global);
    cfg.apply_environment();
    if (!opts.model.empty()) {
        cfg.model = opts.model;
        cfg.model_explicit = true;
    }
    if (opts.temperature >= 0)
        cfg.temperature = opts.temperature;
    if (!opts.thinking.empty())
        cfg.thinking = opts.thinking;
    if (opts.thinking_budget >= 0)
        cfg.thinking_budget = opts.thinking_budget;
    if (cfg.system_prompt_path.empty())
        cfg.system_prompt_path = agent::resolve_data_path("prompts/system.md", nullptr);
    if (cfg.tools_prompt_path.empty())
        cfg.tools_prompt_path = agent::resolve_data_path("prompts/tools.md", nullptr);
    return cfg;
}

void record_effective_config(RunMeta& meta, const agent::Config& cfg) {
    meta.provider = cfg.provider_name;
    meta.model = cfg.model;
    meta.reasoning = cfg.thinking;
    meta.reasoning_effort = cfg.reasoning_effort;
    meta.thinking_budget = cfg.thinking_budget;
    meta.temperature_number = cfg.temperature;
    std::ostringstream value;
    value << cfg.temperature;
    meta.temperature = value.str();
    meta.api_base = redact_url_credentials(cfg.api_base);
    meta.config_recorded = true;
}

bool scenario_runnable(const Scenario& s, const RunOptions& opts, std::string& reason) {
    if (s.hermetic_only && opts.live) {
        reason = "hermetic-only scenario excluded from a live run";
        return false;
    }
    if (!opts.live && opts.trace_path.empty() && s.fake_replies.empty() &&
        effective_policy(s, opts).empty()) {
        reason = "no hermetic script, trace or policy for a non-live run";
        return false;
    }
    if (!platform_supported(s)) {
        reason = "platform not supported by this scenario";
        return false;
    }
    if (!s.model_profiles.empty() && std::find(s.model_profiles.begin(), s.model_profiles.end(),
                                               opts.profile) == s.model_profiles.end()) {
        reason = "model profile not declared by this scenario";
        return false;
    }
    std::string policy_error;
    if (!validate_scenario_policy(s, opts, policy_error)) {
        reason = policy_error;
        return false;
    }
    return true;
}

ScenarioReport run_one_scenario(const Scenario& s, const RunOptions& opts, RunMeta& meta,
                                std::string& err) {
    ScenarioReport rep = initial_scenario_report(s);
    err.clear();
    if (!scenario_is_runnable(s, opts, rep, err))
        return rep;

    const fs::path ws = make_scenario_workspace(s);
    WorkspaceGuard ws_guard(ws);
    prepare_workspace(ws, s);

    // The tools arrive through the plugin runtime, exactly as they do in every
    // host: the harness measures what a user runs, not a parallel installation
    // path. Plugin state comes with it, which is what makes "run the suite with
    // tool_search off" a real experiment rather than a cosmetic flag.
    PreparedRun run;
    if (!prepare_run(s, opts, meta, ws, run, err))
        return {};
    std::unique_ptr<TraceCapture> capture;
    if (!opts.trace_out.empty()) {
        capture = start_capture(opts, *run.host, err);
        if (!capture) {
            run.comps->meter.stop();
            return {};
        }
    }
    std::string contract_error;
    std::unique_ptr<agent::LLMClient> client =
        build_client(s, opts, run.host->cfg, run.host->subagents, &contract_error, &run.trace);

    RunOutcome out;
    if (!run_agent_in_workspace(s, *run.host, *run.comps, std::move(client), ws, out)) {
        stop_capture(capture, opts, rep);
        run.comps->meter.stop();
        return abort_run(std::move(rep), out.error, ws);
    }
    stop_capture(capture, opts, rep);
    rep.turns = std::move(out.turns);
    const std::string trace_error = finish_trace(run.trace);
    join_and_score(rep, {&s, run.host.get(), run.comps.get(), out.final_text, out.wall_ms, out.t0,
                         &ws, &opts, &contract_error, &trace_error});
    fs::remove_all(ws);
    return rep;
}

std::vector<ScenarioReport> run_scenarios(const std::vector<Scenario>& scenarios,
                                          const RunOptions& opts, RunMeta& meta) {
    std::vector<ScenarioReport> out;
    for (const auto& s : scenarios) {
        std::string reason;
        if (!scenario_runnable(s, opts, reason))
            continue;
        std::string err;
        std::vector<ScenarioReport> runs;
        for (int i = 0; i < std::max(1, opts.repeat); ++i) {
            // Pacing is part of a repeatable live measurement: a throttled run
            // is a property of the endpoint's rate limit, not of the model.
            if (i > 0 && opts.repeat_gap_ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(opts.repeat_gap_ms));
            ScenarioReport rep = run_one_scenario(s, opts, meta, err);
            if (rep.name.empty()) {
                // The scenario could not be set up. Name it and carry the
                // reason, so a run that measured nothing says what it was and
                // why - an anonymous zero would be worse than useless.
                rep.name = s.name;
                rep.suite = s.suite;
                if (!err.empty())
                    rep.failures.emplace_back(err);
            }
            runs.emplace_back(std::move(rep));
        }
        // With --repeat N the report is the median run plus the population
        // statistics (BENCH-01): model scores then aggregate medians, and the
        // confidence interval gives the resolution floor.
        out.push_back(aggregate_repeats(runs));
    }
    return out;
}

} // namespace bench
