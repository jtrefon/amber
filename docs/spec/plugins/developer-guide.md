# Amber Plugin Developer Guide

How to extend amber. Two plugin tiers exist, and they are different products
with different trade-offs, pick deliberately:

| | **Core plugin** | **External plugin** |
|---|---|---|
| Ships today | ✅ Yes | ✅ Yes |
| Language | C++17, compiled into amber | Any (executable) |
| Isolation | Same process; a crash takes amber down | Separate process; a crash cannot take amber down |
| Can contribute | Tools, providers, prompt blocks, status segments, panels, wallets, event subscriptions | Tools (manifest settings are supported; command namespaces are not mounted) |
| Distribution | Compiled in, `plugins/<id>/` | User installs into `~/.config/amber/plugins/<id>/` |
| Spec | `docs/spec/plugins/plugin-framework.md` | `docs/spec/plugins/README.md` (wire protocol), this guide §6 |

There is no separate "plugin framework version". The framework ships as part of
amber and follows amber's own version (`version.txt`). The external tier has its
own wire `protocol_version` (currently `1`); that is a protocol number, not a
framework version. The source/API promise is
[`api-compatibility.md`](api-compatibility.md), and `make api-check` is its
mechanical half: it compares the public declarations in
`tests/api_snapshot.txt` and compiles `tests/api/public_consumer.cpp` against
only the promised headers. A removal or signature change fails; an addition
passes, and `make api-snapshot-update` records it for review.

**The framework is dogfooded.** Amber's own providers, its core tool set, the
status bar and the registry console are all built on the same capability API a
plugin uses. If you are here to add an LLM provider, read §5, that path is the
reason the framework exists.

---

## Quickstart: your first plugin

A complete, compiled, tested template lives in `plugins/_template/`, its test is
`tests/example_plugin_test.cpp`, and it is built by `make test`. Copy the
directory to `plugins/<your-id>/` and change the id; it is never registered in
`make_bundled_plugins()`, so the template itself does not ship.

1. **Create the directory** `plugins/<id>/` with `<id>_plugin.h` and
   `<id>_plugin.cpp`.
2. **Implement `IPlugin`** (§1).
3. **Declare a capability** in `capabilities()` (§2).
4. **Register it** in `make_bundled_plugins()` (`plugins/bundled.cpp`) and
   add the object to `Makefile.in` (the compile rule is generic).
5. **Test it hermetically** (§8), no network, ever.
6. **Record the contribution.** Run `make capability-snapshot-update` to add the
   capability to `tests/capability_snapshot.txt`, then name it in
   `tests/journey_matrix.json` (a journey, an `internal:`/`na:` reason, or a
   `deferred: #issue` gap) and run `make journey-matrix`. A capability the
   matrix cannot see is a red gate, not an unrecorded extension.
7. **Prove the seam held:** your diff must not touch `lib/http_transport.cpp`,
   the agent loop, or the TUI. If it does, the framework, not your plugin, is
   missing an extension point; say so in the PR instead of working around it.

### Which tier do I want?

```
Does it need to run arbitrary/other-language code, or must a crash be contained?
  └─ yes → External plugin (separate process, tools only)          §6
  └─ no
      ├─ Does it contribute anything other than a tool
      │  (provider, status segment, panel, prompt block, event hook)?
      │     └─ yes → Core plugin (C++17, compiled in)              §1
      └─ Is the endpoint OpenAI-wire compatible?
            └─ yes → you may not need code at all: a provider *file*
                      is enough (user-side config, no plugin)       §5
```

---

## Availability

This table is the single status surface for the framework. It reflects the code
on `main`; if it disagrees with the code, the code is right and the table is a
bug.

| Capability | Status | Notes |
|---|---|---|
| External tool plugin (subprocess, JSON-RPC) | ✅ Available | `docs/spec/plugins/README.md`; tools only, process starts on the first call |
| Tool contribution (incl. the core tool set) | ✅ Available | `ToolCapability` |
| Tool source — a tool set discovered while the plugin is active | ✅ Available | `ToolSourceCapability`, owner-scoped `ToolPort`, §2; the `mcp` plugin is the worked example |
| Harness services in capability factories (`HostServices`) | ✅ Available | jobs, todos, sub-agents, cancel token, shaping queue, task inventory, scoped host admission port (`HostAdmissionPort`: submit/snapshot/cancel over TaskService + SubAgentExecutor) |
| Typed event subscription | ✅ Available | `Events`, §3; subscriptions are plugin-owned RAII |
| Prompt block contribution | ✅ Available | `PromptBlockCapability` |
| External plugins under the unified registry | ✅ Available | `ExternalPluginAdapter`, owner-scoped tools |
| `/get plugin`, `/set plugin on\|off <id>` | ✅ Available | single write path |
| Provider contribution (dialect + presets) | ✅ Available | `ProviderCapability` |
| Status segment contribution | ✅ Available | `StatusSegmentCapability` |
| Panel contribution + registry console | ✅ Available | `PanelCapability` |
| Wallet readout | ✅ Available | `WalletCapability` |
| Search backend contribution | ✅ Available | `SearchBackendCapability` |
| Skill contribution (a skill the harness ships, no file) | ✅ Available | `SkillCapability` |
| Command contribution (slash workspace) | ✅ Available | `CommandCapability`; bundled only, mounted at `/plugin/<id>`, `CommandSpec.name` is workspace-relative |
| Keybinding contribution | ✅ Available | `KeybindingCapability`; key -> action ID + scope, and the core binding wins a collision |
| Host services to the user (`ask_secret`, `choose`, `confirm`, `notify`, `fill_input`) | ✅ Available | `PluginServices::ui` |
| Per-plugin settings | ✅ Available (bundled) | `SettingsCapability`, generated as `/get plugin settings` and `/set plugin settings`; external plugins keep the manifest store |
| External command namespaces | – | Not supported at 1.0; the external tier is tools-only |
| Log sinks | – | Deferred (no consumer) |
| `PluginLoaded` / `PluginUnloaded` events | ✅ Available | Published after activation / real deactivation in `PluginRuntime` |
| Theme, key interception, window geometry, hot reload | – | Deferred register (tracker) |

