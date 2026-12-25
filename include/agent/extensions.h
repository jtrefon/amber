#ifndef AGENT_EXTENSIONS_H
#define AGENT_EXTENSIONS_H

// Contribution registries (spec §4).
//
// Each registry is a narrow interface with one job, and every accepted
// contribution is tagged with its owner (the plugin id) so the runtime's
// ledger can remove exactly what a plugin added and nothing else. Nothing here
// is a rendering concern: the host pulls from these registries when it composes
// a frame or a prompt.

#include "agent/config.h"
#include "agent/event_bus.h"
#include "agent/keybinding.h"
#include "agent/plugin_capability.h"
#include "agent/search_backend.h"
#include "agent/skill_catalog.h"
#include "agent/ui_services.h"
#include "agent/providers.h"
#include "agent/registry.h"
#include "agent/tool.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace agent {

// One row of the introspection view: what exists, who put it there, and enough
// detail for the registry console to be useful without knowing the registry's
// type.
struct ExtensionItem {
    CapabilityKind kind = CapabilityKind::Tool;
    std::string owner; // plugin id, empty for host contributions
    std::string name;
    std::string detail; // registry-specific, human-readable
};

// ---------------------------------------------------------------------------
// Prompt blocks
// ---------------------------------------------------------------------------

// Where a contributed block lands in the prompt. Position is a property of
// what the block *is*, not of when it was registered:
//
// - `System` — concatenated into the system prompt itself. This is the stable
//   prefix the server caches, so it is where text that describes the harness
//   belongs: tool documentation, conventions. Content here is byte-identical
//   for identical inputs, and disabling its contributor removes it from the
//   prompt in the same action that removes the capability it documents.
// - `Head` — its own system message, immediately after the system prompt.
//   Reads as instructions for this request.
// - `Tail` — its own system message, at the end of the conversation. The
//   default, because a block that changes per turn is cheapest there: it costs
//   the KV cache only from its own position onwards.
enum class PromptPlacement : std::uint8_t { System, Head, Tail };

// A block of text contributed to the prompt. Rendering happens on the prompt
// copy, never on the sealed Context.
//
// Determinism: within a placement, blocks are ordered by (priority,
// registration order) and must render identically for identical inputs. A
// block whose content changes every turn invalidates the server's KV prefix
// from its position onwards, so volatile content belongs at a high priority
// (near the tail) - or should wait until the fact it reports actually changed.
class PromptRegistry {
public:
    using Render = std::function<std::string()>;

    Contribution add(const std::string& owner, const std::string& id, int priority, Render render,
                     PromptPlacement placement = PromptPlacement::Tail);

    // Blocks in priority order, skipping any that render empty.
    std::vector<std::string> render_all(PromptPlacement placement = PromptPlacement::Tail) const;

    // Written by the host thread (plugin install/unwind) and read by the agent
    // thread (prompt rendering), so the registry locks; render callables are
    // snapshotted under the lock and invoked outside it.
    std::vector<ExtensionItem> items() const;
    std::size_t size() const;

private:
    struct Block {
        std::string owner;
        std::string id;
        int priority = 0;
        PromptPlacement placement = PromptPlacement::Tail;
        std::size_t seq = 0;
        Render render;
    };
    mutable std::mutex mtx_;
    std::vector<Block> blocks_;
    std::size_t next_seq_ = 0;
};

// ---------------------------------------------------------------------------
// Status bar segments
// ---------------------------------------------------------------------------

// Semantic colour of a segment. The host owns the palette, so a segment never
// names a terminal colour (and a plugin never learns what a colour pair is).
enum class StatusTone : std::uint8_t {
    Dim,    // secondary information
    Good,   // healthy / active
    Warn,   // needs attention (around 70%)
    Hot,    // high, short of the limit (around 80%; the host paints this amber)
    Crit,   // at a limit (around 90%)
    Accent, // highlighted state the user chose
    Banner, // leading identity tag
};

// One coloured run inside a segment. The bar paints a segment in a single tone
// unless `runs` is set, which is how a meter colours each reading on its own.
struct StatusRun {
    std::string text;
    StatusTone tone = StatusTone::Dim;
};

struct StatusText {
    std::string text;
    StatusTone tone = StatusTone::Dim;
    // When non-empty, the painter draws these in order and `text` is their
    // concatenation, so width measurement and a host that ignores runs still
    // see the whole segment. Initialized so a partial aggregate init such as
    // StatusText{"x", tone} stays fully initialized (and warning-free under
    // -Wmissing-field-initializers, which the WERROR build promotes).
    std::vector<StatusRun> runs = std::vector<StatusRun>();
};

