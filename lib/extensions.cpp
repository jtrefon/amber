#include "agent/extensions.h"

#include "agent/dialect.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace agent {

// ---------------------------------------------------------------------------
// PromptRegistry
// ---------------------------------------------------------------------------

Contribution PromptRegistry::add(const std::string& owner, const std::string& id, int priority,
                                 Render render, PromptPlacement placement) {
    std::scoped_lock lk(mtx_);
    Block block;
    block.owner = owner;
    block.id = id;
    block.priority = priority;
    block.placement = placement;
    block.seq = next_seq_++;
    block.render = std::move(render);
    blocks_.push_back(std::move(block));
    // Stable ordering: priority first, registration order to break ties, so
    // two plugins at the same priority never swap places between turns.
    std::stable_sort(blocks_.begin(), blocks_.end(), [](const Block& a, const Block& b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return a.seq < b.seq;
    });

    Contribution c;
    c.kind = CapabilityKind::PromptBlock;
    c.name = id;
    c.remove = [this, owner, id] {
        std::scoped_lock lk(mtx_);
        blocks_.erase(
            std::remove_if(blocks_.begin(), blocks_.end(),
                           [&](const Block& b) { return b.owner == owner && b.id == id; }),
            blocks_.end());
    };
    return c;
}

std::vector<std::string> PromptRegistry::render_all(PromptPlacement placement) const {
    // Snapshot the callables under the lock, then invoke them outside it: a
    // render callback that re-entered the registry must not deadlock, and
    // plugin code never runs while the registry lock is held.
    std::vector<Render> pending;
    {
        std::scoped_lock lk(mtx_);
        for (const auto& block : blocks_)
            if (block.placement == placement && block.render)
                pending.push_back(block.render);
    }
    std::vector<std::string> out;
    for (const auto& render : pending) {
        std::string text = render();
        if (!text.empty())
            out.push_back(std::move(text));
    }
    return out;
}

std::vector<ExtensionItem> PromptRegistry::items() const {
    std::scoped_lock lk(mtx_);
    std::vector<ExtensionItem> out;
    out.reserve(blocks_.size());
    for (const auto& block : blocks_) {
        out.push_back({CapabilityKind::PromptBlock, block.owner, block.id,
                       "priority " + std::to_string(block.priority)});
    }
    return out;
}

std::size_t PromptRegistry::size() const {
    std::scoped_lock lk(mtx_);
    return blocks_.size();
}

// ---------------------------------------------------------------------------
// StatusRegistry
// ---------------------------------------------------------------------------

Contribution StatusRegistry::add(const std::string& owner, const std::string& id, int priority,
                                 int drop_priority, Render render, StatusPlacement placement) {
    Entry entry;
    entry.owner = owner;
    entry.id = id;
    entry.priority = priority;
    entry.drop_priority = drop_priority;
    entry.align = placement.align;
    entry.zone = placement.zone;
    entry.seq = next_seq_++;
    entry.render = std::move(render);
    entries_.push_back(std::move(entry));
    // Priority first, registration order to break ties, so two segments at the
    // same priority never swap places between frames.
    std::stable_sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return a.seq < b.seq;
    });

    Contribution c;
    c.kind = CapabilityKind::StatusSegment;
    c.name = id;
    c.remove = [this, owner, id] {
        entries_.erase(
            std::remove_if(entries_.begin(), entries_.end(),
                           [&](const Entry& e) { return e.owner == owner && e.id == id; }),
            entries_.end());
    };
    return c;
}

std::vector<StatusSegment> StatusRegistry::render(const StatusSnapshot& snapshot) const {
    std::vector<StatusSegment> out;
    for (const auto& entry : entries_) {
        if (!entry.render)
            continue;
        StatusText text = entry.render(snapshot);
        if (text.text.empty())
            continue; // a segment may decline to appear
        out.push_back({entry.id, std::move(text.text), text.tone, entry.drop_priority, entry.align,
                       entry.zone, std::move(text.runs)});
    }
    return out;
}

std::vector<ExtensionItem> StatusRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) {
        out.push_back({CapabilityKind::StatusSegment, entry.owner, entry.id,
                       "priority " + std::to_string(entry.priority)});
    }
    return out;
}

// ---------------------------------------------------------------------------
// WalletRegistry
// ---------------------------------------------------------------------------

