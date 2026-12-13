
#ifndef AGENT_CONFIG_H
#define AGENT_CONFIG_H

#include <cstdint>
#include <string>

#include "agent/log_retention.h"
#include <map>
#include <vector>
#include "agent/process.h"

namespace agent {

// Operational mode: controls tool availability, approval policy, and
// orchestration depth. Switchable at runtime via /mode.
enum class AgentMode : std::uint8_t { Read, Write, Yolo };

// The single cycle used by shortcuts and UI affordances. The permission engine
// keeps reading the mode from Config; callers publish the result through the
// agent so the approval gate and the status snapshot change together.
constexpr AgentMode next_mode(AgentMode mode) noexcept {
    switch (mode) {
    case AgentMode::Read:
        return AgentMode::Write;
    case AgentMode::Write:
        return AgentMode::Yolo;
    case AgentMode::Yolo:
        return AgentMode::Read;
    }
    return AgentMode::Write;
}

// How an OpenAI-compatible provider accepts a reasoning level. The listing (or
// a documented family fallback) names the shape; the request builder never
// guesses it from a model id.
enum class ReasoningWire : std::uint8_t {
    None,
    Effort,               // top-level `reasoning_effort`
    ReasoningObject,      // `reasoning: { "effort": ... }`
    GeminiThinkingConfig, // `generationConfig.thinkingConfig`
};

// How a provider expresses "off". `Unsupported` is a model that cannot disable
// reasoning; `Omit` is a provider whose listing named no off shape, so the
// request stays conservative.
enum class ReasoningOff : std::uint8_t {
    Omit,
    Unsupported,
    ReasoningDisabled,
    EffortNone,
    ThinkingDisabled,
};

// One model's advertised reasoning contract, carried from the catalogue through
// ServerInfo/ModelCapabilities to the request builder and the UI. `adaptive`,
// `legacy`, `disabled_ok` and `between_tools_ok` describe the Anthropic
// Messages shapes; the remaining fields describe the OpenAI-compatible shapes.
struct ReasoningContract {
    bool supported = false;
    bool mandatory = false;       // reasoning cannot be disabled
    bool default_enabled = false; // provider's default when no request field is sent
    // The listing named an effort control (levels, a default, or a legacy
    // supported_parameters flag). A model that only says "reasoning: supported"
    // has no level dial; sending one would be a guess.
    bool effort_levels = false;
    bool adaptive = false;         // Anthropic: thinking.type=adaptive + output_config.effort
    bool legacy = false;           // Anthropic: thinking.type=enabled + budget_tokens
    bool disabled_ok = false;      // Anthropic: thinking.type=disabled accepted
    bool between_tools_ok = false; // Anthropic: thinking.type=between_tools accepted
    std::vector<std::string> efforts;
    std::string default_effort;
    ReasoningWire wire = ReasoningWire::None;
    ReasoningOff off = ReasoningOff::Omit;
    // How a tool turn echoes its chain of thought back. `echo_details` replays
    // the provider's structured reasoning_details array; otherwise `echo_field`
    // names the assistant-message field (reasoning_content, reasoning, ...).
    std::string echo_field;
    bool echo_details = false;
    bool require_echo = false;

