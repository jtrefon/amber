#include "agent/plugin_runtime.h"

#include "agent/core_segments.h"
#include "agent/dialect.h"
#include "agent/plugin_console.h"
#include "agent/plugins_bundled.h"
#include "agent/plugin_external_adapter.h"
#include "agent/private_file.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace agent {

namespace {

namespace fs = std::filesystem;

// Core contributions are recorded under this reserved owner. "core" is not a
// registered plugin, so `/set plugin core off` cannot unwind the harness's own
// UI; the owner exists so core goes through the same declare-and-install path a
// plugin does — the path a broken install would otherwise hide in.
constexpr const char* kCoreOwner = "core";

// Plugin state lives beside a user-installed plugin's manifest, under the same
// config tree the provider files already use.
std::string plugin_dir(const std::string& id) {
    return global_config_dir() + "/plugins/" + id;
}

std::string state_path(const std::string& id) {
    return plugin_dir(id) + "/plugin.conf";
}

// The owner-scoped port a plugin's tool sources register discovered tools
// through. It is the registry's write path for a set that is not known at
// declaration time: every name it carried is recorded, so deactivation removes
// exactly that set and nothing else (owner-checked, like every other unwinder).
//
// Threading: a source may add from its own worker, so the record is guarded.
// Lock order is port -> registry, and nothing takes them the other way round.
class OwnedToolPort : public ToolPort {
public:
    OwnedToolPort(ToolRegistry& registry, std::string owner)
        : registry_(registry), owner_(std::move(owner)) {}

    void add(std::unique_ptr<Tool> tool, ToolMeta meta = {}) override {
        if (!tool)
            return;
        const std::string name = tool->name();
        std::scoped_lock lk(mtx_);
        if (!open_)
            return; // between activations: nothing registered, nothing to unwind
        registry_.register_tool(std::move(tool), owner_, std::move(meta));
        if (std::find(names_.begin(), names_.end(), name) == names_.end())
            names_.push_back(name);
    }

    void remove(const std::string& name) override {
        std::scoped_lock lk(mtx_);
        const auto it = std::find(names_.begin(), names_.end(), name);
        if (it == names_.end())
            return; // never carried by this port: not ours to remove
        registry_.remove_owned_tool(name, owner_);
        names_.erase(it);
    }

    // Activation: the plugin may register into it again. The record is empty
    // (close() cleared it), so a re-activation rebuilds the set from scratch.
    void open() override {
        std::scoped_lock lk(mtx_);
        open_ = true;
    }

    // Deactivation: called after the plugin's own teardown has run, so nothing
    // this port carried can be added to while it is being emptied.
    void close() override {
        std::scoped_lock lk(mtx_);
        open_ = false;
        for (const auto& name : names_)
            registry_.remove_owned_tool(name, owner_);
        names_.clear();
    }

private:
    ToolRegistry& registry_;
    std::string owner_;
    std::mutex mtx_;
    std::vector<std::string> names_;
    bool open_ = false;
};

// A missing file means "never configured" -> the default applies (bundled
// plugins ship on).
bool read_enabled(const std::string& id, bool default_value) {
    std::ifstream f(state_path(id));
    if (!f)
        return default_value;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("enabled=", 0) != 0)
            continue;
        const std::string value = line.substr(8);
        return value == "1" || value == "true" || value == "on";
    }
    return default_value;
}

bool write_enabled(const std::string& id, bool enabled) {
    std::string body = "# amber plugin state: " + id + "\n";
    body += "enabled=";
    body += enabled ? "1" : "0";
    body += "\n";
    return write_private_file(state_path(id), body);
}

// Renaming a plugin must not reset a deliberate choice. A missing new state
// file plus an existing old one is the one-time migration; once the new file
// exists it wins, and the old file is left as the historical record.
void migrate_plugin_state(const std::string& from, const std::string& to) {
    std::error_code ec;
    if (fs::exists(state_path(to), ec) || !fs::exists(state_path(from), ec))
        return;
    fs::create_directories(plugin_dir(to), ec);
    if (ec)
        return;
    fs::copy_file(state_path(from), state_path(to), fs::copy_options::overwrite_existing, ec);
}

} // namespace

bool bundled_plugin_enabled(const std::string& id) {
    return read_enabled(id, true);
}