// Tokens the session has spent, summed over completed exchanges. A compaction
// rewrites the context but does not un-spend anything, so the totals span it;
// the ctx gauge carries the other half of the story (what the NEXT request
// sends). `measured` is false until a provider reports usage at all: an
// endpoint that omits `usage` must render as unknown, never as zero.
struct UsageTotals {
    long prompt_tokens = 0;
    long completion_tokens = 0;
    bool measured = false;
    // Prompt-cache counters. `cache_read_tokens` growing alongside prompt
    // tokens is the evidence the provider reused the prefix; `measured_cache`
    // says the protocol reported the counters at all. Kept after `measured` so
    // the existing `{prompt, completion, measured}` aggregates stay valid.
    long cache_read_tokens = 0;
    long cache_write_tokens = 0;
    bool measured_cache = false;
    // Reasoning is a BREAKDOWN of completion, not another charge: keep it
    // beside the cache counters and gate its display on measured_reasoning.
    long reasoning_tokens = 0;
    bool measured_reasoning = false;

    void add(long prompt, long completion, long cache_read = -1, long cache_write = -1,
             long reasoning = -1) noexcept {
        if (prompt >= 0) {
            prompt_tokens += prompt;
            measured = true;
        }
        if (completion >= 0) {
            completion_tokens += completion;
            measured = true;
        }
        if (cache_read >= 0) {
            cache_read_tokens += cache_read;
            measured_cache = true;
        }
        if (cache_write >= 0) {
            cache_write_tokens += cache_write;
            measured_cache = true;
        }
        if (reasoning >= 0) {
            reasoning_tokens += reasoning;
            measured_reasoning = true;
        }
    }
};

// The upstream bill, once a protocol has reported a cache. `full` is the
// part billed at the normal input price (the new delta, and any cache
// write is excluded because that is a creation, not the discount).
// `cached` is the prefix the provider reread. `split` is false when the
// provider did not report a cache, or the counters are not a subset of
// `prompt` — the meter then shows the upstream total and no discount.
struct UpstreamSplit {
    bool split = false;
    long full = 0;
    long cached = 0;
};

inline UpstreamSplit upstream_split(const UsageTotals& usage) noexcept {
    UpstreamSplit out;
    if (!usage.measured_cache)
        return out;
    const long full = usage.prompt_tokens - usage.cache_read_tokens - usage.cache_write_tokens;
    if (full < 0 || usage.cache_read_tokens < 0)
        return out;
    out.split = true;
    out.full = full;
    out.cached = usage.cache_read_tokens;
    return out;
}

// What the host publishes about itself each frame. Segments are pure functions
// of this snapshot: they are called during frame composition, so they must be
// fast, allocation-light, and must not touch plugin state or do I/O.
struct StatusSnapshot {
    int window_index = 0; // 1-based, as displayed
    int window_count = 1;
    // The active window's stable session id. A plugin that keeps per-session
    // state (the cache gauge) keys on this; headless hosts leave it empty.
    std::string owner_id;
    std::string model;
    // The provider serving this model. Its own field because a vendor-prefixed
    // model id ("kilo-auto/free") reads as if the vendor were the provider, and
    // "kilo-auto" never was.
    std::string provider;
    // The named connection (/profile) serving the model. Empty is the implicit
    // default; a real name is shown because two profiles can share a provider.
    std::string profile;
    std::string reasoning_effort;
    AgentMode mode = AgentMode::Read;
    bool scroll_mode = false;
    // Distance above the live edge, as a percentage: -1 when everything fits
    // (nothing to scroll), 0 at the live edge, 1..100 up from it.
    int scroll_pct = -1;
    long latency_ms = -1; // < 0: not measured yet
    double tps = -1.0;    // < 0: not measured yet
    UsageTotals usage;    // session spend; `measured` false until reported
    int running_tasks = 0;
    int task_seconds_left = -1;
    int undelivered_tasks = 0;
    int active_agents = 0;
    int waiting_agents = 0;
    int max_agents = 0;
    bool subagents_available = false;
    std::string running_tool;
};

// Which edge of the bar a segment attaches to. A segment does not address a
// column: it declares the edge and its order within that edge, and the host
// owns the arithmetic. That is what lets a plugin put something at the right
// end of the bar without knowing how wide the bar is or what else is on it.
enum class StatusAlign {
    Left, // after the left edge, in priority order
    Right // at the right edge: highest priority closest to the edge
};

// Which bar a segment belongs to. The bottom bar keeps the existing contract;
// the top rail uses the same registry for its clock and tray, so a plugin does
// not need a second contribution path to put an icon at the top.
enum class StatusZone {
    Bottom,
    Top,
};

