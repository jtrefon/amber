
#ifndef AGENT_PROVIDERS_H
#define AGENT_PROVIDERS_H

// Provider domain: agnostic provider handling in the core.
//
// The domain knows providers as data (Provider) and provider-specific
// differences as capabilities; persistence and network access happen
// behind ports (ProviderRepository, ModelCatalog). Callers (CLI/TUI)
// depend on ProviderService only — never on files, HTTP, or provider
// names. Wiring of adapters happens at the boundary
// (make_default_provider_service).

#include "agent/config.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace agent {

// ---------------------------------------------------------------------------
// Domain entity — a provider definition. Pure data; owned by repositories.
// ---------------------------------------------------------------------------

struct Provider {
    std::string name;
    std::string api_base;
    std::string api_key; // may be empty (env / none)
    bool requires_key = false;
    std::string default_model; // last-used model for this provider
    int default_context_size = 0;
    bool builtin = false; // code preset vs user-added file
    // Wire dialect this provider speaks. Declared here rather than looked up
    // by name, so a provider carries its own protocol and a plugin-provided
    // provider needs no core table entry (last so existing initialisers keep
    // meaning "openai").
    //
    // A definition that names no flavor (empty) is resolved by
    // ProviderService: it inherits the flavor of the definition it overrides
    // and falls back to openai, so a file saved before the flavor was carried
    // through a save is healed rather than silently speaking another protocol.
    std::string flavor = "openai";
    // The request header this gateway wants the host's stable conversation id
    // in, empty when it needs none. A plugin preset declares it; a provider
    // file never authors it.
    std::string session_header;
};

// Provider-specific behaviour is declared by the provider itself: the wire
// protocol is `Provider::flavor`, and anything else a provider needs (a
// balance readout, its own auth convention) belongs to its plugin, not to a
// table of flags here.

// ---------------------------------------------------------------------------
// Ports — implemented by adapters, never by the domain.
// ---------------------------------------------------------------------------

// Persistence + discovery of provider definitions.
class ProviderRepository {
public:
    virtual ~ProviderRepository() = default;
    virtual std::vector<Provider> all() const = 0;
    virtual std::optional<Provider> find(const std::string& name) const = 0;
    virtual bool save(const Provider& p) = 0;
    virtual bool remove(const std::string& name) = 0;
};

// Model listing for a provider endpoint.
class ModelCatalog {
public:
    virtual ~ModelCatalog() = default;
    virtual std::vector<std::string> list_models(const Provider& p) const = 0;
};

// ---------------------------------------------------------------------------
// Application service — the single entry point for provider handling.
// ---------------------------------------------------------------------------

struct ProviderSelection {
    Provider provider;
    std::string error;   // non-empty on hard failure
    std::string warning; // non-empty on soft issues (e.g. missing key)
    bool ok() const noexcept { return error.empty(); }
};

class ProviderService {
public:
    // Repositories are consulted in order; a later repository overrides an
    // earlier one on name collisions. The caller owns nothing after
    // construction (the service owns the adapters).
    ProviderService(std::vector<std::unique_ptr<ProviderRepository>> repos,
                    std::unique_ptr<ModelCatalog> catalog);
    ~ProviderService();
    ProviderService(const ProviderService&) = delete;
    ProviderService& operator=(const ProviderService&) = delete;

    // Merged, de-duplicated list (later repositories override).
    std::vector<Provider> available() const;
    std::optional<Provider> find(const std::string& name) const;

    // Resolve a provider and validate it for use. Auto-loads the
    // provider's last-used model (default_model). Never falls back
    // silently: unknown names and unconfigured endpoints are errors.
    ProviderSelection select(const std::string& name) const;

    // Persist a provider definition (create/update; user data lands in
    // the file layer). Returns false when no repository accepts it.
    bool save(const Provider& p);
    // Remove a saved provider definition.
    bool remove(const std::string& name);

    // Persist the last-used model for a provider (default_model).
    bool remember_model(const std::string& provider, const std::string& model);

    // Reachability probe via the model catalog.
    bool validate(const std::string& name);

private:
    std::vector<std::unique_ptr<ProviderRepository>> repos_;
    std::unique_ptr<ModelCatalog> catalog_;
};

// Apply a selection to a transport Config: provider name, endpoint, key
// (non-empty fields only) and the provider's last-used model.
void apply_selection(Config& cfg, const ProviderSelection& sel);

// Copy preset fields a provider file cannot store, once plugins have
// registered. Startup selects the provider before that, so a cold start on
// OpenCode Go kept an empty session header and the first request was
// MissingSessionID. The endpoint, key and model already on `cfg` stay put.
void adopt_provider_preset(Config& cfg);

// The connection an edit form starts from: the provider's OWN definition, with
// the active connection overlaid when the provider being edited is the active
// one (its key may live in the global config rather than in its file).
//
// A credential never crosses providers. A brand-new provider's form starts with
// an empty key even while another provider is active -- the bug this exists to
// prevent: /set provider gemini arrived pre-filled with the active provider's
// token, and OK saved it into gemini.conf. The endpoint may be inherited when
// the definition has none (custom is the same gateway under another name); a
// key never is.
Config provider_edit_seed(const Config& active, const Provider& editing);

// The Provider a save persists, from the definition the user was editing and
// the connection the edit form produced.
//
// The form carries name/endpoint/key/model/context and no wire protocol: the
// flavor belongs to the provider DEFINITION, so it is carried over from
// `existing` -- the preset, or the file being updated. Rebuilding the Provider
// from the form alone dropped it and silently reverted every non-openai
// provider to the openai baseline: a configured anthropic then fetched
// {api_base}/models with a Bearer header instead of {api_base}/v1/models with
// x-api-key, so its model list was always empty.
//
// `existing` is a default-constructed Provider for a brand-new definition,
// which yields the documented openai default.
Provider provider_from_edit(const Provider& existing, const Config& cfg, bool builtin);

// ---------------------------------------------------------------------------
// Adapter factories (infra). Hosts normally use make_default_provider_
// service; the individual factories exist for custom wiring and tests.
// ---------------------------------------------------------------------------

// Presets contributed by plugins. Every provider amber ships arrives this way,
// so a plugin provider is an ordinary provider row: it shows up in
// `/provider list`, the command feed, and selection with no special case, and
// the core contains no provider definitions at all.
void register_provider_preset(const Provider& preset, const std::string& owner);
void unregister_provider_presets_for(const std::string& owner);
std::vector<Provider> plugin_provider_presets();
// ~/.config/amber/providers/*.conf persistence (user-added providers).
std::unique_ptr<ProviderRepository> make_file_provider_repository();
// Write (or update) ~/.config/amber/providers/<name>.conf from the given
// connection, so a provider the user is configuring follows the file lifecycle
// of every other provider. An empty connection still writes a complete
// template. Returns true when written.
//
// The name is the caller's: the core knows the file convention, not which
// providers exist.
bool seed_provider(const std::string& name, const Config& connection);
// OpenAI-compatible /v1/models probe.
std::unique_ptr<ModelCatalog> make_http_model_catalog();

// Boundary wiring: static presets + user files + the custom connection.
std::unique_ptr<ProviderService> make_default_provider_service(const Config& cfg);

} // namespace agent

#endif // AGENT_PROVIDERS_H