    bool operator==(const ReasoningContract& other) const noexcept {
        return supported == other.supported && mandatory == other.mandatory &&
               default_enabled == other.default_enabled && effort_levels == other.effort_levels &&
               adaptive == other.adaptive && legacy == other.legacy &&
               disabled_ok == other.disabled_ok && between_tools_ok == other.between_tools_ok &&
               efforts == other.efforts && default_effort == other.default_effort &&
               wire == other.wire && off == other.off && echo_field == other.echo_field &&
               echo_details == other.echo_details && require_echo == other.require_echo;
    }
    bool operator!=(const ReasoningContract& other) const noexcept { return !(*this == other); }
};

// Why `api_base` cannot address an endpoint, or an empty string when it can.
// One check for every writer and reader of a connection: the provider form, the
// provider file, and Config::validate() must agree, or a value one of them
// accepts reaches curl and comes back as "URL using bad/illegal format or
// missing URL" with nothing naming the culprit.
std::string api_base_error(const std::string& api_base);

// Runtime configuration for the harness. Sourced from command-line flags,
// environment variables, and global/project config files.
// The library layer is intentionally free of any UI concerns.
struct Config {
    std::string provider_name = "custom";
    // The named connection (/profile) this config was resolved from. "default"
    // is the implicit profile every existing install migrates into; the name is
    // metadata, and the connection fields below are the truth.
    std::string profile_name = "default";
    // Wire-protocol selector: resolves to a Dialect implementation
    // (make_dialect). Set from the provider's capabilities on selection;
    // "openai" covers every OpenAI-compatible endpoint.
    std::string flavor = "openai";
    // A provider may require a stable conversation id on every request (the
    // OpenCode Go gateway's x-opencode-session). The provider names the header;
    // the host supplies the id from the window/session it owns. Runtime only,
    // never persisted: an id belongs to a conversation, not to a config file.
    std::string session_header;
    std::string session_id;
    std::string api_base = "http://localhost:8000/v1";
    std::string api_key; // required for managed providers
    std::string model = "gpt-4o-mini";
    std::string system_prompt_path; // markdown file
    std::string tools_prompt_path;  // markdown file advertising tools
    std::string git_prompt_path;    // markdown file for git workflow

    // Explicit override for a provider's balance readout, read by the provider
    // plugin that offers one (kilocode's account token, for instance). Empty
    // means "use my own convention" — the plugin decides what that is.
    std::string kilo_balance_token;

    // Show the active provider's wallet on the status bar. A display
    // preference, not a per-provider setting: bar space is global, and the
    // wallet follows whichever provider is active.
    bool wallet_enabled = true;

    // Prepare a git worktree workspace for each new chat window. On by default
    // in a repository: two windows then build and commit in their own working
    // copies instead of fighting over one. /window new noworkdir skips it for
    // a single window; the workspace lives under $TMPDIR and holds uncommitted
    // work only until it is committed.
    bool worktree_auto = true;
    int max_tool_iterations = 100;
    long max_wall_ms = 0; // 0 = unlimited; loop deadline (engine-enforced)
    double temperature = 0.2;
    size_t max_tokens = 16384;
    bool stream = true;             // use SSE streaming when supported
    bool subagent_parallel = false; // workers run concurrently (env AMBER_SUBAGENT_PARALLEL)
    int subagent_max = 1;           // max concurrent workers (env AMBER_SUBAGENT_MAX)
    // Background work viewers: off | agents | jobs | all. The default opens a
    // tab for each new job, sub-agent and watch without stealing focus, and
    // closes it on completion unless it was focused.
    std::string work_auto_attach = "all";
    // Payload cap for one tool result at the context boundary (env
    // AMBER_MAX_TOOL_RESULT_BYTES). Oversized output keeps both ends with a
    // marker that reports the omitted bytes, so one long read cannot dominate
    // the context or be re-sent whole every turn.
    int max_tool_result_bytes = 32 * 1024;
    // Inject the compression-produced session brief into the post-compression
    // prompt (env AMBER_SESSION_BRIEF, default on). The release validation
    // needs a controlled with/without A/B: compression still extracts the
    // brief, this gates only what reaches the model.
    bool session_brief = true;

    // Agent mode: controls tool availability and approval policy.
    //   read  — only observation tools (search, grep, read); writes disallowed
    //   write — all tools available, all auto-approved within the workspace
    //   yolo  — all tools, auto-approve, full system access
    // The default is yolo. The mode is persisted in the project settings file
    // and restored on restart, so a deliberate change survives a process.
    AgentMode mode = AgentMode::Yolo;

    // Thinking / reasoning control for Qwen-style models served with a native
    // jinja chat template (llama.cpp --jinja). The template exposes an
    // enable_thinking kwarg (and an optional thinking_budget token cap) which we
    // pass through chat_template_kwargs.
    //   thinking: "on" | "off" | "auto"
    //     on   -> enable_thinking = true
    //     off  -> enable_thinking = false
    //     auto -> send nothing, let the template/server decide
    std::string thinking = "auto";
    // Soft cap on thinking tokens; <=0 means "unset" (no thinking_budget sent).
    int thinking_budget = -1;
    bool show_reasoning = true;     // render thinking live in the UI
    std::string ui_theme = "amber"; // amber|modern|high-contrast|monochrome
    std::string ui_glyphs = "auto"; // auto|unicode|ascii
    std::string ui_motion = "full"; // full|reduced