// Where a segment attaches. Keeping the two axes in one value keeps the
// registry's signature inside the project's parameter cap as the top rail adds
// a second bar.
struct StatusPlacement {
    StatusAlign align = StatusAlign::Left;
    StatusZone zone = StatusZone::Bottom;

    StatusPlacement() = default;
    // A bare alignment keeps existing plugin source compiling: the old API's
    // last argument was StatusAlign, and the bottom bar remains the default.
    StatusPlacement(StatusAlign a, StatusZone z = StatusZone::Bottom) : align(a), zone(z) {}
};

// A rendered segment, in display order.
struct StatusSegment {
    std::string id;
    std::string text;
    StatusTone tone = StatusTone::Dim;
    int drop_priority = 0; // higher drops first when the bar is too narrow
    StatusAlign align = StatusAlign::Left;
    StatusZone zone = StatusZone::Bottom;
    std::vector<StatusRun> runs;
};

// The status bar is composed from these, never from a hardcoded list: amber's
// own segments register here with the host as their owner, so a plugin's
// segment and a core segment are the same kind of thing.
class StatusRegistry {
public:
    using Render = std::function<StatusText(const StatusSnapshot&)>;

    Contribution add(const std::string& owner, const std::string& id, int priority,
                     int drop_priority, Render render, StatusPlacement placement = {});

    // Segments that produced text, in (priority, registration) order.
    std::vector<StatusSegment> render(const StatusSnapshot& snapshot) const;

    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        std::string owner;
        std::string id;
        int priority = 0;
        int drop_priority = 0;
        std::size_t seq = 0;
        StatusAlign align = StatusAlign::Left;
        StatusZone zone = StatusZone::Bottom;
        Render render;
    };
    std::vector<Entry> entries_;
    std::size_t next_seq_ = 0;
};

// ---------------------------------------------------------------------------
// Host-owned admission port
// ---------------------------------------------------------------------------

// The host-owned path for a capability to admit one bounded unit of background
// work under the existing task inventory and worker executor. Correlation is
// the capability's own stable id; the host never invents a second inventory or
// a duplicate worker status table. A null port means the capability is
// unavailable and must not fall back to running work itself.
enum class HostWorkState : std::uint8_t {
    Queued,
    Running,
    Succeeded,
    Failed,
    Cancelled,
    TimedOut,
    Interrupted,
    Unknown,
};

struct HostWorkRequest {
    std::string correlation_id; // capability-owned stable id (required)
    std::string owner_id;       // window/session identity (required)
    std::string project_root;
    std::string worktree; // empty or equal to project_root; isolation is not claimed
    std::string label;
    std::string goal;
    std::string context;
    std::string expect;
    int max_turns = 0;
    // The tools the worker may invoke. The host builds a restricted registry
    // from its own read-only tools; anything else is refused.
    std::vector<std::string> tools;
};

enum class HostAdmissionFailure : std::uint8_t {
    None,
    Invalid,
    UnsupportedScope,
    LimitReached,
    Unavailable,
};

struct HostAdmissionResult {
    bool accepted = false;
    bool retryable = false;
    HostAdmissionFailure failure = HostAdmissionFailure::None;
    std::string task_id;
    std::string error;

    static HostAdmissionResult ok(std::string task);
    static HostAdmissionResult refused(HostAdmissionFailure failure, bool retryable,
                                       std::string error);
};

struct HostWorkSnapshot {
    bool found = false;
    std::string task_id;
    std::string owner_id;
    HostWorkState state = HostWorkState::Unknown;
    long prompt_tokens = 0;
    long completion_tokens = 0;
    bool usage_measured = false;
    std::string summary;
    std::string error;
    std::string artifact_path;
    std::int64_t created_ms = 0;
    std::int64_t ended_ms = 0;

    bool terminal() const noexcept;
    std::string correlation_id = {};
};

enum class HostCancelOutcome : std::uint8_t {
    Cancelled, // confirmed stopped
    Unknown,   // could not confirm; outcome unknown
    NotFound,
    NotOwner,
};

class HostAdmissionPort {
public:
    virtual ~HostAdmissionPort() = default;

    virtual HostAdmissionResult submit(const HostWorkRequest& request) = 0;
    // Owner-checked immutable view of one task. A missing task and another
    // owner's task both answer found == false.
    virtual HostWorkSnapshot snapshot(const std::string& task_id,
                                      const std::string& owner_id) const = 0;
    // Owner-checked cancel: confirmed stop, unknown outcome, or not found/owner.
    virtual HostCancelOutcome cancel(const std::string& task_id, const std::string& owner_id) = 0;
};