WalletSnapshot WalletSnapshot::of_balance(double amount, std::string currency) {
    WalletSnapshot snapshot;
    snapshot.credits_balance = amount;
    snapshot.currency = std::move(currency);
    return snapshot;
}

Contribution WalletRegistry::add(const std::string& owner, Fetch fetch) {
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
                       [&](const std::pair<std::string, Fetch>& e) { return e.first == owner; }),
        entries_.end());
    entries_.emplace_back(owner, std::move(fetch));

    Contribution c;
    c.kind = CapabilityKind::Wallet;
    c.name = owner;
    c.remove = [this, owner] {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [&](const std::pair<std::string, Fetch>& e) {
                                          return e.first == owner;
                                      }),
                       entries_.end());
    };
    return c;
}

const WalletRegistry::Fetch* WalletRegistry::find(const std::string& owner) const {
    for (const auto& entry : entries_) {
        if (entry.first == owner)
            return &entry.second;
    }
    return nullptr;
}

std::vector<ExtensionItem> WalletRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) {
        out.push_back(
            {CapabilityKind::Wallet, entry.first, "wallet", "balance and/or quota windows"});
    }
    return out;
}

// ---------------------------------------------------------------------------
// SearchBackendRegistry
// ---------------------------------------------------------------------------

Contribution SearchBackendRegistry::add(const std::string& owner, const std::string& mode,
                                        Factory factory) {
    std::scoped_lock lock(mutex_);
    Entry entry;
    entry.owner = owner;
    entry.factory = std::move(factory);
    entry.seq = next_seq_++;
    entries_[mode] = std::move(entry);
    // A live mode cannot be "unavailable": re-registering (a plugin re-enabled)
    // clears the mark, exactly as register_dialect does for flavors.
    unavailable_.erase(mode);

    Contribution c;
    c.kind = CapabilityKind::SearchBackend;
    c.name = mode;
    c.remove = [this, mode, owner] { remove_owned(mode, owner); };
    return c;
}

void SearchBackendRegistry::declare(const std::string& mode, const std::string& owner) {
    if (mode.empty() || owner.empty())
        return;
    std::scoped_lock lock(mutex_);
    if (entries_.count(mode))
        return; // someone provides it right now
    unavailable_[mode] = owner;
}

void SearchBackendRegistry::remove_owned(const std::string& mode, const std::string& owner) {
    std::scoped_lock lock(mutex_);
    auto it = entries_.find(mode);
    // Only the owner's own entry goes: a mode another plugin has taken over
    // stays with its new owner (the ledger's contract, identity-scoped).
    if (it == entries_.end() || it->second.owner != owner)
        return;
    entries_.erase(it);
    if (!owner.empty())
        unavailable_[mode] = owner; // known, but switched off
}

std::unique_ptr<SearchBackend> SearchBackendRegistry::create(const std::string& mode) const {
    Factory factory;
    {
        std::scoped_lock lock(mutex_);
        auto it = entries_.find(mode);
        if (it == entries_.end())
            return nullptr;
        factory = it->second.factory;
    }
    return factory ? factory() : nullptr;
}

std::vector<std::string> SearchBackendRegistry::available() const {
    std::scoped_lock lock(mutex_);
    std::vector<std::string> modes;
    modes.reserve(entries_.size());
    for (const auto& [mode, _] : entries_)
        modes.push_back(mode);
    return modes;
}

std::string SearchBackendRegistry::unavailable_reason(const std::string& mode) const {
    std::scoped_lock lock(mutex_);
    if (entries_.count(mode))
        return {}; // currently provided
    auto it = unavailable_.find(mode);
    if (it == unavailable_.end())
        return {}; // nobody provides it: unknown, not disabled
    return "search mode '" + mode + "' is provided by plugin '" + it->second +
           "', which is disabled - enable it with /set plugin " + it->second + " on";
}

std::vector<ExtensionItem> SearchBackendRegistry::items() const {
    std::scoped_lock lock(mutex_);
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& [mode, entry] : entries_)
        out.push_back({CapabilityKind::SearchBackend, entry.owner, mode, "search backend"});
    return out;
}

std::size_t SearchBackendRegistry::size() const noexcept {
    std::scoped_lock lock(mutex_);
    return entries_.size();
}