---

## 1. Core plugin anatomy

A core plugin is a C++ class implementing `IPlugin` plus the capabilities it
declares:

```cpp
#include "agent/plugin_core.h"

class HelloPlugin : public agent::IPlugin {
public:
    std::string id() const override { return "hello"; }        // slug, unique
    std::string version() const override { return "1.0.0"; }   // semver
    std::string name() const override { return "Hello"; }      // display

    // Optional metadata, shown in the registry list (/get plugin list, Alt+0).
    // The description answers "which one do I want", keep it to one line.
    // The category is the group it appears under; the vocabulary in
    // agent::plugin_category is the common set, and your own value works too.
    std::string description() const override {
        return "Greets people by name.";
    }
    std::string category() const override {
        return agent::plugin_category::kTools;
    }

    bool initialize(const agent::PluginContext& ctx) override {
        ctx_ = &ctx;          // store; do not do work here that needs installing
        return true;          // false => plugin marked Failed, nothing installed
    }

    void shutdown() override {
        // Release plugin-owned resources. Contributions are removed by the
        // runtime's ledger, do not unregister them yourself.
    }

    std::vector<std::unique_ptr<agent::Capability>> capabilities() override;
};
```

The runtime installs your capabilities, records each one in the ledger, and on
disable unwinds them in reverse order. **You declare; the runtime installs.** A
plugin that registers things outside this path is a bug, because it cannot be
disabled cleanly.

Bundled plugins live in `plugins/<id>/` and are registered in one place
(`make_bundled_plugins()` in `plugins/bundled.cpp`), so the shipped set is
enumerable at a glance.

Neither `description()` nor `category()` is required, a plugin that declares
neither still works and appears under `other` with an explicit
`(no description)` marker, so an omission is visible rather than silent. There
is no runtime version check for core plugins: they are compiled into the same
binary, so the compiler is the version check.

`tick()` is called periodically on the UI thread for time-driven work (polling a
balance, refreshing a remote value). It exists so that *rendering* stays a pure
read. It must not block, schedule slow work on your own thread.

---

## 2. Capabilities

One capability = one contribution. `kind()` tells the runtime which registry
installs it; `install()` returns a handle the ledger keeps.

```cpp
class Capability {
public:
    virtual ~Capability() = default;
    virtual std::string name() const = 0;       // unique within the plugin
    virtual CapabilityKind kind() const = 0;
    virtual InstallResult install(PluginServices&) = 0;
};
```

`CapabilityKind` has twelve values: `Tool`, `ToolSource`, `PromptBlock`,
`StatusSegment`, `Panel`, `Provider`, `Wallet`, `Command`, `Keybinding`,
`SearchBackend`, `Skill`, `Settings`.
Each has a concrete base class in `include/agent/extensions.h`.

Every declared capability is enumerated by the 0.9 coverage matrix:
`tests/capability_snapshot.txt` is generated from these declarations, and
`tests/journey_matrix.json` maps each one to a journey or a recorded reason.
`make test` pins the snapshot and `make journey-matrix` holds the matrix to it,
so adding a capability without recording its coverage is red.

`InstallResult` distinguishes a **decline** from a **failure**:
`ok == false && declined == true` means "nothing to install" and the plugin
stays active; `ok == false && !declined` means "broken". A factory returning an
empty list declines.

### Tool

A tool is contributed with `ToolCapability`, always through a factory that
receives the harness services: the core tool set does so because bash binds to
the job service and todowrite to the todo store, and the factory runs again on
every activation, so disabling and re-enabling a plugin brings its tools back.

```cpp
std::vector<std::unique_ptr<agent::Capability>> GreetPlugin::capabilities() {
    std::vector<std::unique_ptr<agent::Capability>> caps;
    caps.push_back(std::make_unique<agent::ToolCapability>(
        "greet", [](agent::PluginServices& svc) -> std::vector<std::unique_ptr<agent::Tool>> {
            std::vector<std::unique_ptr<agent::Tool>> tools;
            tools.push_back(std::make_unique<GreetToolImpl>());
            return tools;
        }));
    return caps;
}
```

A factory returning an empty list *declines*: the tool is simply absent and the
plugin stays active. That is the shape a tool gated on configuration uses (the
core tool set ships `todowrite` and `delegate` that way). Returning several tools
makes them one contribution, the ledger records one entry, so disabling the
plugin takes them all back out together.