// ---------------------------------------------------------------------------
// Host services
// ---------------------------------------------------------------------------

// Host-owned runtime dependencies that a capability may need in order to
// construct what it contributes. Registries are not here — those are the
// runtime's own; these are the services the *host* owns (a tool binds to the
// job service, the todo store, the sub-agent executor, the cancel token),
// passed in by pointer so the runtime never takes ownership of host state.
//
// A capability whose factory needs none of this ignores the struct entirely;
// the pointers are null until the host attaches them.
struct HostServices {
    class JobService* jobs = nullptr;
    class TodoStore* todos = nullptr;
    class SubAgentExecutor* subagents = nullptr;
    const struct CancellationToken* cancel_token = nullptr;
    // Where the model's trimming tool leaves its plan for the agent to apply at
    // the next request boundary. Null means shaping is not wired on this host,
    // and the tool is not installed at all.
    class ShapeQueue* shape = nullptr;
    // The one background-work inventory. Null on a host that has not wired
    // tasks yet; a capability that needs it declines rather than guessing.
    class TaskService* tasks = nullptr;
    // The scoped admission path over the inventory and executor. Null means
    // host-launched work is unavailable, never that the plugin may launch a
    // second runtime or an unowned thread.
    class HostAdmissionPort* admission = nullptr;
};

// ---------------------------------------------------------------------------
// Wallet (the active provider's account state)
// ---------------------------------------------------------------------------

// One metered window: a rolling 5-hour session, a weekly cap, a monthly credit
// pool, a per-model quota - any limit with a reset. `percent_used` is 0-100
// (-1 = unknown). `remaining` and `entitlement` are counts or credits
// (-1 = not applicable). `resets_at` is ISO 8601 or empty.
struct WalletWindow {
    std::string label;
    double percent_used = -1;
    std::string resets_at;
    double remaining = -1;
    double entitlement = -1;
};

// What a provider reports about the account behind the active key: a plan
// name, the windows the provider meters, an optional prepaid balance, and the
// unit/currency the numbers are in. Every field is optional because providers
// answer the question "what is left?" in different shapes - a prepaid balance,
// a set of quota windows, or both.
//
// One snapshot type for one question. It used to be two mechanisms (a bare
// `optional<double>` "wallet" and a richer "allowance") that differed only in
// how much of this struct they filled; two registries, two flags, two status
// segments and two command pairs maintained for one concept is the
// inconsistency this type exists to prevent.
struct WalletSnapshot {
    std::string plan;
    std::vector<WalletWindow> windows;
    std::optional<double> credits_balance;
    std::string unit;
    std::string currency;

    // The common case: a provider that knows a balance and nothing else.
    static WalletSnapshot of_balance(double amount, std::string currency = "$");
};

// A provider supplies only the fetch; the runtime owns when to poll, how to
// cache it, and how it renders, so every provider's readout behaves the same
// and no provider hand-rolls a poll loop and a cache.
//
// The fetch returns the snapshot, or nullopt when there is nothing honest to
// report (no token configured, endpoint unreachable, rejected key). Returning
// nullopt is normal, not an error: the bar shows the unavailable state.
class WalletRegistry {
public:
    using Fetch = std::function<std::optional<WalletSnapshot>(const Config&)>;

    Contribution add(const std::string& owner, Fetch fetch);

    // The fetch for `owner` (a provider id), or null when it declares none.
    const Fetch* find(const std::string& owner) const;

    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<std::pair<std::string, Fetch>> entries_; // owner -> fetch
};

// ---------------------------------------------------------------------------
// Search backends
// ---------------------------------------------------------------------------

// Backends a plugin contributes, keyed by the mode name the search tool's
// `mode` argument selects. Owner-tagged like every registry here, and with the
// dialect table's known-but-disabled semantics: a mode whose plugin is switched
// off stays *known* and reports which plugin to enable, while a mode nobody
// provides is unknown. `declare` is what makes a switched-off plugin's mode say
// "disabled" rather than "unknown" (D19).
//
// Enabled/disabled from the host thread while the agent thread resolves a mode,
// so the table carries its own lock. Work already in flight keeps the backend
// object it resolved; the next resolution sees the new state.
class SearchBackendRegistry {
public:
    using Factory = std::function<std::unique_ptr<SearchBackend>()>;

    Contribution add(const std::string& owner, const std::string& mode, Factory factory);

    // Record that `owner` would provide `mode` (a plugin that ships switched
    // off). Ignored when the mode is live.
    void declare(const std::string& mode, const std::string& owner);

    std::unique_ptr<SearchBackend> create(const std::string& mode) const;
    std::vector<std::string> available() const;