PluginRuntime::PluginRuntime(ToolRegistry& tools, Config config, const Workspace& workspace)
    : config_(std::move(config)), workspace_(&workspace) {
    migrate_plugin_state("tool_task", "tool_delegate");
    services_ = std::make_unique<PluginServices>(tools, prompts_, status_, panels_, wallets_,
                                                 search_backends_, bus_, commands_);
    services_->set_keybindings(&keybindings_);
    services_->set_settings(settings_);
    context_ = std::make_unique<PluginContext>(PluginContext{bus_, tools, &config_, *workspace_});
    services_->config = &config_;
    registry_.set_context(context_.get());

    // The wallet belongs to the active provider and is refreshed when a turn
    // ends rather than on a timer: a balance only moves because we spent
    // something.
    wallet_turn_sub_ = Events(bus_).subscribe<TurnEndedEvent>(
        [this](const TurnEndedEvent&) { request_wallet_refresh(); });

    // Every readout is core, so every provider renders through one path: a
    // plugin supplies a fetch, never a poll loop, a cache and a segment.
    install_core_ui();
}

PluginRuntime::~PluginRuntime() {
    shutdown();
}

bool PluginRuntime::add(std::shared_ptr<IPlugin> plugin, bool bundled) {
    if (!plugin)
        return false;
    const std::string id = plugin->id();
    if (plugins_.find(id) != plugins_.end())
        return false; // first registration wins
    detail::Entry entry;
    entry.plugin = std::move(plugin);
    entry.bundled = bundled;
    entry.seq = next_seq_++;
    // Declarations are a property of the plugin, not of its activation: a
    // plugin that ships switched off still declares what it would provide, so a
    // provider file pointing at that flavor - or a search `mode` naming that
    // backend - reports "the plugin is disabled" rather than silently falling
    // back or reading as unknown. A throwing declaration is a broken plugin,
    // not a broken harness.
    try {
        entry.declared = entry.plugin->capabilities();
    } catch (...) {
        return false;
    }
    for (const auto& capability : entry.declared) {
        if (!capability)
            continue;
        if (capability->kind() == CapabilityKind::Provider)
            declare_flavor(capability->name(), id);
        else if (capability->kind() == CapabilityKind::SearchBackend)
            search_backends_->declare(capability->name(), id);
    }
    plugins_[id] = std::move(entry);
    registry_.register_plugin(plugins_[id].plugin);
    // The port is part of the plugin's registration, not of one activation: it
    // outlives any single install pass so a source that keeps it can never
    // write into a freed object, and a re-activation starts from an empty set.
    plugins_[id].tool_port = std::make_unique<OwnedToolPort>(services_->tools(), id);
    return true;
}

void PluginRuntime::add_external(PluginManager& manager) {
    for (auto& plugin : make_v1_plugin_adapters(manager))
        add(std::move(plugin), /*bundled=*/false);
}

bool PluginRuntime::remove_external(const std::string& id) {
    auto it = plugins_.find(id);
    if (it == plugins_.end() || it->second.bundled)
        return false;
    if (registry_.state(id) == PluginRegistry::State::Active)
        deactivate(id);
    registry_.unregister_plugin(id);
    plugins_.erase(it);
    return true;
}

void PluginRuntime::attach_config(const Config& config) {
    live_config_ = &config;
    context_->config = &config;
    services_->config = &config;
    // The host attaches before it starts, so this is startup: fetch the wallet
    // now rather than waiting for the first turn to end. A fresh session should
    // show a balance, not a placeholder.
    request_wallet_refresh();
}

void PluginRuntime::attach_ui_services(UiServices* ui) noexcept {
    ui_services_ = ui ? ui : &null_ui_services();
    if (services_)
        services_->ui = ui_services_;
}

void PluginRuntime::attach_host_services(const HostServices& host) noexcept {
    // Copied by value, not stored by reference: the runtime keeps the pointers
    // the host filled in, so it never depends on the caller's struct outliving
    // this call — only on the services themselves, which the host owns.
    host_services_ = host;
    services_->host = &host_services_;
}

void PluginRuntime::tick() {
    for (const auto& id : ordered_ids()) {
        if (registry_.state(id) != PluginRegistry::State::Active)
            continue;
        try {
            plugins_.at(id).plugin->tick();
        } catch (...) {
            // A plugin's tick must never take the host down; the next frame
            // simply shows whatever state it left behind.
        }
    }
    maybe_refresh_wallet();
}

// --- Wallet ---------------------------------------------------------------