Rules: return errors as `ToolResult{false, "", error}`, never throw
(`AGENTS.md` error conventions). Tool ownership is recorded by the registry, so
unwinding is identity-scoped: a plugin can never remove another plugin's tool.

A plugin may replace its own tool registration, but it may not shadow a host
tool or another plugin's tool; the later registration is refused and the
existing tool stays. A per-name shadow stack is post-1.0. Core tools are
ordinary plugins: disabling them is allowed, and the toolset audit reports what
the remaining set can no longer do.

### Tool source (tools the plugin discovers)

Some tool sets are not knowable when a plugin is written. An MCP server
advertises its tools only after it has been spawned and initialised, so a
declared list is the wrong shape. `ToolSourceCapability` is the contribution for
that case: the runtime hands `start` an owner-scoped **`ToolPort`**, the plugin
keeps it while it is enabled, and everything added through it is recorded and
unwound at deactivation, owner-checked, exactly like a declared contribution.

```cpp
caps.push_back(std::make_unique<agent::ToolSourceCapability>(
    "mcp_servers",
    [this](agent::PluginServices& svc, agent::ToolPort& port) {
        port_ = &port;                       // kept: more tools arrive later
        for (auto& tool : connect_and_discover(svc))
            port.add(std::move(tool));
    },
    [this] { stop_workers_and_close_sessions(); }));   // runs before the port clears
```

The contract, precisely:

- **You declare the source, not the set.** `add`/`remove` are the only writes;
  a source never touches the registry. The runtime tags every add with your
  plugin id, so a `remove` for a name this port never carried is a no-op — a
  source can no more reach past its own set than a plugin can across owners.
- **It is thread-safe, and the normal case is a worker.** A tool set that
  arrives later (a server connecting, a session opening) means `add` is called
  off the UI thread. That is allowed; the registry is mutex-guarded.
- **`stop` runs first, then the port clears.** Whatever your `stop` does —
  joining a worker, closing a connection — completes while the port is still
  live and still yours, so a teardown can reconcile the set on the way out. Do
  not use the port after `stop` returns: a late `add` is a no-op by design
  (it is not registered, and there is nothing left to unwind).
- **Install is repeatable.** `start` runs again at every activation and the port
  is empty then, so building the set from scratch is correct and expected.
- **The UI learns by polling.** Because the set can change off the UI thread,
  hosts watch `ToolRegistry::generation()` rather than being told; there is no
  "tools changed" call to make.

A host with no runtime (a bare registry that installs capabilities directly) has
no owner to scope a discovered set to, so the capability *declines* there — the
same "nothing to install" state a gated tool uses.

### Prompt block

```cpp
class ProjectFactsBlock : public agent::PromptBlockCapability {
public:
    std::string id() const override { return "project_facts"; }
    int priority() const override { return 400; }   // ascending; core uses 100/200/300

    std::string render(const agent::PromptSnapshot&) const override {
        return has_changed() ? "Project facts: …" : "";   // "" contributes nothing
    }
};
```

Blocks are appended as their own `system` message on the **prompt copy**: the
sealed `Context` is never mutated. **Determinism matters:** a block whose content
changes every turn invalidates the server's KV prefix from its position onward.
Keep volatile content at a high priority (near the tail), or cache until the
underlying fact changes.

### Status segment

```cpp
caps.push_back(std::make_unique<agent::StatusSegmentCapability>(
    "balance", /*priority=*/500, /*drop_priority=*/10,
    [](const agent::StatusSnapshot&) -> agent::StatusText {
        return {" $12.50", agent::StatusTone::Dim};
    }));
```

The bar is composed from these, never from a hardcoded list. A segment declares
three things and nothing else:

- **priority** — its order within its zone (lower first).
- **drop_priority** — higher goes first when the bar is too narrow; `0` means
  "not worth hiding".
- **alignment** — which edge it attaches to.

```cpp
// The right edge, against it (highest priority in the right zone).
caps.push_back(std::make_unique<agent::StatusSegmentCapability>(
    "clock", /*priority=*/1000, /*drop_priority=*/0,
    [](const agent::StatusSnapshot&) -> agent::StatusText {
        return {now_string(), agent::StatusTone::Dim};
    },
    agent::StatusAlign::Right));
```

A segment never addresses a column. It declares the edge and its order within
that edge, and the host owns the arithmetic — which is what lets a plugin put
something at the right end of the bar without knowing how wide the bar is or
what else is on it. Two zones exist because the bar has two edges; there is no
third to declare. The right zone is reserved from what is *registered*, so
switching the clock off gives its columns back to the left side rather than
leaving a gap.

Render callables run **inside frame composition on the UI thread**: fast, pure
reads, no I/O, no locks, no mutation. Update the value from an event handler and
publish the UI-visible snapshot with `post_to_ui` if needed. A segment that
renders wall-clock time relies on the host repainting on its own second (the TUI
does) — not on scheduling anything itself.

### Panel

A panel is text plus optional key handling. The host frames it, scrolls it and
offers cycling between panels (Tab); your `on_key` gets first refusal on every
key while your panel is focused, and returning true means "I handled it".

```cpp
agent::PanelSpec spec;
spec.id = "gemini_models";
spec.title = "Gemini models";
spec.lines = [this](int width) { return model_lines(width); };  // pure
spec.on_key = [](int key) { return key == 'r'; };               // optional
caps.push_back(std::make_unique<agent::PanelCapability>(std::move(spec)));
```