    // Empty when the mode is live, or unknown to everyone.
    std::string unavailable_reason(const std::string& mode) const;

    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept;

private:
    void remove_owned(const std::string& mode, const std::string& owner);

    struct Entry {
        std::string owner;
        Factory factory;
        std::size_t seq = 0;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Entry> entries_;
    std::map<std::string, std::string> unavailable_; // mode -> plugin id
    std::size_t next_seq_ = 0;
};

// ---------------------------------------------------------------------------
// Panels
// ---------------------------------------------------------------------------

// A full-screen view a plugin (or the core) contributes: a title and a list of
// lines. The host owns placement, framing, scrolling and key routing — a panel
// only produces text and, optionally, consumes the keys it cares about.
struct PanelSpec {
    std::string id;
    std::string title;
    // Lines to display, given the width the host can offer. Called on every
    // repaint: pure, fast, no I/O.
    std::function<std::vector<std::string>(int width)> lines;
    // First refusal on every key while the panel is focused; return true when
    // the key was consumed. Optional: with none, the host's own keys apply.
    std::function<bool(int key)> on_key;
};

// Panels in registration order; the console is registered first so a bare
// "open a panel" always lands somewhere useful.
class PanelRegistry {
public:
    Contribution add(const std::string& owner, PanelSpec spec);

    const PanelSpec* find(const std::string& id) const;
    std::vector<PanelSpec> all() const;

    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        std::string owner;
        PanelSpec spec;
        std::size_t seq = 0;
    };
    std::vector<Entry> entries_;
    std::size_t next_seq_ = 0;
};

// ---------------------------------------------------------------------------
// Plugin settings (typed properties, not command roots)
// ---------------------------------------------------------------------------

// One setting a plugin exposes through the host's settings surface. The plugin
// supplies the type, current value and setter; the host owns the command shape,
// help, completion and persistence. A setting is not a slash-command root.
struct PluginSettingSpec {
    std::string key;
    std::string help;
    std::string type = "string"; // string | bool | int | choice | path
    std::string value;
    std::vector<std::string> choices;
    std::function<std::string()> get;
    std::function<bool(const std::string&)> set;
};

// Owner-tagged settings from every active plugin. The TUI reads this for
// /get plugin settings and writes it for /set plugin settings; external plugins
// keep their existing manifest store until they adopt the capability.
class SettingsRegistry {
public:
    struct Entry {
        std::string owner;
        PluginSettingSpec spec;
    };

    Contribution add(const std::string& owner, std::vector<PluginSettingSpec> specs);

    const Entry* find(const std::string& owner, const std::string& key) const;
    std::string get(const std::string& owner, const std::string& key) const;
    bool set(const std::string& owner, const std::string& key, const std::string& value);
    std::vector<Entry> all() const;
    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<Entry> entries_;
};

// ---------------------------------------------------------------------------
// Commands (slash-command namespaces)
// ---------------------------------------------------------------------------

// A plugin's slash-command namespace: a root name, its help/man, the child
// nodes (completions.json shape), and one handler per executable leaf.
//
// The plugin never names an action string: the host derives the action from the
// plugin id and the leaf's dotted path (`plugin.<id>.<path>`), so a plugin
// command cannot collide with a core one. A leaf with no handler stays inert:
// documented in the drawer, not executable. The same behaviour external plugin
// commands have today.
//
// Handlers return the text to display and the host prints it. That keeps the
// plugin UI-free (no tui/ includes), which is the framework's core rule.
struct CommandSpec {
    std::string name;       // workspace-relative namespace, e.g. "prompt"
    std::string help;       // drawer one-liner for the root
    std::string man;        // manual page for the root
    nlohmann::json subtree; // children nodes (completions.json shape)
    // Leaf path (dotted, relative to the root) -> handler returning output text.
    // A handler keyed by the empty string binds the ROOT itself, which is how a
    // namespace taking free-form arguments (`/prompt <server> <name>`) becomes
    // executable: its arguments are not child commands. Output may be several
    // lines; the host prints each.
    std::map<std::string, std::function<std::string(const std::string&)>> handlers;
};

class CommandRegistry {
public:
    struct Entry {
        std::string owner; // plugin id
        CommandSpec spec;
    };

    Contribution add(const std::string& owner, CommandSpec spec);

    // Every contributed namespace, for the host to merge and bind, in
    // registration order.
    const std::vector<Entry>& all() const noexcept { return entries_; }

    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<Entry> entries_;
};

// Plugin-contributed keybindings. The host merges these after the core
// keybindings.json entries and keeps the core mapping on a collision; the
// count is exposed for the conformance test and /plugin.
class KeybindingRegistry {
public:
    struct Entry {
        std::string owner; // plugin id
        KeyBinding binding;
    };