SearchBackendProvider
make_search_backend_provider(const std::shared_ptr<SearchBackendRegistry>& registry) {
    SearchBackendProvider provider;
    // Both callables capture the shared_ptr, so whatever holds the provider
    // keeps the table alive (see search_backend.h).
    provider.modes = [registry] { return registry->available(); };
    provider.resolve = [registry](const std::string& mode) {
        SearchBackendLookup lookup;
        if (auto backend = registry->create(mode)) {
            lookup.backend = std::move(backend);
            return lookup;
        }
        const std::string disabled = registry->unavailable_reason(mode);
        if (!disabled.empty()) {
            lookup.error = disabled;
            return lookup;
        }
        std::string enabled;
        for (const auto& m : registry->available())
            enabled += (enabled.empty() ? "" : ", ") + m;
        lookup.error = enabled.empty()
                           ? "no search backend is enabled (requested mode: '" + mode + "')"
                           : "unknown search mode '" + mode + "' (enabled: " + enabled + ")";
        return lookup;
    };
    return provider;
}

// ---------------------------------------------------------------------------
// PanelRegistry
// ---------------------------------------------------------------------------

Contribution PanelRegistry::add(const std::string& owner, PanelSpec spec) {
    Entry entry;
    entry.owner = owner;
    entry.spec = std::move(spec);
    entry.seq = next_seq_++;
    const std::string id = entry.spec.id;
    entries_.push_back(std::move(entry));

    Contribution c;
    c.kind = CapabilityKind::Panel;
    c.name = id;
    c.remove = [this, owner, id] {
        entries_.erase(
            std::remove_if(entries_.begin(), entries_.end(),
                           [&](const Entry& e) { return e.owner == owner && e.spec.id == id; }),
            entries_.end());
    };
    return c;
}

const PanelSpec* PanelRegistry::find(const std::string& id) const {
    for (const auto& entry : entries_) {
        if (entry.spec.id == id)
            return &entry.spec;
    }
    return nullptr;
}

std::vector<PanelSpec> PanelRegistry::all() const {
    std::vector<PanelSpec> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_)
        out.push_back(entry.spec);
    return out;
}

std::vector<ExtensionItem> PanelRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) {
        out.push_back({CapabilityKind::Panel, entry.owner, entry.spec.id, entry.spec.title});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

Contribution SettingsRegistry::add(const std::string& owner, std::vector<PluginSettingSpec> specs) {
    for (auto& spec : specs) {
        if (spec.key.empty())
            continue;
        entries_.push_back({owner, std::move(spec)});
    }
    Contribution c;
    c.kind = CapabilityKind::Settings;
    c.name = "settings";
    c.remove = [this, owner] {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [&](const Entry& e) { return e.owner == owner; }),
                       entries_.end());
    };
    return c;
}

const SettingsRegistry::Entry* SettingsRegistry::find(const std::string& owner,
                                                      const std::string& key) const {
    for (const auto& e : entries_)
        if (e.owner == owner && e.spec.key == key)
            return &e;
    return nullptr;
}

std::string SettingsRegistry::get(const std::string& owner, const std::string& key) const {
    const Entry* e = find(owner, key);
    if (!e)
        return {};
    return e->spec.get ? e->spec.get() : e->spec.value;
}

namespace {
bool setting_value_allowed(const PluginSettingSpec& spec, const std::string& value) {
    if (!spec.choices.empty())
        return std::find(spec.choices.begin(), spec.choices.end(), value) != spec.choices.end();
    if (spec.type == "bool")
        return value == "1" || value == "true" || value == "on" || value == "0" ||
               value == "false" || value == "off";
    return true;
}
} // namespace

bool SettingsRegistry::set(const std::string& owner, const std::string& key,
                           const std::string& value) {
    for (auto& e : entries_) {
        if (e.owner != owner || e.spec.key != key)
            continue;
        if (!setting_value_allowed(e.spec, value))
            return false;
        if (e.spec.set && !e.spec.set(value))
            return false;
        e.spec.value = value;
        return true;
    }
    return false;
}

std::vector<SettingsRegistry::Entry> SettingsRegistry::all() const {
    return entries_;
}

std::vector<ExtensionItem> SettingsRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_)
        out.push_back(
            {CapabilityKind::Settings, e.owner, e.spec.key, e.spec.type + "  " + e.spec.help});
    return out;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