`lines(width)` is called on every repaint, so keep it pure and fast, no I/O,
no blocking. The registry console at Alt+0 is the worked example.

### Command and settings placement

A plugin does **not** choose a slash-command root. It chooses a contribution
kind. This is the 0.6.0 contract (see `docs/spec/tui/command-namespace.md`):

| Need | Surface |
|---|---|
| Setting or read-only state | `SettingsCapability` → `/get plugin settings <id> <key>`, `/set plugin settings <id> <key> <value>`, settings screen |
| Action | `/plugin <id> <verb>` |
| Tool | registered tool; no command surface |
| Panel/status/prompt | that capability; no command root |
| First-class daily domain | host-owned root allowlist; never plugin-chosen |

**Settings first.** A plugin should expose configuration as typed settings,
not as bespoke config files or command roots. The host owns the command shape,
help, completion, choices, persistence and the settings screen. The target
`SettingsCapability` schema is a key, help, type (`string|bool|int|choice|path`),
current value, choices, and a setter.

**Workspace second.** Actions mount in the plugin's `/plugin/<id>` workspace.
The host composes the mount from the plugin id; the plugin subtree is relative to
that workspace. The host derives every leaf action as
`plugin.<id>.<path>`, so a plugin cannot name or overwrite a core action.

**Root last.** A root is a host-owned UI decision for a daily-use domain, not a
plugin deployment convenience. A plugin may request an alias; the host grants it
only through the documented root allowlist. **0.6.0 starts with no plugin
roots.** Existing roots (`/hello`, `/index`, `/mcp`, `/prompt`) migrate under
`/plugin/<id>`; a host alias may be added later if usage proves it.

```cpp
// The plugin supplies a workspace-relative subtree, never a root.
agent::CommandSpec spec;
spec.name = "hello";
spec.help = "Say hello";
spec.man  = "Usage: /plugin hello greet <name>";
spec.subtree = agent::json::parse(R"({
  "greet": {"help": "Greet someone by name"}
})");
spec.handlers["greet"] = [](const std::string& arg) {
    return "Hello, " + (arg.empty() ? std::string("world") : arg) + "!";
};
caps.push_back(std::make_unique<agent::CommandCapability>(std::move(spec)));
```

- The handler returns the text to display; the host prints it. That keeps the
  plugin UI-free, no `tui/` includes.
- `handlers` is keyed by the leaf's **dotted path** relative to the workspace
  (`"greet"`, `"config.set"`). A leaf with no handler stays inert: documented in
  the drawer, not executable.
- The **TUI** owns the slash engine; the headless CLI has no command tree, so a
  command contribution is TUI-only today.
- Toggling the plugin rebuilds the tree immediately, its commands appear or
  disappear with no restart.
- `CommandSpec.name` is relative to `/plugin/<id>`; when it equals the plugin id,
  the subtree mounts at the workspace itself, otherwise it is a child namespace.

The bundled `plugins/hello/` is the worked example after migration:
`/plugin hello greet amber` returns `Hello, amber!`.

### Keybinding

`KeybindingCapability` contribution: one key -> action ID. The action is the same
ID the plugin's commands install (`plugin.<id>.<path>`); the host refuses a
binding with no handler, so a key can never point at a second, invisible action
surface.

```cpp
caps.push_back(std::make_unique<agent::KeybindingCapability>(
    agent::KeyBinding{"ctrl+y", "plugin.hello.greet", /*arg=*/"", "global", "always"}));
```

- `scope`: `global`, `input`, `menu`, `dialog` or `list`. A `global` binding
  matches every surface; a scoped one only that surface.
- `when`: `always`, `drawer`, `busy` or `idle`; the binder evaluates it against
  the input snapshot.
- A core `keybindings.json` entry wins a collision with the same key, scope and
  predicate; the collision is counted, never silently replaced.
- Disabling the plugin unwinds the binding with the rest of its ledger, so the
  key returns to whatever the core table says (usually nothing).
- Key names are the terminal-level spelling the core table uses: `ctrl+<letter>`,
  `alt+<digit>`, `alt+<letter>`, `esc+<letter>` or `esc`.

### Provider

```cpp
agent::ProviderCapability::Preset preset;
preset.name = "gemini";
preset.api_base = "https://generativelanguage.googleapis.com";
preset.default_model = "gemini-3.8-flash";
preset.requires_key = true;
// A gateway that routes/caches by conversation names the header it wants the
// host's stable conversation id in. The plugin names it; the value is the
// host's, never a constant in the plugin.
preset.session_header = "x-opencode-session";

// Own protocol: provide the dialect factory.
caps.push_back(std::make_unique<agent::ProviderCapability>(
    "gemini", [] { return make_gemini_dialect(); },
    std::vector<agent::ProviderCapability::Preset>{preset}));

// Shared protocol (an OpenAI-compatible gateway): pass NO factory, so
// disabling the plugin cannot take the shared protocol down with it.
caps.push_back(std::make_unique<agent::ProviderCapability>(
    "openai", std::function<std::unique_ptr<agent::Dialect>()>{},
    std::vector<agent::ProviderCapability::Preset>{preset}));
```