    Contribution add(const std::string& owner, KeyBinding binding);

    const std::vector<Entry>& all() const noexcept { return entries_; }
    std::vector<ExtensionItem> items() const;
    std::size_t size() const noexcept { return entries_.size(); }
    std::size_t collisions() const noexcept { return collisions_; }

private:
    std::vector<Entry> entries_;
    std::size_t collisions_ = 0;
};

// ---------------------------------------------------------------------------
// The services a capability installs into
// ---------------------------------------------------------------------------

// The port a tool source registers discovered tools through; defined with the
// concrete capabilities below (the services only hand out the reference).
class ToolPort;

// Passed to Capability::install(). Holds only what the harness owns; a
// capability never constructs its own registry.
class PluginServices {
public:
    PluginServices(ToolRegistry& tools, PromptRegistry& prompts, StatusRegistry& status,
                   PanelRegistry& panels, WalletRegistry& wallets,
                   std::shared_ptr<SearchBackendRegistry> search_backends, EventBus& events,
                   CommandRegistry& commands) noexcept;
    // The host attaches its keybinding registry after construction, so the
    // service keeps the constructor within the parameter budget.
    void set_keybindings(KeybindingRegistry* keybindings) noexcept { keybindings_ = keybindings; }

    ToolRegistry& tools() noexcept { return *tools_; }
    PromptRegistry& prompts() noexcept { return *prompts_; }
    StatusRegistry& status() noexcept { return *status_; }
    PanelRegistry& panels() noexcept { return *panels_; }
    WalletRegistry& wallets() noexcept { return *wallets_; }
    SearchBackendRegistry& search_backends() noexcept { return *search_backends_; }
    EventBus& events() noexcept { return *events_; }
    CommandRegistry& commands() noexcept { return *commands_; }
    KeybindingRegistry& keybindings() noexcept;
    void set_settings(SettingsRegistry& settings) noexcept { settings_ = &settings; }
    SettingsRegistry& settings() noexcept { return *settings_; }

    // The tool-facing seam over the registry: a resolver that keeps it alive,
    // so a tool built here can never outlive its backends (search_backend.h).
    SearchBackendProvider search_backend_provider() const;

    // The plugin whose capabilities are being installed right now. The runtime
    // sets this around each plugin's install pass so a contribution is tagged
    // with its owner without the capability knowing about the runtime.
    const std::string& owner() const noexcept { return owner_; }
    void set_owner(std::string owner) { owner_ = std::move(owner); }

    // The port a tool source registers discovered tools through, set around the
    // same install pass. Null in a host that installs capabilities directly
    // with no runtime (a bare host has no owner to scope a discovered set to);
    // a source declines there rather than failing.
    ToolPort* tool_port() const noexcept { return tool_port_; }
    void set_tool_port(ToolPort* port) noexcept { tool_port_ = port; }

    // The host's live configuration. Null before the host attaches one (tests
    // and headless hosts that do not need it).
    const Config* config = nullptr;

    // The user-interaction port. Never null: an unattached host leaves the
    // fail-closed null implementation in place, so a capability can ask
    // without checking first (see ui_services.h).
    UiServices* ui = &null_ui_services();

    // Host-owned services a capability may need to build what it contributes.
    // Null until the host attaches them; a capability that needs none ignores
    // this.
    const HostServices* host = nullptr;

private:
    ToolRegistry* tools_;
    PromptRegistry* prompts_;
    StatusRegistry* status_;
    PanelRegistry* panels_;
    WalletRegistry* wallets_;
    std::shared_ptr<SearchBackendRegistry> search_backends_;
    EventBus* events_;
    CommandRegistry* commands_;
    KeybindingRegistry* keybindings_ = nullptr;
    SettingsRegistry* settings_ = nullptr;
    std::string owner_;
    ToolPort* tool_port_ = nullptr;
};

// ---------------------------------------------------------------------------
// Concrete capabilities a plugin declares
// ---------------------------------------------------------------------------

// Installs tools under the plugin's ownership; removal takes exactly those
// tools out again.
//
// A tool arrives as a *factory* that receives the harness services. A tool is
// not pure data — the bash tool binds to the job service, todowrite to the todo
// store, task to the sub-agent executor — and the factory is also what makes the
// capability re-installable: disabling and re-enabling a plugin replays the
// declaration, so a capability that hands over a finished object would have
// nothing left to install the second time.
//
// The factory returns a list: the process tools are several tools that share
// one binding, and an empty list means the capability declined (a tool gated on
// configuration is simply absent, not an error).
class ToolCapability : public Capability {
public:
    using Factory = std::function<std::vector<std::unique_ptr<Tool>>(PluginServices&)>;