namespace {

// Don't let a fast tool loop hammer a provider's endpoint: a turn boundary is
// the trigger, this is the floor.
constexpr long long kWalletRefreshFloorMs = 10LL * 1000;

long long steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

bool PluginRuntime::wallet_enabled() const {
    return active_config().wallet_enabled;
}

PluginRuntime::WalletView PluginRuntime::wallet() const {
    const Config& cfg = active_config();
    WalletView view;
    view.enabled = cfg.wallet_enabled;
    view.holder = cfg.provider_name;
    view.supported = wallets_.find(cfg.provider_name) != nullptr;

    const detail::WalletState& state = *wallet_state_;
    // A result counts only when it belongs to the provider that is active now
    // and answers the ticket currently requested. A fetch that lands after a
    // provider switch therefore reads as "not fetched yet" rather than as the
    // previous provider's balance shown under the new one.
    const bool belongs = state.provider == cfg.provider_name;
    const long long active = state.active_ticket.load();
    const bool answered = belongs && active != 0 && state.result_ticket.load() == active;
    // `ready` means there is an amount to show — not merely that the request
    // came back. A provider that declares no wallet answers its ticket with no
    // value, and must read as unavailable rather than as a balance of zero.
    const bool has_value = state.has_value.load();
    view.failed = answered && state.failed.load();
    view.ready = answered && has_value;
    if (view.ready) {
        std::scoped_lock lock(state.mutex);
        view.snapshot = state.snapshot;
    }
    return view;
}

void PluginRuntime::request_wallet_refresh() noexcept {
    wallet_dirty_.store(true);
}

void PluginRuntime::run_wallet_fetch(const std::shared_ptr<detail::WalletState>& state,
                                     long long ticket, const WalletRegistry::Fetch& fetch,
                                     const Config& cfg) {
    std::optional<WalletSnapshot> value;
    try {
        value = fetch(cfg);
    } catch (...) {
        // A plugin's fetch is I/O against a third party: a throw is a failed
        // refresh, never a crashed host.
        value = std::nullopt;
    }
    if (value) {
        std::scoped_lock lock(state->mutex);
        state->snapshot = std::move(*value);
    }
    state->has_value.store(value.has_value());
    state->failed.store(!value.has_value());
    state->result_ticket.store(ticket);
    state->inflight.store(false);
}

void PluginRuntime::schedule_wallet_fetch() {
    // Snapshot on THIS thread. The worker must not read the host's live config
    // (the host mutates it) and must not reach back into this object (it may be
    // destroyed while the fetch is still running).
    const Config cfg = active_config();
    const std::string provider = cfg.provider_name;
    const auto state = wallet_state_;
    const long long ticket = ++wallet_ticket_;

    state->provider = provider; // host-thread-only field
    state->active_ticket.store(ticket);
    state->last_ms.store(steady_now_ms());

    const WalletRegistry::Fetch* fetch = wallets_.find(provider);
    if (!fetch) {
        // The active provider declares no wallet: answer the ticket straight
        // away, so the bar shows the unavailable state and no value from the
        // previous provider can survive the switch.
        state->has_value.store(false);
        state->failed.store(false);
        state->result_ticket.store(ticket);
        state->inflight.store(false);
        return;
    }

    state->inflight.store(true);
    WalletRegistry::Fetch work = *fetch; // copy the callable
    // Only the shared state, the ticket, the copied callable and the copied
    // config are captured: nothing here refers to this runtime.
    std::thread([state, ticket, work = std::move(work), cfg] {
        run_wallet_fetch(state, ticket, work, cfg);
    }).detach();
}

void PluginRuntime::perform_wallet_refresh() {
    const Config cfg = active_config();
    const std::string provider = cfg.provider_name;
    const auto state = wallet_state_;
    const long long ticket = ++wallet_ticket_;

    state->provider = provider;
    state->active_ticket.store(ticket);
    state->last_ms.store(steady_now_ms());

    const WalletRegistry::Fetch* fetch = wallets_.find(provider);
    if (!fetch) {
        state->has_value.store(false);
        state->failed.store(false);
        state->result_ticket.store(ticket);
        state->inflight.store(false);
        return;
    }
    state->inflight.store(true);
    run_wallet_fetch(state, ticket, *fetch, cfg);
}

namespace {

// Shortest window first, so the bar reads 5h, week, month regardless of the
// order the provider listed them.
int window_duration_rank(const std::string& label) {
    if (label == "5h" || label == "rolling")
        return 0;
    if (label == "24h" || label == "daily")
        return 1;
    if (label == "7d" || label == "weekly")
        return 2;
    if (label == "monthly")
        return 3;
    return 4;
}

const char* meter_letter(const std::string& label) {
    if (label == "5h" || label == "rolling")
        return "h";
    if (label == "24h" || label == "daily")
        return "d";
    if (label == "7d" || label == "weekly")
        return "w";
    if (label == "monthly")
        return "m";
    return nullptr;
}

StatusTone meter_tone(double percent) {
    if (percent >= 90.0)
        return StatusTone::Crit;
    if (percent >= 80.0)
        return StatusTone::Hot;
    if (percent >= 70.0)
        return StatusTone::Warn;
    return StatusTone::Dim;
}

int tone_rank(StatusTone tone) {
    switch (tone) {
    case StatusTone::Crit:
        return 3;
    case StatusTone::Hot:
        return 2;
    case StatusTone::Warn:
        return 1;
    default:
        return 0;
    }
}

struct MeterReading {
    int rank = 0;
    std::string body;
    StatusTone tone = StatusTone::Dim;
};

void append_run(StatusText& out, std::string text, StatusTone tone) {
    if (tone_rank(tone) > tone_rank(out.tone))
        out.tone = tone;
    out.text += text;
    out.runs.push_back(StatusRun{std::move(text), tone});
}

// The bar is whole percents. A fraction under 1 is the first percent the
// provider has started to count; truncating it paints 0 until the window
// crosses 1.0, which is the reading the user just watched stay stuck.
int meter_percent(double percent) {
    if (percent <= 0)
        return 0;
    const int rounded = static_cast<int>(std::lround(percent));
    return rounded < 1 ? 1 : rounded;
}

StatusText meter_text(const std::vector<WalletWindow>& windows) {
    std::vector<MeterReading> readings;
    for (const auto& window : windows) {
        const char* letter = meter_letter(window.label);
        if (!letter || window.percent_used < 0)
            continue;
        MeterReading reading;
        reading.rank = window_duration_rank(window.label);
        const int shown = meter_percent(window.percent_used);
        reading.body = std::to_string(shown) + "%" + letter;
        reading.tone = meter_tone(shown);
        readings.push_back(std::move(reading));
    }
    if (readings.empty())
        return StatusText{"  -", StatusTone::Dim};
    std::sort(readings.begin(), readings.end(),
              [](const MeterReading& a, const MeterReading& b) { return a.rank < b.rank; });
    StatusText out;
    append_run(out, "[", StatusTone::Dim);
    for (std::size_t i = 0; i < readings.size(); ++i) {
        if (i != 0)
            append_run(out, " | ", StatusTone::Dim);
        append_run(out, readings[i].body, readings[i].tone);
    }
    append_run(out, "]", StatusTone::Dim);
    return out;
}

} // namespace

namespace {

// The bar's answer to "what is left?": a balance when the provider reports
// one, otherwise every metered window in one bracket.
StatusText wallet_status_text(const WalletSnapshot& snapshot) {
    if (snapshot.credits_balance) {
        // By value: binding a reference to a temporary in one arm of the
        // conditional is a dangling read, and cppcheck is right to say so.
        const std::string unit = snapshot.currency.empty() ? "$" : snapshot.currency;
        char buf[48];
        std::snprintf(buf, sizeof(buf), "  %s%.2f", unit.c_str(), *snapshot.credits_balance);
        return StatusText{buf, StatusTone::Dim};
    }
    return meter_text(snapshot.windows);
}

} // namespace

void PluginRuntime::install_core_ui() {
    std::vector<std::unique_ptr<Capability>> declared = core_status_capabilities();

    // The wallet readout is core, so every provider renders through one path: a
    // plugin supplies a fetch, never a poll loop, a cache and a segment. Highest
    // drop priority, because a balance is the least load-bearing fact on the bar.
    //
    // One readout for one question ("what is left?"). A prepaid balance answers
    // it most directly, so it wins; a provider that meters windows shows each
    // of them, shortest first, inside one bracket. Width is the constraint
    // here - `/get provider wallet` carries the whole picture.
    declared.push_back(std::make_unique<StatusSegmentCapability>(
        "wallet", /*priority=*/800, /*drop_priority=*/9,
        [this](const StatusSnapshot&) -> StatusText {
            if (!wallet_enabled())
                return StatusText{};
            const WalletView view = wallet();
            // "-" is the honest answer both for a provider that has no wallet
            // and for one whose last fetch failed; `/get provider wallet`
            // distinguishes the two.
            if (!view.supported || view.failed || !view.ready)
                return StatusText{"  -", StatusTone::Dim};
            return wallet_status_text(view.snapshot);
        }));

    // Installed before any plugin can contribute a panel, so "open the panel
    // view" always lands on the registry.
    declared.push_back(std::make_unique<PanelCapability>(console_panel_spec(*this)));

    services_->set_owner(kCoreOwner);
    for (auto& capability : declared) {
        InstallResult result = capability->install(*services_);
        if (result.declined)
            continue;
        // Core UI failing to install is a harness defect, not a plugin's: fail
        // at startup rather than run with a silently missing status bar.
        if (!result.ok)
            throw std::runtime_error("core UI capability failed to install: " + result.error);
        // Deliberately not recorded in the ledger: that ledger is per plugin and
        // exists to unwind a plugin's contributions. Core UI lives exactly as
        // long as this runtime does, and "core" is not a registered plugin, so
        // there is nothing to unwind and nothing that could disable it.
    }
}

void PluginRuntime::maybe_refresh_wallet() {
    if (!wallet_dirty_.exchange(false))
        return;
    if (wallet_state_->inflight.load()) {
        wallet_dirty_.store(true); // try again once the fetch lands
        return;
    }
    if (steady_now_ms() - wallet_state_->last_ms.load() < kWalletRefreshFloorMs) {
        wallet_dirty_.store(true);
        return;
    }
    schedule_wallet_fetch();
}

std::vector<std::string> PluginRuntime::ordered_ids() const {
    std::vector<std::pair<std::size_t, std::string>> rows;
    rows.reserve(plugins_.size());
    for (const auto& [id, entry] : plugins_)
        rows.emplace_back(entry.seq, id);
    std::sort(rows.begin(), rows.end());
    std::vector<std::string> ids;
    ids.reserve(rows.size());
    for (auto& row : rows)
        ids.push_back(std::move(row.second));
    return ids;
}

void PluginRuntime::start(bool use_persisted_state) {
    for (const auto& id : ordered_ids()) {
        if (registry_.state(id) == PluginRegistry::State::Active)
            continue;
        const detail::Entry& entry = plugins_.at(id);
        const bool on =
            use_persisted_state ? read_enabled(id, /*default_value=*/entry.bundled) : entry.bundled;
        if (on)
            activate(id);
    }
}

void PluginRuntime::shutdown() {
    const std::vector<std::string> ids = ordered_ids();
    for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
        if (registry_.state(*it) == PluginRegistry::State::Active)
            deactivate(*it);
    }
}