Everything wire-specific, endpoints, auth headers, body, buffered parse, stream
decoding, model listing, usage mapping, retry classification, overflow hints,
belongs in the **dialect** (`docs/spec/llm-client/dialect.md`), not in the
plugin's plumbing. A provider plugin must not open its own HTTP client: the
transport is shared.

**Reading the host's configuration:** keep the `PluginContext` you are given
and read `ctx.config` (a pointer) at the moment you need it, never cache the
`Config*` in a member. The host may attach the configuration it actually
mutates *after* your plugin was activated (the TUI takes its `Config` by
value), so a cached pointer keeps pointing at the runtime's startup copy and
your feature silently stops working. This cost us the kilocode balance readout
once; the regression test is
`runtime_plugin_sees_the_hosts_config_attached_after_start`.

### Wallet (a provider's account state)

If your provider knows anything about the account behind the active key, a
prepaid balance, a set of quota windows, or both, declare how to fetch it. That
is the whole contribution. Do **not** write a poll loop, a cache or a status
segment: the runtime owns all of that, so your readout behaves exactly like every
other provider's.

One capability answers one question, "what is left?", in whatever shape your
provider reports. A provider that knows a number:

```cpp
caps.push_back(std::make_unique<agent::WalletCapability>(
    [](const agent::Config& cfg) -> std::optional<agent::WalletSnapshot> {
        const std::string token = my_balance_token(cfg);
        if (token.empty()) return std::nullopt;      // nothing to fetch with
        const double amount = my_fetch(token);
        if (amount < 0) return std::nullopt;         // failed: claim nothing
        return agent::WalletSnapshot::of_balance(amount);
    }));
```

A provider that meters usage windows returns them instead:

```cpp
caps.push_back(std::make_unique<agent::WalletCapability>(
    [](const agent::Config& cfg) -> std::optional<agent::WalletSnapshot> {
        if (cfg.api_key.empty()) return std::nullopt;
        const auto body = agent::http_get_with_bearer(url, cfg.api_key);
        if (!body) return std::nullopt;
        return my_parse_usage(*body);  // WalletSnapshot or nullopt
    }));
```

`WalletSnapshot` carries:

- `plan`, the plan name ("Pro", "Go", "free").
- `windows`, a vector of `WalletWindow`, each with a `label` ("5h", "7d",
  "monthly"), `percent_used` (0–100, -1 = unknown), `remaining` and
  `entitlement` (count or credits, -1 = not applicable), and `resets_at` (ISO
  8601 or empty).
- `credits_balance`, optional prepaid balance.
- `unit` and `currency`, what the numbers mean ("credits", "USD", "CNY").

Every field is optional, and filling only some of them is normal. What the bar
shows follows one rule: **the balance when there is one, otherwise the window
closest to interrupting current work** (highest `percent_used`; ties broken by
shortest label, so 5h beats 7d beats monthly). `/get provider wallet` shows the
whole picture, plan, every window, the balance, and
`/set provider wallet on|off` is the global display switch.

Return `nullopt` on any failure (no key, endpoint down, parse error), the bar
shows `-`, never a fake zero. The fetch runs off the UI thread and is called with
the **live** config, at most once per turn boundary plus startup and provider
switches. Do not block indefinitely; it is a network call you own.

### Search backend

A plugin contributes one backend for the search tool: the mode name the model
passes as `mode`, and a factory that builds the `SearchBackend`. One plugin per
backend is the convention (`plugins/search_grep/`, `plugins/search_semantic/`),
so each can be switched off alone and the effect measured.

```cpp
caps.push_back(std::make_unique<agent::SearchBackendCapability>(
    "grep", [] { return agent::make_grep_backend(); }));
```

- The mode **is** the capability's name. A mode whose plugin is switched off
  fails loudly, naming the plugin and the command that enables it; there is no
  silent fallback to another backend, and a mode nobody provides is reported as
  unknown together with the enabled list.
- The tool's `mode` description lists the enabled modes and is rebuilt on every
  request, so disabling a backend updates the model-facing documentation in the
  same action.
- The factory runs on every resolution: your backend owns whatever caches it
  needs (the semantic backend caches its own index), the runtime owns nothing of
  it.

### Skill (a skill the harness ships)

A plugin can contribute a **system skill**: a skill that exists in code rather
than as a `SKILL.md` file. It is indexed in the skill discovery slot like any
other skill, its body loads only when the model asks for it (`read_skill`), and
there is nothing on disk for a stray edit to damage. The body is a render
callable, so it can be built from the app's own tables instead of restating
them.

```cpp
agent::SystemSkill skill;
skill.name = "amber-config";                 // kebab-case, like any skill name
skill.description = "Where amber keeps its own config and state";
skill.body = [] { return render_from_the_same_table_the_app_uses(); };
caps.push_back(std::make_unique<agent::SkillCapability>(std::move(skill)));
```

- **Precedence**: project > global > interop > system. A user who writes their
  own skill of the same name shadows the shipped one, and `/set skills disable
  <name>` still applies: a system skill is curated like any other.
- **Nothing is declared while the plugin is off**: disabling the plugin removes
  the skill from discovery (the capability is unwound), which is the intended
  way to make the harness forget something it ships.
- The worked example is `plugins/amber_self/`: the `amber-config` skill whose
  body is rendered from `agent::config_paths()`, the same table
  `/get config paths` prints, so the documented paths and the resolved paths
  cannot disagree.

### Runtime state: on/off and settings