    // What each contributed tool is and does, keyed by tool name. One entry per
    // tool: the verb renders a status line, the role lets the audit see the
    // shape of the enabled set. A tool left out falls back to a generic word
    // and the Other role, so a plugin that declares nothing is still valid - it
    // is simply invisible to the audit.
    using Meta = std::map<std::string, ToolMeta>;

    ToolCapability(std::string name, Factory factory, Meta meta = {});
    std::string name() const override { return name_; }
    CapabilityKind kind() const override { return CapabilityKind::Tool; }
    InstallResult install(PluginServices& services) override;

private:
    std::string name_;
    Meta meta_;
    Factory factory_;
};

// What a plugin registers DISCOVERED tools through. Some tool sets are not
// knowable at declaration time — an MCP server advertises its tools after it
// has been spawned and initialised — so the plugin is handed this port instead
// of the registry: the runtime owns it, tags every add with the plugin's id,
// and records the names. Deactivation removes exactly those, owner-checked, so
// a discovered contribution is unwound as precisely as a declared one.
//
// Thread-safe: a source normally adds from its own worker (a server that
// connects later is the ordinary case), and never blocks on the UI.
class ToolPort {
public:
    virtual ~ToolPort() = default;

    // Replaces an earlier add of the same name by THIS port; a name another
    // owner holds is taken over exactly as `register_tool` takes it over. The
    // meta travels with the registration (verb + role), like a declared tool's.
    virtual void add(std::unique_ptr<Tool> tool, ToolMeta meta = {}) = 0;

    // Removes a name this port added; a no-op for anything else, so a source
    // can never reach across owners.
    virtual void remove(const std::string& name) = 0;

    // Runtime-facing lifecycle. `open` runs before a plugin's install pass
    // (its sources may register from inside install, and from a worker after
    // it); `close` runs at deactivation, after the plugin's own teardown, and
    // removes everything the port carried. A source never calls either: it
    // registers in `start` and, if it needs to reconcile, from its own work.
    virtual void open() = 0;
    virtual void close() = 0;
};

// Installs a tool set the plugin discovers while it is active. `start` runs at
// every activation and receives the port; the plugin keeps it for as long as it
// is enabled and adds/removes as its sources come and go. `stop` runs before
// the runtime clears the port, so the plugin's own teardown (joining a worker,
// closing a session) completes while its tools are still registered — a source
// that tears down a connection can still reconcile the port on the way out.
//
// A capability with no port (a bare host that installs capabilities directly,
// with no runtime) declines rather than fails: there is nothing to discover
// into, which is not an error.
class ToolSourceCapability : public Capability {
public:
    using Start = std::function<void(PluginServices&, ToolPort&)>;
    using Stop = std::function<void()>;

    ToolSourceCapability(std::string name, Start start, Stop stop = {});
    std::string name() const override { return name_; }
    CapabilityKind kind() const override { return CapabilityKind::ToolSource; }
    InstallResult install(PluginServices& services) override;

private:
    std::string name_;
    Start start_;
    Stop stop_;
};

// Installs one ordered prompt block.
class PromptBlockCapability : public Capability {
public:
    PromptBlockCapability(std::string id, int priority, PromptRegistry::Render render,
                          PromptPlacement placement = PromptPlacement::Tail);
    std::string name() const override { return id_; }
    CapabilityKind kind() const override { return CapabilityKind::PromptBlock; }
    InstallResult install(PluginServices& services) override;

private:
    std::string id_;
    int priority_;
    PromptRegistry::Render render_;
    PromptPlacement placement_;
};

// Contributes a provider: its presets, and optionally the wire protocol they
// speak (spec §7).
//
// The dialect factory (when given) registers into the same table the built-ins
// use; the presets become provider rows through the ordinary repository merge,
// so a plugin provider appears in `/provider list` and the command feed with no
// new concept. Wire behaviour lives entirely in the dialect - this capability
// only carries data and the factory.
//
// A provider that speaks a shared protocol (an OpenAI-compatible gateway)
// passes no factory: it contributes presets and leaves the dialect alone, so
// switching it off cannot take the shared protocol down with it.
class ProviderCapability : public Capability {
public:
    struct Preset {
        std::string name; // provider name, e.g. "gemini"
        std::string api_base;
        std::string default_model;
        bool requires_key = true;
        // A gateway that routes/caches by conversation wants the host's stable
        // id in this header (e.g. "x-opencode-session"). Empty: no header.
        std::string session_header;
    };

