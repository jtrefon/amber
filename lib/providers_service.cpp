
#include "agent/providers.h"

#include <algorithm>
#include <mutex>

#include "agent/config.h"

namespace agent {

namespace {

// Plugin-contributed presets. Guarded because a provider plugin can be toggled
// while the provider list is being read (spec invariant 12).
std::mutex& preset_mutex() {
    static std::mutex mtx;
    return mtx;
}

std::vector<std::pair<Provider, std::string>>& preset_table() {
    static std::vector<std::pair<Provider, std::string>> table; // preset, owner
    return table;
}

} // namespace

// Presets contributed by plugins (defined here so the service and the
// repository below share one table).
void register_provider_preset(const Provider& preset, const std::string& owner) {
    std::scoped_lock lock(preset_mutex());
    for (auto& entry : preset_table()) {
        if (entry.first.name == preset.name) {
            entry = {preset, owner};
            return;
        }
    }
    preset_table().emplace_back(preset, owner);
}

void unregister_provider_presets_for(const std::string& owner) {
    if (owner.empty())
        return;
    std::scoped_lock lock(preset_mutex());
    auto& table = preset_table();
    table.erase(std::remove_if(
                    table.begin(), table.end(),
                    [&](const std::pair<Provider, std::string>& e) { return e.second == owner; }),
                table.end());
}

std::vector<Provider> plugin_provider_presets() {
    std::scoped_lock lock(preset_mutex());
    std::vector<Provider> out;
    for (const auto& entry : preset_table())
        out.push_back(entry.first);
    return out;
}

namespace {

// Adapter: plugin-contributed presets as a repository, so they merge into the
// provider list exactly like the built-in and file layers.
class PluginProviderRepository : public ProviderRepository {
public:
    std::vector<Provider> all() const override { return plugin_provider_presets(); }

    std::optional<Provider> find(const std::string& name) const override {
        for (const auto& p : plugin_provider_presets())
            if (p.name == name)
                return p;
        return std::nullopt;
    }