Core plugins are **on by default**. Users control them through the command
tree, not through a config file edit:

| Command | Effect |
|---|---|
| `/get plugin list` | Every plugin with tier, state, and what it contributes |
| `/get plugin info <id>` | Detail: version, capabilities, state source, manifest (external) |
| `/set plugin on <id>` \| `off <id>` | Enable/disable; applies immediately and persists |
| `/set plugin settings <id> <key>=<value>` | External plugin settings |

The ids are values under the verb (`get.plugin.info.<id>`, `set.plugin.on.<id>`),
so `/get plugin` and `/set plugin` keep showing commands, never a list of every
registered plugin.

State lives in `~/.config/amber/plugins/<id>/plugin.conf`. Your plugin does not
read or write that file, the runtime does, and a disabled plugin is never
initialized. That root is shared with external plugin installs, so a directory
there counts as a plugin only when it carries a `manifest.json`: the host's
state directories (`plugin.conf` alone) are not discovered as broken plugins.

When a plugin contributes providers, toggling it re-publishes the provider feed:
its providers appear in `/get provider list` and the completion drawer when on,
and are gone when off, with no restart. If your contribution is expected to be
visible live, say so in your PR description and add the feed-refresh test.

---

## 3. Events

Events are **typed**. Subscribe through the `Events` facade over the event bus,
and keep the returned `Subscription`, it is RAII, so dropping it unsubscribes:

```cpp
#include "agent/events.h"

class TurnCounter : public agent::IPlugin {
public:
    bool initialize(const agent::PluginContext& ctx) override {
        sub_ = agent::Events(ctx.event_bus)
                   .subscribe<agent::TurnEndedEvent>(
                       [this](const agent::TurnEndedEvent&) { ++turns_; });
        return true;
    }
    void shutdown() override { sub_.release(); }   // or just let it drop

private:
    agent::Subscription sub_;
    int turns_ = 0;
};
```

Interceptors run before observers and may mutate a payload or cancel the event;
returning `false` cancels it:

```cpp
sub_ = agent::Events(ctx.event_bus).intercept<agent::ToolRequestedEvent>(
    [](agent::ToolRequestedEvent& e) { return e.name != "danger"; });
```

Catalogue. **Fire sites are in `lib/agent.cpp` (loop), `lib/dispatch.cpp`
(tools), `lib/task_service.cpp` (background tasks) and
`lib/plugin_runtime.cpp` (plugin lifecycle)** unless noted:

| Event | Fires? | Notes |
|---|---|---|
| `TurnStartedEvent` | ✅ | payload carries the prompt (interceptable) |
| `TurnEndedEvent` | ✅ | `cancelled` flag |
| `MessageAddedEvent` | ✅ | every `Context::push` in loop and dispatch |
| `ToolRequestedEvent` | ✅ | before the approval gate; interceptable (args, cancel) |
| `ToolCompletedEvent` | ✅ | after execution; carries the result and duration |
| `LlmResponseEvent` | ✅ | status + token counts |
| `CompressionEvent` | ✅ | compression triggered |
| `CompressionCompletedEvent` | ✅ | compression finished |
| `ErrorRaisedEvent` | ✅ | observation only; classification stays in the dialect |
| `WatchReportEvent` | ✅ | a watch finished; carries owner/watch/task/report ids, state and headline. The host routes it by owner; the plugin keeps the report and never touches `Context` |
| `TaskStartedEvent` | ✅ | `Queued -> Running` in `TaskService`; carries id, kind, owner and label. One per transition, never per token |
| `TaskProgressEvent` | ✅ | the one-line progress field changed; the payload carries the line, not a token stream |
| `TaskCompletedEvent` | ✅ | a terminal non-cancel state; carries the id, state and bounded summary |
| `TaskCancelledEvent` | ✅ | `-> Cancelled` after the backend confirmed the stop; a backend that cannot stop yields `TaskCompletedEvent(Unknown)` |
| `PluginLoadedEvent` | ✅ | after a successful install pass, so the plugin is fully active |
| `PluginUnloadedEvent` | ✅ | only on a real deactivation — not an off-again toggle, not a failed install's rollback |
| `PluginFailedEvent` | ✅ | after the failed activation's rollback; carries the plugin id and the reason |

What you can rely on:

- Payloads are **typed**: no `void*` casts.
- Handlers run on the **thread that published** (the agent's owner thread for
  turn/tool/LLM events). Do not block. Long work goes to your own worker.
- `ToolRequested` fires **before** the approval gate: it means "the model asked",
  not "this will run".
- Hidden confirmation exchanges are never published.
- **There is no per-token event.** Streaming tokens remain the host UI's channel;
  a bus that fires per token would be a performance regression by design.
- Unsubscribed `publish()` is a single atomic load, cheap by construction.

---

## 4. Host services (talking to the user)

The agreed contract is a `PluginServices`-hosted UI service:

```cpp
// In a capability factory (or anywhere you hold a PluginServices&):
std::string key = services.ui->ask_secret({"Gemini API key", "Paste the key", ""});
int choice = services.ui->choose({"Pick a model", model_ids, 0});
bool ok = services.ui->confirm({"Overwrite the config?", "This cannot be undone"});
services.ui->notify(agent::UiLevel::Info, "Balance refreshed");
services.ui->post_to_ui([this] { snapshot_ = build_snapshot(); });
```