Contribution CommandRegistry::add(const std::string& owner, CommandSpec spec) {
    const std::string name = spec.name;
    Entry entry;
    entry.owner = owner;
    entry.spec = std::move(spec);
    entries_.push_back(std::move(entry));

    Contribution c;
    c.kind = CapabilityKind::Command;
    c.name = name;
    c.remove = [this, owner, name] {
        entries_.erase(
            std::remove_if(entries_.begin(), entries_.end(),
                           [&](const Entry& e) { return e.owner == owner && e.spec.name == name; }),
            entries_.end());
    };
    return c;
}

std::vector<ExtensionItem> CommandRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_)
        out.push_back({CapabilityKind::Command, entry.owner, entry.spec.name,
                       "/plugin " + entry.owner + "  (" +
                           std::to_string(entry.spec.handlers.size()) + " handler(s))"});
    return out;
}

// ---------------------------------------------------------------------------
// Keybindings
// ---------------------------------------------------------------------------

Contribution KeybindingRegistry::add(const std::string& owner, KeyBinding binding) {
    for (const auto& entry : entries_) {
        if (entry.binding.key == binding.key && entry.binding.scope == binding.scope &&
            entry.binding.when == binding.when) {
            ++collisions_;
            break;
        }
    }
    const std::string key = binding.key;
    binding.owner = owner;
    entries_.push_back(Entry{owner, std::move(binding)});
    Contribution c;
    c.kind = CapabilityKind::Keybinding;
    c.name = key;
    c.remove = [this, owner, key] {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [&](const Entry& e) {
                                          return e.owner == owner && e.binding.key == key;
                                      }),
                       entries_.end());
    };
    return c;
}

std::vector<ExtensionItem> KeybindingRegistry::items() const {
    std::vector<ExtensionItem> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_)
        out.push_back({CapabilityKind::Keybinding, entry.owner, entry.binding.key,
                       entry.binding.action + "  [" + entry.binding.scope + "]"});
    return out;
}

// ---------------------------------------------------------------------------
// PluginServices
// ---------------------------------------------------------------------------

PluginServices::PluginServices(ToolRegistry& tools, PromptRegistry& prompts, StatusRegistry& status,
                               PanelRegistry& panels, WalletRegistry& wallets,
                               std::shared_ptr<SearchBackendRegistry> search_backends,
                               EventBus& events, CommandRegistry& commands) noexcept
    : tools_(&tools), prompts_(&prompts), status_(&status), panels_(&panels), wallets_(&wallets),
      search_backends_(std::move(search_backends)), events_(&events), commands_(&commands) {}

KeybindingRegistry& PluginServices::keybindings() noexcept {
    // A bare host that never declared bindings gets a stable empty registry,
    // so a capability can install without a null check.
    static KeybindingRegistry empty;
    return keybindings_ ? *keybindings_ : empty;
}

SearchBackendProvider PluginServices::search_backend_provider() const {
    return make_search_backend_provider(search_backends_);
}

// ---------------------------------------------------------------------------
// Capabilities
// ---------------------------------------------------------------------------

namespace {

ToolMeta meta_for_tool(const ToolCapability::Meta& declared, const std::string& tool_name) {
    const auto it = declared.find(tool_name);
    return it == declared.end() ? ToolMeta{} : it->second;
}

} // namespace

ToolCapability::ToolCapability(std::string name, Factory factory, Meta meta)
    : name_(std::move(name)), meta_(std::move(meta)), factory_(std::move(factory)) {}

namespace {

// Register the factory's tools under the contributing plugin's id and return
// the names registered. Ownership is what lets the ledger unwind without
// reaching across plugins: two of them may contribute the same tool name (the
// later registration wins), and the one that lost the name must not remove the
// winner's tool on its way out.
std::vector<std::string> register_owned_tools(std::vector<std::unique_ptr<Tool>> tools,
                                              ToolRegistry& registry, const std::string& owner,
                                              const ToolCapability::Meta& declared) {
    std::vector<std::string> registered;
    registered.reserve(tools.size());
    for (auto& tool : tools) {
        if (!tool)
            continue;
        registered.push_back(tool->name());
        // The meta travels with the registration, so the UI reads the verb the
        // plugin declared instead of keeping its own name->verb table.
        registry.register_tool(std::move(tool), owner, meta_for_tool(declared, registered.back()));
    }
    return registered;
}

} // namespace