    // `make_dialect` empty: presets only, speaking a protocol provided
    // elsewhere (the shared openai dialect).
    ProviderCapability(std::string flavor,
                       std::function<std::unique_ptr<class Dialect>()> make_dialect = {},
                       std::vector<Preset> presets = {});
    ~ProviderCapability() override;

    std::string name() const override { return flavor_; }
    CapabilityKind kind() const override { return CapabilityKind::Provider; }
    InstallResult install(PluginServices& services) override;

private:
    std::string flavor_;
    std::function<std::unique_ptr<class Dialect>()> make_dialect_;
    std::vector<Preset> presets_;
};

// Contributes a skill the harness ships rather than a SKILL.md file the user
// could edit: it is indexed in the discovery slot like any other skill, its
// body loads on demand, and there is nothing on disk to damage or lose. The
// body is a render callable so it can be built from the app's own tables
// (agent::config_paths()) instead of restating them.
class SkillCapability : public Capability {
public:
    explicit SkillCapability(SystemSkill skill);

    std::string name() const override { return skill_.name; }
    CapabilityKind kind() const override { return CapabilityKind::Skill; }
    InstallResult install(PluginServices& services) override;

private:
    SystemSkill skill_;
};

// Contributes one status-bar segment.
class StatusSegmentCapability : public Capability {
public:
    StatusSegmentCapability(std::string id, int priority, int drop_priority,
                            StatusRegistry::Render render, StatusPlacement placement = {});
    std::string name() const override { return id_; }
    CapabilityKind kind() const override { return CapabilityKind::StatusSegment; }
    InstallResult install(PluginServices& services) override;

private:
    std::string id_;
    int priority_;
    int drop_priority_;
    StatusPlacement placement_;
    StatusRegistry::Render render_;
};

// Declares how to fetch this plugin's wallet (usually a provider's balance).
// Install/unwind only register and remove the fetch; polling and rendering are
// the runtime's.
class WalletCapability : public Capability {
public:
    explicit WalletCapability(WalletRegistry::Fetch fetch);
    std::string name() const override { return "wallet"; }
    CapabilityKind kind() const override { return CapabilityKind::Wallet; }
    InstallResult install(PluginServices& services) override;

private:
    WalletRegistry::Fetch fetch_;
};

// Contributes one search backend under the mode name the search tool's `mode`
// argument selects. The factory is called on every resolution, so a backend
// holds no cross-call state the runtime would have to manage (the semantic
// backend caches its index inside its own instance, as it always has).
class SearchBackendCapability : public Capability {
public:
    using Factory = SearchBackendRegistry::Factory;

    SearchBackendCapability(std::string mode, Factory factory);
    std::string name() const override { return mode_; }
    CapabilityKind kind() const override { return CapabilityKind::SearchBackend; }
    InstallResult install(PluginServices& services) override;

private:
    std::string mode_;
    Factory factory_;
};

// Contributes a full-screen panel.
class PanelCapability : public Capability {
public:
    PanelCapability(PanelSpec spec);
    std::string name() const override { return spec_.id; }
    CapabilityKind kind() const override { return CapabilityKind::Panel; }
    InstallResult install(PluginServices& services) override;

private:
    PanelSpec spec_;
};

// Contributes a slash-command namespace. The plugin declares the root, its
// help/man, the child nodes, and one handler per executable leaf; the host
// merges the subtree and binds the handlers. See CommandSpec for the contract.
class CommandCapability : public Capability {
public:
    explicit CommandCapability(CommandSpec spec);
    std::string name() const override { return spec_.name; }
    CapabilityKind kind() const override { return CapabilityKind::Command; }
    InstallResult install(PluginServices& services) override;

private:
    CommandSpec spec_;
};

// Contributes one key -> action mapping. The action must be an ID the plugin
// already contributes through a command or another capability; the host's
// conformance check refuses an unbound ID.
class KeybindingCapability : public Capability {
public:
    explicit KeybindingCapability(KeyBinding binding);
    std::string name() const override { return binding_.key; }
    CapabilityKind kind() const override { return CapabilityKind::Keybinding; }
    InstallResult install(PluginServices& services) override;

private:
    KeyBinding binding_;
};

// Contributes typed settings. The host generates /get plugin settings,
// /set plugin settings and the settings-screen group from the schema.
class SettingsCapability : public Capability {
public:
    explicit SettingsCapability(std::vector<PluginSettingSpec> specs);
    std::string name() const override { return "settings"; }
    CapabilityKind kind() const override { return CapabilityKind::Settings; }
    InstallResult install(PluginServices& services) override;

private:
    std::vector<PluginSettingSpec> specs_;
};

} // namespace agent

#endif // AGENT_EXTENSIONS_H