- Calls are blocking on *your* thread; the host shows the UI on its own thread
  and returns the answer. In a non-interactive CLI run they fail closed, the
  same way the bash tool's approval does.
- Use `post_to_ui` for anything the render callables will read: that is the
  sanctioned cross-thread update path.
- Never assume a terminal. Your plugin must work in the headless CLI.

---

## 5. Adding a provider (the flagship path)

**Every provider amber ships is a plugin**: there is no core provider list to
add to. `plugins/` holds the nine shipped providers, each small enough to read
in one sitting and each a template for the next:

| Plugin | What it shows |
|---|---|
| `plugins/custom/` | Presets only, no endpoint: the user's own endpoint, configured by file |
| `plugins/openrouter/` | Minimal vendor on a shared protocol (presets only, no dialect) + a per-key wallet |
| `plugins/kilocode/` | Shared protocol + a provider-specific feature (a wallet: one fetch, no poll loop) |
| `plugins/opencode_go/` | Shared protocol + a required conversation header (`x-opencode-session`) + an allowance (subscription usage windows) |
| `plugins/opencode_zen/` | Shared protocol, presets only (compatible models) |
| `plugins/commandcode/` | Shared protocol + an allowance (5h/weekly/monthly windows) |
| `plugins/deepseek/` | Shared protocol + a wallet (prepaid balance) |
| `plugins/anthropic/` | A vendor protocol the plugin itself provides |
| `plugins/gemini/` | A vendor protocol with a different streaming model, usage shape and model listing |