    // Multi-line prompt composer (Ctrl+J / Shift+Enter inserts a newline). Off
    // keeps the input a single line, flattening pasted line breaks to spaces.
    bool input_multiline = true;
    // Rows the composer grows to before it scrolls internally.
    int input_max_lines = 8;

    // Model context window (n_ctx) in tokens. Used by UIs to render a
    // context-usage gauge (prompt_tokens vs this). Auto-detected from the
    // server's /v1/models endpoint on startup unless set explicitly. <=0 means
    // "unknown / auto" and hides the gauge. Env: AMBER_CONTEXT.
    int context_size = 0;

    // The server's loaded window for the active model (n_ctx), 0 when unknown.
    // Runtime only and never persisted: merge_server_info() records it, and the
    // effective context budget may not exceed it. A provider default is a
    // fallback for a listing that says nothing, not a licence to overrun the
    // window the server actually allocated.
    int context_limit = 0;

    // Provider-level default context_size, loaded from the provider preset file
    // (~/.config/amber/providers/<name>.conf). Does NOT set context_explicit,
    // so server auto-detect and manual user overrides still win. 0 means no
    // provider-level default.
    int default_context_size = 0;

    // Set true when model / context_size were provided explicitly (config file,
    // env, or CLI flag). Startup auto-detection only fills values that were NOT
    // set explicitly, so the user always wins.
    bool model_explicit = false;
    bool context_explicit = false;

    // Set true when api_base came from a selected provider's definition
    // (apply_selection, i.e. ~/.config/amber/providers/<name>.conf) rather than
    // from a config file or a default. A workspace amber.conf is a base layer,
    // so load_workspace_defaults() keeps this endpoint: a checkout that pins a
    // local server cannot redirect `/set provider`'s traffic to it.
    bool api_base_from_provider = false;

    // The configured reasoning level. The active model's contract decides the
    // accepted levels and the wire field; "off" maps to the provider's own
    // disable shape, and a model that cannot disable reasoning keeps its
    // default instead of receiving a field it rejects.
    std::string reasoning_effort = "off";

    // The active model's advertised capabilities, derived from the listing and
    // never persisted. model_max_output = 0 / empty reasoning contract / empty
    // params mean the provider did not advertise them: the request stays
    // conservative.
    int model_max_output = 0;
    std::vector<std::string> model_supported_parameters;
    // The reasoning contract the listing advertised. Empty/false means the
    // provider did not say: the request stays conservative rather than guessing
    // a thinking shape the model may reject.
    std::string model_line;
    ReasoningContract model_reasoning;
    // Output verbosity the listing advertised (levels and default). Read-only
    // capability: amber does not send a verbosity field it has not been shown.
    std::string model_verbosity;
    std::vector<std::string> model_verbosity_levels;
    // "responses" when the active model has no chat-completions API. The
    // request then goes to model_api_base (the listing's base) or api_base.
    // Runtime only: a model pick derives it, a provider switch clears it.
    std::string model_api;
    std::string model_api_base;

    // Conversation / telemetry log. When non-empty, the agent appends one JSON
    // object per event (JSON Lines) to this path. Supports a literal "{ts}"
    // placeholder, expanded to a start-of-session unix timestamp. Empty = off.
    std::string log_path;

    // Debug log. When non-empty, LLMClient dumps raw HTTP request bodies, raw
    // SSE bytes, HTTP status, and any transport/parse errors here. Verbose;
    // intended for diagnosing streaming/crash issues. Supports "{ts}". Off when
    // empty. Env: AMBER_DEBUG.
    std::string debug_log;

    // Diagnostics switch, off by default. When on, the non-session logs are
    // written: the error journal (app failures and recovered errors) and, with
    // debug_log empty, a raw HTTP/SSE dump. When off, every diagnostic path
    // costs one bool test — no formatting, no file, nothing on disk. The
    // per-session transcript is deliberately NOT gated: nothing the agent saw
    // is ever lost. Env: AMBER_DEBUG_ON.
    bool debug = false;