std::vector<PluginRuntime::PluginStatus> PluginRuntime::list() const {
    std::vector<PluginStatus> out;
    for (const auto& [id, entry] : plugins_) {
        PluginStatus status;
        status.id = id;
        status.tier = entry.bundled ? "bundled" : "external";
        try {
            status.version = entry.plugin->version();
            status.description = entry.plugin->description();
            status.category = entry.plugin->category();
        } catch (...) {
            status.description = "(plugin metadata unavailable)";
        }
        status.enabled = registry_.state(id) == PluginRegistry::State::Active;
        for (const auto& item : ledger_.contributions(id)) {
            status.contributions.push_back({item.kind, id, item.name, std::string{}});
        }
        out.push_back(std::move(status));
    }
    return out;
}

IPlugin* PluginRuntime::find(const std::string& id) const noexcept {
    auto it = plugins_.find(id);
    return it == plugins_.end() ? nullptr : it->second.plugin.get();
}

bool PluginRuntime::has(const std::string& id) const {
    return plugins_.find(id) != plugins_.end();
}

PluginRuntime::PluginStatus PluginRuntime::status(const std::string& id) const {
    for (auto& status : list()) {
        if (status.id == id)
            return status;
    }
    return {};
}

bool PluginRuntime::set_state(const std::string& id, bool on) {
    auto it = plugins_.find(id);
    if (it == plugins_.end())
        return false;
    const bool previous = read_enabled(id, it->second.bundled);
    if (!write_enabled(id, on))
        return false;
    if (apply_state(id, on))
        return true;
    // The explicit toggle did not take. Record what is actually true, not what
    // was attempted, so the next start does not silently retry a choice the
    // user was already told failed. (A plugin persisted on before this session
    // is different: start() retries it, which is the point of saving it.)
    write_enabled(id, previous);
    return false;
}