The other bundled plugins are not providers. The tool set is one plugin per
tunable unit, so a user can switch off exactly the tool they want to experiment
with: `plugins/tool_search/`, `plugins/tool_read/`, `plugins/tool_write/`,
`plugins/tool_bash/`, `plugins/tool_process/` (the one command spawn tool),
`plugins/tool_tasks/` (the one inventory: list, status, output, cancel and
wait), `plugins/tool_checkpoint/` (the `git_checkpoint` tool: list, diff and
approval-gated restore of amber's per-turn working-tree snapshots; the tool
resolves the running window's session through the run scope),
`plugins/tool_context/` (the
`context` tool, which lets the model name tool results the conversation has
stopped needing and leaves the plan on the host's shaping queue for the agent
to apply at its next request boundary), `plugins/tool_plan/`,
`plugins/tool_delegate/` (the `delegate` tool, a detached worker), `plugins/tool_skills/` and `plugins/tool_rate/` (the
`wait` and `throttle` tools, which expose the provider governor's one-off pause
and its interval/ceiling controls) (read_skill, list_skills and
write_skill, plus the prose that documents them — the tools resolve the running
agent's catalog through the run scope, so the plugin holds no host state). The
search backends follow the same rule, one plugin each:
`plugins/search_grep/` and `plugins/search_semantic/`. `plugins/web/` is the
built-in HTTP fetch/search provider: its `web_fetch` and `web_search` tools are
read-only, and its `web.provider` setting selects `builtin`, `cdp` or `off`;
`cdp` requires the external CDP plugin and the built-in tools fail closed while
it is selected. `plugins/mcp/` (category
`integration`) is the tool-source worked example: it owns the MCP client, and
its servers' discovered tools, its status segment, its `/plugin mcp` command
workspace, its plugin settings and its prompt block all arrive and leave with
it. Alongside
them: `plugins/project_instructions/` (category `context`: it reads the
workspace's `AGENTS.md` once and carries it as a session-fixed System block, so
the agent works to the project's own conventions instead of re-deriving them —
the block is cached because it rides in every turn, and disabling the plugin
takes it away), `plugins/project_index/` (category `domain`: amber's own notes
about the project — how it runs, where its parts and artefacts live, which
library entries apply — read from the project's private state once per session,
with the provenance line reporting a source that has moved; its tools
(`index_init`, `index_add`, `index_update`, `index_remove`, `index_show`) and its
`/plugin project_index show|refresh` commands arrive and leave with it),
`plugins/research/` (the bounded research session: a durable charter, plan and decision snapshot under the project state, the `/research status|legs|inspect|start|approve|plan|run|pause|resume|cancel|export|launch|reconcile` commands, a read-only panel and a status segment; `launch` admits a controlled fixture leg through the host-owned `HostAdmissionPort` over TaskService/SubAgentExecutor with a durably reserved attempt, one-time task binding and idempotent snapshot reconciliation; the plugin holds no agent and performs no model call itself), `plugins/clock/` (the bar's right-edge readout),
`plugins/cache/` (category `observability`: the recent prompt-cache reuse
gauge — a rolling window of the last calls inside the provider cache TTL, a
bottom-bar segment, a `/plugin cache` readout and `metric`/`samples` settings;
it contributes nothing and hides when the provider reports no cache counters),
`plugins/watch/` (category `observability`: background command/PR watches, a
deterministic journal, a one-shot read-only observer, a panel and the start-only
`watch` tool; the core `tasks` inventory and status segment are the inspect
surface. Its spec is `watch-observer.md`),
`plugins/metrics/` (an event-observing plugin with no contributions),
`plugins/hello/` (the `/plugin hello` command example), `plugins/amber_self/` (the
`amber-self` plugin: it contributes the `amber-config` skill, whose body is
rendered from the same table `/get config paths` prints) and
`plugins/git_timeline/` (the `git-timeline` plugin: the snapshot/history
playbook as a skill, so its depth is activation-tier rather than resident
prose). That is 35 bundled plugins in total.

Steps:

1. **Config-only first.** If the endpoint speaks the OpenAI wire protocol
   (`/chat/completions`, bearer auth, OpenAI SSE), a *user* needs no code at all:
   a provider file is enough. A plugin is for what amber should ship.
2. **New plugin directory** (`plugins/<id>/`, plus its object in `Makefile.in`;
   the compile rule is generic).
3. **Decide the dialect question:** does the endpoint speak the shared `openai`
   protocol (pass no dialect factory: presets only) or its own (write the
   dialect: `chat_url`, `models_url`, `auth_headers`, `build_chat_body`,
   `parse_completion`, `make_decoder`, `parse_models_response`, `parse_usage`,
   `is_retryable`, `context_overflow_hint`)?
4. **Declare the capability** and add it to `make_bundled_plugins()`.
5. **Test it hermetically**: body/parse/stream fixtures like
   `tests/dialect_gemini_test.cpp`, plus a registration test. No live network in
   `make test`.
6. **Prove the seam held:** your diff must not touch `lib/http_transport.cpp`,
   the agent loop, or the TUI. If it does, the framework, not your plugin, is
   missing an extension point; say so in the PR instead of working around it.

---

## 6. External plugins (available today)

External plugins are executables speaking newline-delimited JSON-RPC 2.0 over
stdio. Full protocol: **`docs/spec/plugins/README.md`**. Minimal shape:

```
~/.config/amber/plugins/hello/
├── manifest.json      # id, name, version, protocol_version, main, tools[]
└── hello-plugin       # executable, chmod +x
```

Methods: `initialize`, `tool.call`, `shutdown` (others return
`Method not found`). A tool call returns the standard envelope:

```json
{"id": 2, "result": {"ok": true, "output": "Hello, world!", "meta": {}}}
```

Manage with `/get plugin list|info` and `/set plugin on|off|install|uninstall`. Tools appear
to the agent as `plugin_<id>_<name>`; the agent prompt advertises them when the
plugin is enabled. The process starts on the first tool call; activation itself
does not block. Disabling cancels an in-flight call and kills a process that
ignores shutdown after a one-second grace, so the toggle stays responsive.

**External plugins are tools-only at 1.0.** A manifest `completion` subtree is
parsed for compatibility but is not mounted; the host binds no actions for the
subprocess tier. Expose behaviour through tools. A slash-command workspace is a
**core plugin** extension point (`CommandCapability`, `plugin-framework.md`), not
an external one. This is the deliberate shape of PF-5.4; see
`docs/spec/plugins/README.md`.

---

## 7. Rules the framework enforces

| Rule | Why |
|---|---|
| Declare capabilities; let the runtime install them | Only the ledger can guarantee clean disable |
| No screen access, no ncurses, no widget calls | Plugins must run headless; UI goes through host services |
| Render callables are pure and fast | They run inside frame composition |
| Never mutate `Context` | It is a sealed, hash-chained stack (`docs/spec/context/…`); prompt contributions go on the prompt copy |
| No per-token work | The streaming path is the hot path |
| No global key interception | Untestable and hostile to the user's UI |
| No blocking in event handlers | Events fire on the agent's owner thread |
| Errors are returned, not thrown | `ToolResult`/`InstallResult` conventions in `AGENTS.md` |

---

## 8. Testing your plugin

- **Unit**: capabilities against a fake `PluginServices`; assert what you
  contribute and that removal is total.
- **Hermetic integration**: register your plugin in a `Runtime`, drive a turn
  with the fake LLM client (`tests/fake_llm.h`), assert observable effects. No
  network, ever.
- **Dialect tests** (providers): pure body/parse/stream fixtures.
- **Regression**: run `make test`, your plugin's contributions must not leak
  into other tests (the ledger test exists to catch exactly this).

Every contribution lands with a failing test first (red), then the
implementation (green), then a PR that keeps
`make clean && make && make test && make lint && make analyze && make check`
green on g++ and clang++.

---

## 9. Review checklist for plugin PRs

- [ ] Plugin depends only on the public plugin API, no `tui/` includes, no
      reaching into `Tui` internals.
- [ ] Every contribution goes through a capability; nothing is registered in
      `initialize` outside the ledger.
- [ ] Render callables are pure; cross-thread state is synchronized by the host.
- [ ] No blocking, no I/O in event handlers.
- [ ] Tests: contribution, removal, and one hermetic end-to-end path.
- [ ] The availability table in this guide is updated in the same PR if a
      capability's status changed.
- [ ] Zero new clang-tidy/cppcheck findings; size limits respected (class ≤200
      lines, method ≤10 lines).

---

## 10. Where to look

| Question | Document |
|---|---|
| What is the framework, exactly? | `docs/spec/plugins/plugin-framework.md` |
| What is being built when? | `docs/plugin-framework-tracker.md` |
| Provider wire protocols | `docs/spec/llm-client/dialect.md` |
| External plugin protocol | `docs/spec/plugins/README.md` |
| Engineering standards, TDD workflow | `AGENTS.md` |
| Command-tree rules | `AGENTS.md` (command tree architecture) |