InstallResult ToolCapability::install(PluginServices& services) {
    InstallResult r;
    if (!factory_) {
        r.error = "tool capability '" + name_ + "' has no factory";
        return r;
    }
    // The factory runs on every activation: install must be repeatable, because
    // disabling and re-enabling a plugin replays its declared capabilities.
    const std::string owner = services.owner();
    ToolRegistry* registry = &services.tools();
    const std::vector<std::string> registered =
        register_owned_tools(factory_(services), *registry, owner, meta_);
    if (registered.empty()) {
        // Nothing to install: the tool is gated off, not broken. The plugin
        // stays active with one fewer contribution.
        r.declined = true;
        return r;
    }

    r.ok = true;
    r.contribution.kind = CapabilityKind::Tool;
    r.contribution.name = registered.front();
    // Every tool this capability installed goes away together, and only these:
    // the ledger records one contribution, so its removal must undo all of them
    // and nothing else. Removal is owner-checked, so a name that was taken over
    // by another plugin stays with its new owner.
    r.contribution.remove = [registry, registered, owner] {
        for (const auto& name : registered)
            registry->remove_owned_tool(name, owner);
    };
    return r;
}

ToolSourceCapability::ToolSourceCapability(std::string name, Start start, Stop stop)
    : name_(std::move(name)), start_(std::move(start)), stop_(std::move(stop)) {}

InstallResult ToolSourceCapability::install(PluginServices& services) {
    InstallResult r;
    if (!start_) {
        r.error = "tool source capability '" + name_ + "' has no start";
        return r;
    }
    ToolPort* port = services.tool_port();
    if (!port) {
        // Nothing to discover into: a host that installs capabilities directly
        // owns no plugin whose set it could scope and unwind. That is "nothing
        // to install", not a broken plugin.
        r.declined = true;
        return r;
    }
    // The port belongs to this plugin and lives until it is deactivated; the
    // source keeps it and adds/removes for as long as it is enabled. The
    // runtime clears the port after the plugin's own stop has run (see
    // PluginRuntime::deactivate), so a source that joins its worker in stop
    // cannot race the removal of what that worker added.
    start_(services, *port);
    r.ok = true;
    r.contribution.kind = CapabilityKind::ToolSource;
    r.contribution.name = name_;
    if (stop_) {
        Stop stop = stop_;
        r.contribution.remove = [stop = std::move(stop)] { stop(); };
    }
    return r;
}

PromptBlockCapability::PromptBlockCapability(std::string id, int priority,
                                             PromptRegistry::Render render,
                                             PromptPlacement placement)
    : id_(std::move(id)), priority_(priority), render_(std::move(render)), placement_(placement) {}

InstallResult PromptBlockCapability::install(PluginServices& services) {
    InstallResult r;
    if (!render_) {
        r.error = "prompt block '" + id_ + "' has no renderer";
        return r;
    }
    r.contribution = services.prompts().add(services.owner(), id_, priority_, render_, placement_);
    r.ok = true;
    return r;
}

ProviderCapability::ProviderCapability(std::string flavor,
                                       std::function<std::unique_ptr<class Dialect>()> make_dialect,
                                       std::vector<Preset> presets)
    : flavor_(std::move(flavor)), make_dialect_(std::move(make_dialect)),
      presets_(std::move(presets)) {}

// Out-of-line so the header needs only a forward declaration of Dialect.
ProviderCapability::~ProviderCapability() = default;

InstallResult ProviderCapability::install(PluginServices& services) {
    InstallResult r;
    if (flavor_.empty()) {
        r.error = "provider capability needs a flavor";
        return r;
    }
    const std::string owner = services.owner();
    // A factory means this plugin *provides* the protocol; without one it only
    // speaks a protocol someone else provides (the shared openai dialect).
    const bool provides_dialect = static_cast<bool>(make_dialect_);
    if (provides_dialect)
        register_dialect(flavor_, make_dialect_, owner);
    for (const auto& preset : presets_) {
        Provider p;
        p.name = preset.name;
        p.api_base = preset.api_base;
        p.default_model = preset.default_model;
        p.requires_key = preset.requires_key;
        p.builtin = true;
        p.flavor = flavor_;
        p.session_header = preset.session_header;
        register_provider_preset(p, owner);
    }

    r.ok = true;
    r.contribution.kind = CapabilityKind::Provider;
    r.contribution.name = flavor_;
    r.contribution.remove = [owner, flavor = flavor_, provides_dialect] {
        // Take back exactly this plugin's contribution: the dialect it
        // provided (marked unavailable, so a provider file pointing at it fails
        // loudly rather than speaking another protocol) and its preset rows.
        // A presets-only provider leaves the shared dialect alone.
        if (provides_dialect)
            unregister_dialect(flavor, owner);
        unregister_provider_presets_for(owner);
    };
    return r;
}