    // Read-only layer: plugin presets come from the plugin, not from here.
    bool save(const Provider&) override { return false; }
    bool remove(const std::string&) override { return false; }
};

} // namespace

ProviderService::ProviderService(std::vector<std::unique_ptr<ProviderRepository>> repos,
                                 std::unique_ptr<ModelCatalog> catalog)
    : repos_(std::move(repos)), catalog_(std::move(catalog)) {}

ProviderService::~ProviderService() = default;

std::vector<Provider> ProviderService::available() const {
    // Later repositories override earlier ones on name collisions. A definition
    // that names no flavor inherits the one it overrides -- a provider file
    // written before the flavor was carried through a save says nothing, and
    // must not revert a preset's protocol to the openai baseline.
    std::vector<Provider> out;
    for (const auto& repo : repos_) {
        for (const auto& p : repo->all()) {
            auto it = std::find_if(out.begin(), out.end(),
                                   [&](const Provider& e) { return e.name == p.name; });
            if (it == out.end()) {
                out.push_back(p);
            } else {
                Provider merged = p;
                if (merged.flavor.empty())
                    merged.flavor = it->flavor;
                // A file overrides a same-named preset, but a preset capability
                // it does not name (the session header) still travels with the
                // provider: the file has no field to author it.
                if (merged.session_header.empty())
                    merged.session_header = it->session_header;
                *it = std::move(merged);
            }
        }
    }
    for (auto& p : out) {
        if (p.flavor.empty())
            p.flavor = "openai";
    }
    return out;
}

std::optional<Provider> ProviderService::find(const std::string& name) const {
    std::optional<Provider> found;
    for (const auto& repo : repos_) {
        if (auto p = repo->find(name)) {
            if (p->flavor.empty() && found)
                p->flavor = found->flavor;
            if (p->session_header.empty() && found)
                p->session_header = found->session_header;
            found = *p;
        }
    }
    if (found && found->flavor.empty())
        found->flavor = "openai";
    return found;
}

ProviderSelection ProviderService::select(const std::string& name) const {
    ProviderSelection sel;
    const auto p = find(name);
    if (!p) {
        sel.error = "unknown provider: " + name;
        return sel;
    }
    sel.provider = *p;
    if (p->api_base.empty()) {
        sel.error = "provider '" + name +
                    "' has no endpoint configured (set one via /provider "
                    "add or amber.conf)";
        return sel;
    }
    // A file that was written before the form validated its URL (or edited by
    // hand) would otherwise reach curl, which answers "URL using bad/illegal
    // format or missing URL" without naming the provider or the field.
    if (const std::string base_error = api_base_error(p->api_base); !base_error.empty()) {
        sel.error = "provider '" + name + "': " + base_error + " (edit it with /provider edit " +
                    name + ")";
        return sel;
    }
    if (p->requires_key && p->api_key.empty())
        sel.warning = "provider '" + name + "' requires an API key";
    return sel;
}

bool ProviderService::save(const Provider& p) {
    for (auto it = repos_.rbegin(); it != repos_.rend(); ++it) {
        if ((*it)->save(p))
            return true;
    }
    return false;
}

bool ProviderService::remove(const std::string& name) {
    bool removed = false;
    for (auto& repo : repos_)
        if (repo->find(name))
            removed |= repo->remove(name);
    return removed;
}

bool ProviderService::remember_model(const std::string& provider, const std::string& model) {
    const auto p = find(provider);
    if (!p)
        return false;
    Provider updated = *p;
    updated.default_model = model;
    return save(updated);
}

bool ProviderService::validate(const std::string& name) {
    const auto p = find(name);
    if (!p || p->api_base.empty())
        return false;
    return !catalog_->list_models(*p).empty();
}

void adopt_provider_preset(Config& cfg) {
    if (cfg.provider_name.empty())
        return;
    const auto found = make_default_provider_service(cfg)->find(cfg.provider_name);
    if (!found)
        return;
    cfg.session_header = found->session_header;
    if (cfg.flavor.empty())
        cfg.flavor = found->flavor;
}

void apply_selection(Config& cfg, const ProviderSelection& sel) {
    // A credential belongs to the provider that owns it. Switching away clears
    // the previous provider's key before the new definition's own key is
    // applied; keeping it is how one provider's token reached the global config
    // under another provider's name (land_provider_switch). Re-selecting the
    // active provider keeps the live key, which may exist only in the global
    // config (its file carries none).
    const bool same_provider = cfg.provider_name == sel.provider.name;
    if (!same_provider)
        cfg.api_key.clear();
    cfg.provider_name = sel.provider.name;
    if (!sel.provider.api_base.empty()) {
        cfg.api_base = sel.provider.api_base;
        // The endpoint belongs to the provider definition, not to the project:
        // a workspace amber.conf is a base layer and must not redirect it
        // (load_workspace_defaults).
        cfg.api_base_from_provider = true;
    }
    if (!sel.provider.api_key.empty())
        cfg.api_key = sel.provider.api_key;
    // Auto-load the last-used model for this provider.
    if (!sel.provider.default_model.empty()) {
        cfg.model = sel.provider.default_model;
        cfg.model_explicit = true;
    }
    // The window belongs to the provider's endpoint/model pair, so a switch
    // clears an unpinned value even when the provider has no default. Keeping
    // the previous provider's number is what made the gauge and the gate lie.
    // The listing's loaded limit is unknown until the new endpoint answers.
    cfg.context_limit = 0;
    if (!cfg.context_explicit)
        cfg.context_size =
            sel.provider.default_context_size > 0 ? sel.provider.default_context_size : 0;
    // Capabilities are the next listing's to advertise; keeping the previous
    // provider's would be a guess.
    cfg.model_max_output = 0;
    cfg.model_reasoning = {};
    cfg.model_supported_parameters.clear();
    cfg.model_line.clear();
    cfg.model_verbosity.clear();
    cfg.model_verbosity_levels.clear();
    cfg.model_api.clear();
    cfg.model_api_base.clear();
    // The dialect the client resolves travels with the provider, so a provider
    // contributed by a plugin needs nothing from a table in the core. Derived
    // on every selection, never persisted. The session header name travels the
    // same way; its value is the running conversation's id.
    cfg.flavor = sel.provider.flavor;
    cfg.session_header = sel.provider.session_header;
}

Config provider_edit_seed(const Config& active, const Provider& editing) {
    Config seed;
    seed.provider_name = editing.name;
    seed.api_base = editing.api_base;
    // The edited definition's own credential, never the active provider's: a
    // form for gemini must not open pre-filled with the kilocode token.
    seed.api_key = editing.api_key;
    seed.model = editing.default_model;
    seed.flavor = editing.flavor;
    seed.context_size = editing.default_context_size;
    // A provider default is an auto value (config.cpp:206), never a user pin.
    // Marking it explicit here used to freeze the endpoint's n_ctx into the
    // global config on the next save, so a smaller model could not resize it.
    if (editing.name == active.provider_name) {
        // The live connection is the truth for the provider in use: its key may
        // live in the global config, and its endpoint/model may have moved since
        // the file was written.
        seed.api_base = active.api_base;
        seed.api_key = active.api_key;
        seed.model = active.model;
        seed.model_explicit = active.model_explicit;
        seed.context_size = active.context_size;
        seed.context_explicit = active.context_explicit;
    } else if (seed.api_base.empty()) {
        // A definition with no endpoint of its own (custom) is a name for the
        // gateway already configured; the convenience is the endpoint only.
        seed.api_base = active.api_base;
    }
    return seed;
}

Provider provider_from_edit(const Provider& existing, const Config& cfg, bool builtin) {
    Provider p;
    p.name = cfg.provider_name;
    p.api_base = cfg.api_base;
    p.api_key = cfg.api_key;
    // A provider that required a key still requires one after an edit that left
    // the field empty: clearing the key must not turn it into a keyless
    // provider, which would stop the key prompt from ever firing again.
    p.requires_key = existing.requires_key || !cfg.api_key.empty();
    p.default_model = cfg.model;
    p.default_context_size = cfg.context_size;
    p.builtin = builtin;
    p.flavor = existing.flavor;
    // A capability, not a user field: an edit must not drop the header the
    // provider's plugin declared.
    p.session_header = existing.session_header;
    return p;
}

bool seed_provider(const std::string& name, const Config& connection) {
    if (name.empty())
        return false;
    Provider p;
    p.name = name;
    p.api_base = connection.api_base;
    p.api_key = connection.api_key;
    p.default_model = connection.model;
    p.default_context_size = connection.context_size;
    // The seeded file is a copy of the connection, protocol included, so it
    // speaks what the connection speaks until the user edits it.
    p.flavor = connection.flavor;
    return make_file_provider_repository()->save(p);
}

std::unique_ptr<ProviderService> make_default_provider_service(const Config&) {
    std::vector<std::unique_ptr<ProviderRepository>> repos;
    // Every provider definition comes from a plugin; the file layer holds what
    // the user wrote and overrides a same-named preset (later repos win).
    repos.push_back(std::make_unique<PluginProviderRepository>());
    repos.push_back(make_file_provider_repository());
    return std::make_unique<ProviderService>(std::move(repos), make_http_model_catalog());
}

} // namespace agent