    // Real token usage from the last LLM call (usage.prompt_tokens), set by
    // Agent after each chat_once. Used by the compression gate instead of
    // the character-based estimate when >= 0. -1 means "not yet known".
    long prompt_tokens_used = -1;

    // Provider prompt-cache lifetime for protocols that take explicit cache
    // breakpoints (Anthropic Messages). "5m" is the protocol default, "1h" is
    // the extended lifetime (a higher cache-write price), "off" disables
    // breakpoints entirely. Dialects that cache automatically ignore it.
    // Persisted globally with the provider selection: it is a property of the
    // account and the model, not of the project.
    std::string prompt_cache_ttl = "5m";

    // Cache diagnostics. On, every request carries
    // `diagnostics.previous_message_id`, the id of the last response, and the
    // provider names the first tier that diverged (system/tools/messages/model)
    // instead of leaving a zero read unexplained. Off by default: it adds a
    // request field a proxy may reject. Env: AMBER_CACHE_DIAG.
    bool cache_diagnostics = false;

    // Global cache scope: `scope: "global"` on the explicit breakpoints plus
    // the `prompt-caching-scope-2026-01-05` beta. This is the shape Claude Code
    // sends, and the one that keeps working through a gateway that does not pin
    // every request to one upstream identity. On by default; `session` is the
    // narrowing value, for a proxy that rejects the field.
    bool cache_global_scope = true;

    // The previous response id, owned by the client and never persisted. Empty
    // means the first turn: the request opts in with `previous_message_id: null`.
    std::string previous_response_id;

    // Detection toggles (BitchX-style /set detection namespace).
    //   loop:      tool-loop and text-loop detectors; when off the model runs
    //              until max_tool_iterations or a natural stop. Default off.
    //   duplicate: find_duplicate_call in dispatch; when off the model may
    //              repeat the exact same tool call across turns. Default off.
    bool detection_loop = false;
    bool detection_duplicate = false;

    // Context compression settings. An unset field (explicit flag false)
    // keeps the pipeline default; an explicit 0 disables the gate.
    double compression_threshold = 0.0;
    bool compression_threshold_explicit = false;
    // Counts MESSAGES (tool results included), not user turns; the name is
    // historical. A history at 90%+ of the window bypasses the floor.
    int compression_min_turns = 0;
    bool compression_min_turns_explicit = false;
    int compression_cooldown_turns = 0;
    bool compression_cooldown_turns_explicit = false;
    // Post-compression target as a percentage of the context window (default
    // 10): compression keeps reducing (archiving older core turns) until the
    // output is ~target_pct of context_size. Number of most-recent user
    // prompts carried over verbatim (default 10) to continue the active task.
    int compression_target_pct = 0;
    bool compression_target_pct_explicit = false;
    int compression_keep_last_prompts = 0;
    bool compression_keep_last_prompts_explicit = false;

    // Log retention, in the units the command tree speaks: days and megabytes.
    // 0 means unset, which keeps the policy default; the settable ranges are
    // 1..3650 days and 1..1048576 MB.
    int log_retention_days = 0;
    int log_max_mb = 0;

    // The effective policy: the values above when set, the defaults otherwise.
    RetentionPolicy log_retention_policy() const;

    // Current LLM-call counter, updated by Agent after each chat_once. Used for
    // per-call pacing (memory freshness); the compression cooldown uses
    // user_turn_counter instead, because one tool-using turn is many calls.
    mutable size_t turn_counter = 0;
    // Real user prompts in this session, updated by Agent when a prompt is
    // pushed. The compression cooldown is expressed in these: a long
    // tool-using turn must not expire it.
    mutable size_t user_turn_counter = 0;

    // Master switch for the permission/approval system in Write mode.
    // When off, gated tools run without prompting (pre-policy behavior).
    bool policy_approval = true;

    // Cancellation token shared by the Agent, HTTP transport, and tools.
    // Requesting cancellation (TUI Esc or /stop) sets this flag; long-running
    // operations poll it and abort cooperatively. Copies share the same flag.
    CancellationToken cancel_token;