SkillCapability::SkillCapability(SystemSkill skill) : skill_(std::move(skill)) {}

InstallResult SkillCapability::install(PluginServices& services) {
    InstallResult r;
    if (skill_.name.empty() || !is_kebab_name(skill_.name)) {
        r.error = "skill capability needs a kebab-case name";
        return r;
    }
    const std::string owner = services.owner();
    register_system_skill(skill_, owner);
    r.ok = true;
    r.contribution.kind = CapabilityKind::Skill;
    r.contribution.name = skill_.name;
    r.contribution.remove = [owner] { unregister_system_skills_for(owner); };
    return r;
}

StatusSegmentCapability::StatusSegmentCapability(std::string id, int priority, int drop_priority,
                                                 StatusRegistry::Render render,
                                                 StatusPlacement placement)
    : id_(std::move(id)), priority_(priority), drop_priority_(drop_priority), placement_(placement),
      render_(std::move(render)) {}

InstallResult StatusSegmentCapability::install(PluginServices& services) {
    InstallResult r;
    if (id_.empty() || !render_) {
        r.error = "status segment capability needs an id and a renderer";
        return r;
    }
    r.contribution = services.status().add(services.owner(), id_, priority_, drop_priority_,
                                           render_, placement_);
    r.ok = true;
    return r;
}

WalletCapability::WalletCapability(WalletRegistry::Fetch fetch) : fetch_(std::move(fetch)) {}

InstallResult WalletCapability::install(PluginServices& services) {
    InstallResult r;
    if (!fetch_) {
        r.error = "wallet capability needs a fetch";
        return r;
    }
    const std::string owner = services.owner();
    r.contribution = services.wallets().add(owner, fetch_);
    r.ok = true;
    return r;
}

SearchBackendCapability::SearchBackendCapability(std::string mode, Factory factory)
    : mode_(std::move(mode)), factory_(std::move(factory)) {}

InstallResult SearchBackendCapability::install(PluginServices& services) {
    InstallResult r;
    if (mode_.empty() || !factory_) {
        r.error = "search backend capability needs a mode and a factory";
        return r;
    }
    // Copied, not moved: install is replayed on re-activation.
    r.contribution = services.search_backends().add(services.owner(), mode_, factory_);
    r.ok = true;
    return r;
}

PanelCapability::PanelCapability(PanelSpec spec) : spec_(std::move(spec)) {}

InstallResult PanelCapability::install(PluginServices& services) {
    InstallResult r;
    if (spec_.id.empty() || !spec_.lines) {
        r.error = "panel capability needs an id and a renderer";
        return r;
    }
    r.contribution = services.panels().add(services.owner(), spec_);
    r.ok = true;
    return r;
}

SettingsCapability::SettingsCapability(std::vector<PluginSettingSpec> specs)
    : specs_(std::move(specs)) {}

InstallResult SettingsCapability::install(PluginServices& services) {
    if (specs_.empty())
        return {false, true, {}, {}};
    InstallResult r;
    r.ok = true;
    r.contribution = services.settings().add(services.owner(), specs_);
    return r;
}

CommandCapability::CommandCapability(CommandSpec spec) : spec_(std::move(spec)) {}

KeybindingCapability::KeybindingCapability(KeyBinding binding) : binding_(std::move(binding)) {}

InstallResult KeybindingCapability::install(PluginServices& services) {
    InstallResult r;
    if (binding_.key.empty() || binding_.action.empty()) {
        r.error = "keybinding capability needs a key and an action";
        return r;
    }
    r.contribution = services.keybindings().add(services.owner(), binding_);
    r.ok = true;
    return r;
}

InstallResult CommandCapability::install(PluginServices& services) {
    InstallResult r;
    if (spec_.name.empty() || !spec_.subtree.is_object()) {
        r.error = "command capability needs a root and an object subtree";
        return r;
    }
    // Copied, not moved: the capability is installed again on re-activation.
    r.contribution = services.commands().add(services.owner(), spec_);
    r.ok = true;
    return r;
}

} // namespace agent