bool PluginRuntime::apply_state(const std::string& id, bool on) {
    if (!has(id))
        return false;
    return on ? activate(id) : (deactivate(id), true);
}

bool PluginRuntime::activate(const std::string& id) {
    auto it = plugins_.find(id);
    if (it == plugins_.end())
        return false;
    if (registry_.state(id) == PluginRegistry::State::Active)
        return true;
    if (!registry_.activate(id)) {
        PluginFailedEvent failed;
        failed.plugin_id = id;
        failed.reason = "initialize failed";
        Events(bus_).publish(failed);
        return false;
    }
    // Open the source port before the install pass: a tool source may register
    // its discovered set from inside install, and from a worker after it.
    if (it->second.tool_port)
        it->second.tool_port->open();
    std::string install_error;
    if (!install_capabilities(id, *it->second.plugin, &install_error)) {
        // A plugin that cannot install its capabilities is not active: leaving
        // it half-installed would be the very state the ledger exists to
        // prevent. Published after the rollback, so the observer sees a
        // consistent harness alongside the reason. The rollback itself is not
        // announced as an unload: nothing was ever announced as loaded.
        unwind(id, /*announce=*/false);
        PluginFailedEvent failed;
        failed.plugin_id = id;
        failed.reason = install_error.empty() ? "capability install failed" : install_error;
        Events(bus_).publish(failed);
        return false;
    }
    // Observable lifecycle: the event types existed with no fire site, which is
    // a vocabulary nobody could rely on. Published after the install pass, so a
    // subscriber sees a plugin that is fully active.
    PluginLoadedEvent loaded;
    loaded.plugin_id = id;
    Events(bus_).publish(loaded);
    return true;
}