    // Experience / memory settings. 0 means "use default".
    bool experience_enabled = true;
    std::string experience_store_path;
    int experience_max_memories = 0;
    int experience_max_skills = 0;
    double experience_decay_rate = 0.0;
    int experience_promote_threshold = 0;

    // Authored-skill system settings. 0 means "use default" for the budgets.
    // skills_interop gates scanning of .claude/skills and .codex/skills.
    bool skills_interop = false;
    int skills_max_discovery = 0;
    int skills_body_budget_tokens = 0;
    // Acquisition settings (docs/spec/skills/skill-acquisition.md §7).
    // `skills_index` is "skills.sh", "none" or an http(s) base URL.
    std::string skills_index = "skills.sh";
    std::string skills_install_scope = "project"; // project | global
    bool skills_review_required = true;
    bool skills_audit_required = false;
    bool skills_update_review = true;
    // manual | daily | never. `daily` throttles once the check cache lands
    // (#407); until then it behaves like manual, and the docs say so.
    std::string skills_update_check = "manual";
    std::string skills_index_token_env = "SKILLS_SH_TOKEN";
    std::string skills_github_token_env = "GITHUB_TOKEN";

    // Load from a simple KEY=VALUE config file, then overlay env vars
    // (AMBER_API_BASE, AMBER_API_KEY, AMBER_MODEL, ...).
    void load(const std::string& path);

    // Load a workspace `amber.conf` as a *base* layer: it supplies the keys
    // nothing above it set. The endpoint a selected provider resolved survives,
    // so a project file cannot redirect a selected provider's traffic; with no
    // provider selected the file's api_base IS the endpoint, so local
    // development against a project-local server keeps working.
    void load_workspace_defaults(const std::string& path);

    // Non-fatal parse problems encountered by load() (one bad numeric value
    // skips that key with its default, never the whole file).
    std::vector<std::string> warnings;
    void apply_environment();

    // Persist the LLM provider settings (api_base, api_key, model) to a global
    // config file. Provider settings live globally because they are not project-
    // specific. Returns false if unwritable.
    bool save_global(const std::string& path) const;

    // Persist only the project-local (non-LLM-provider) settings to a KEY=VALUE
    // file. LLM provider settings (api_base, api_key, model, context_size) are
    // intentionally omitted so they stay in the global config and are not
    // duplicated into a project-local file. Returns false if unwritable.
    bool save_settings(const std::string& path) const;

    // Validate the resolved configuration. Returns a list of human-readable
    // problems; an empty vector means the config is usable. UIs decide how to
    // surface these (abort with a message, warn, etc.). Kept UI-free here.
    std::vector<std::string> validate() const;

    // Where the raw HTTP/SSE dump goes. An explicitly configured debug_log wins
    // (the advanced escape hatch); otherwise diagnostics on means a derived path
    // under the project's state dir, and diagnostics off means nothing is
    // written at all.
    std::string debug_dump_path() const;
};

// Path to the global config file (~/.config/amber/config). Used by the CLI
// and TUI to load/store LLM provider settings across all projects.
std::string global_config_path();

// Directory holding global amber state (~/.config/amber, or $XDG_CONFIG_HOME/amber).
std::string global_config_dir();

// Directory for regenerable data (model catalogues): $XDG_CACHE_HOME/amber,
// else ~/.cache/amber. The XDG spec puts caches here rather than in the config
// tree, and nothing here is worth backing up or migrating: a lost cache is a
// re-fetch.
std::string cache_dir();

// The user's home directory. $HOME when it is a sane absolute path, else the
// passwd entry. $HOME unset is a broken environment, not a reason to write
// into the current directory: the old ".amber" fallback put the GLOBAL config
// inside the workspace-local .amber, so running amber from two projects
// appeared to move the provider files.
std::string user_home_dir();

// Create the global config file with commented defaults on first run so a
// fresh install has a file to edit instead of silently running bare defaults.
// Never overwrites an existing file; returns true when a file was written.
bool ensure_global_config();

} // namespace agent

#endif // AGENT_CONFIG_H