void PluginRuntime::deactivate(const std::string& id) {
    unwind(id, /*announce=*/true);
}

void PluginRuntime::unwind(const std::string& id, bool announce) {
    const bool was_active = registry_.state(id) == PluginRegistry::State::Active;
    registry_.deactivate(id);
    ledger_.unwind(id);
    // The plugin's own teardown (a source's stop) has run by now, so a worker
    // can no longer be adding; emptying the port is what removes the discovered
    // set, owner-checked, and a late add afterwards is a no-op.
    if (auto it = plugins_.find(id); it != plugins_.end() && it->second.tool_port)
        it->second.tool_port->close();
    // Only a real deactivation is a lifecycle event: set_state(off) on an
    // already-off plugin, or the rollback of an activation that failed to
    // install, never loaded anything.
    if (announce && was_active) {
        PluginUnloadedEvent unloaded;
        unloaded.plugin_id = id;
        Events(bus_).publish(unloaded);
    }
}

bool PluginRuntime::install_capabilities(const std::string& id, IPlugin&, std::string* error) {
    auto it = plugins_.find(id);
    if (it == plugins_.end())
        return false;
    services_->set_owner(id);
    services_->set_tool_port(it->second.tool_port.get());
    // The capabilities declared at registration are the ones installed; a
    // plugin hands them over once and the runtime owns them from then on.
    for (auto& capability : it->second.declared) {
        if (!capability)
            continue;
        InstallResult result;
        try {
            result = capability->install(*services_);
        } catch (const std::exception& e) {
            if (error)
                *error = capability->name() + " threw: " + e.what();
            services_->set_tool_port(nullptr);
            return false;
        } catch (...) {
            if (error)
                *error = capability->name() + " threw";
            services_->set_tool_port(nullptr);
            return false;
        }
        if (result.declined)
            continue; // nothing to install is not a reason to fail the plugin
        if (!result.ok) {
            if (error)
                *error = result.error.empty() ? capability->name() + " failed to install"
                                              : capability->name() + ": " + result.error;
            services_->set_tool_port(nullptr);
            return false;
        }
        ledger_.record(id, std::move(result.contribution));
    }
    services_->set_tool_port(nullptr);
    return true;
}

std::vector<AuditFinding> PluginRuntime::audit() const {
    return audit_toolset(services_->tools());
}

std::vector<ExtensionItem> PluginRuntime::contributions() const {
    // Ledger-driven on purpose. Enumerating registries by hand is how this
    // drifts: the first version of this function forgot status segments,
    // panels and wallets, so the "nothing survives disable" invariant was
    // weaker than it looked. The ledger records every install by definition.
    std::vector<ExtensionItem> out;
    for (const auto& plugin : list()) {
        out.insert(out.end(), plugin.contributions.begin(), plugin.contributions.end());
    }
    return out;
}

} // namespace agent
