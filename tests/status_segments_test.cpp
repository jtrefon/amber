// Status segment registry and amber's own segments. Hermetic: the core
// segments are pure functions of a snapshot, so the bar is testable without
// ncurses or a terminal.

#include "agent/core_segments.h"
#include "agent/extensions.h"
#include "agent/statusbar.h"
#include "agent/plugin_console.h"
#include "agent/plugin_runtime.h"
#include "test_util.h"

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include "agent/plugins_bundled.h"

using namespace agent;

namespace {

StatusSnapshot base_snapshot() {
    StatusSnapshot s;
    s.window_index = 2;
    s.window_count = 3;
    s.model = "qwen3";
    s.provider = "kilocode";
    s.reasoning_effort = "high";
    s.mode = AgentMode::Write;
    s.latency_ms = 240;
    s.tps = 47.4;
    s.usage = {12500, 340, true};
    return s;
}

// Install the core segments once per test into a fresh registry, the way the
// runtime does: through the capability path, so the test exercises what ships.
StatusRegistry core_registry() {
    StatusRegistry registry;
    ToolRegistry tools;
    PromptRegistry prompts;
    PanelRegistry panels;
    WalletRegistry wallets;
    EventBus bus;
    CommandRegistry commands;
    SettingsRegistry settings;
    auto search_backends = std::make_shared<SearchBackendRegistry>();
    PluginServices services(tools, prompts, registry, panels, wallets, search_backends, bus,
                            commands);
    services.set_settings(settings);
    services.set_owner("core");
    for (auto& capability : core_status_capabilities()) {
        InstallResult r = capability->install(services);
        ASSERT(r.ok);
    }
    return registry;
}

std::string text_of(const std::vector<StatusSegment>& segments, const std::string& id) {
    for (const auto& s : segments)
        if (s.id == id)
            return s.text;
    return {};
}

} // namespace

// The profile qualifies the connection like the provider qualifies the model.
// The implicit default is omitted so a single-account install pays no width for
// saying nothing.
TEST(core_model_segment_names_a_non_default_profile) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.reasoning_effort.clear();
    s.profile = "work";
    ASSERT_EQ(text_of(registry.render(s), "model"), std::string(" [kilocode|qwen3 @work]"));

    s.profile = "default";
    ASSERT_EQ(text_of(registry.render(s), "model"), std::string(" [kilocode|qwen3]"));
}

TEST(status_registry_orders_by_priority_then_registration) {
    StatusRegistry registry;
    registry.add("plug", "late", 300, 0,
                 [](const StatusSnapshot&) { return StatusText{"C", StatusTone::Dim}; });
    registry.add("plug", "early", 100, 0,
                 [](const StatusSnapshot&) { return StatusText{"A", StatusTone::Dim}; });
    registry.add("plug", "tie", 300, 0,
                 [](const StatusSnapshot&) { return StatusText{"D", StatusTone::Dim}; });

    auto out = registry.render(StatusSnapshot{});
    ASSERT_EQ(out.size(), 3u);
    ASSERT_EQ(out[0].text, std::string("A"));
    ASSERT_EQ(out[1].text, std::string("C"));
    ASSERT_EQ(out[2].text, std::string("D")); // same priority: registration order
}

TEST(status_registry_skips_segments_that_decline) {
    StatusRegistry registry;
    registry.add("plug", "hidden", 100, 0, [](const StatusSnapshot&) {
        return StatusText{}; // empty text: not shown
    });
    registry.add("plug", "shown", 200, 0,
                 [](const StatusSnapshot&) { return StatusText{"here", StatusTone::Good}; });

    auto out = registry.render(StatusSnapshot{});
    ASSERT_EQ(out.size(), 1u);
    ASSERT_EQ(out[0].id, std::string("shown"));
    ASSERT_TRUE(out[0].tone == StatusTone::Good);
}

TEST(status_text_partial_init_leaves_runs_empty) {
    // The default initializer on `runs` is what keeps StatusText{"x", tone}
    // a fully-initialized aggregate under -Wmissing-field-initializers.
    const StatusText t{"x", StatusTone::Good};
    ASSERT_EQ(t.text, std::string("x"));
    ASSERT_TRUE(t.tone == StatusTone::Good);
    ASSERT_TRUE(t.runs.empty());
}

TEST(status_registry_carries_drop_priority) {
    StatusRegistry registry;
    registry.add("plug", "keep", 100, 0,
                 [](const StatusSnapshot&) { return StatusText{"K", StatusTone::Dim}; });
    registry.add("plug", "droppable", 200, 9,
                 [](const StatusSnapshot&) { return StatusText{"D", StatusTone::Dim}; });

    auto out = registry.render(StatusSnapshot{});
    ASSERT_EQ(out.size(), 2u);
    ASSERT_EQ(out[0].drop_priority, 0);
    ASSERT_EQ(out[1].drop_priority, 9);
}

TEST(status_registry_removal_takes_only_that_segment) {
    StatusRegistry registry;
    auto keep = registry.add("plug", "keep", 100, 0, [](const StatusSnapshot&) {
        return StatusText{"K", StatusTone::Dim};
    });
    auto drop = registry.add("plug", "drop", 200, 0, [](const StatusSnapshot&) {
        return StatusText{"D", StatusTone::Dim};
    });
    ASSERT_EQ(registry.size(), 2u);

    drop.remove();
    ASSERT_EQ(registry.render(StatusSnapshot{}).size(), 1u);
    keep.remove();
    ASSERT_EQ(registry.size(), 0u);
    ASSERT_TRUE(registry.render(StatusSnapshot{}).empty());
}

TEST(status_registry_reports_owners) {
    StatusRegistry registry;
    registry.add("gemini", "balance", 800, 5,
                 [](const StatusSnapshot&) { return StatusText{"$1.00", StatusTone::Dim}; });
    auto items = registry.items();
    ASSERT_EQ(items.size(), 1u);
    ASSERT_EQ(items[0].owner, std::string("gemini"));
    ASSERT_EQ(items[0].name, std::string("balance"));
    ASSERT_TRUE(items[0].kind == CapabilityKind::StatusSegment);
}

TEST(core_segments_render_the_expected_bar) {
    auto registry = core_registry();
    auto out = registry.render(base_snapshot());

    ASSERT_EQ(text_of(out, "window"), std::string("[2/3]"));
    // One cell: the provider is INSIDE it, separated by "|". "kilo-auto" is the
    // model id's VENDOR segment, so the bar naming no provider made it read as
    // if the vendor were the provider.
    ASSERT_EQ(text_of(out, "model"), std::string(" [kilocode|qwen3(high)]"));
    ASSERT_EQ(text_of(out, "mode"), std::string(" write "));
    ASSERT_EQ(text_of(out, "lag"), std::string("  ") + bar::lag() + " 240ms");
    ASSERT_EQ(text_of(out, "tps"), std::string("  47 t/s"));
    // 12500 -> two significant digits -> "13k"; 340 stays exact.
    const std::string tokens = text_of(out, "tokens");
    ASSERT(tokens.find("13k") != std::string::npos);
    ASSERT(tokens.find("340") != std::string::npos);
    ASSERT(tokens.find("cached") == std::string::npos);
}

// Cache is a subset of upstream. The first number is what was billed at
// full price; "cached" is the reread. Downstream is not split.
TEST(core_segments_split_upstream_when_cache_was_reported) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.usage.prompt_tokens = 100;
    s.usage.completion_tokens = 5;
    s.usage.cache_read_tokens = 80;
    s.usage.measured_cache = true;
    const std::string tokens = text_of(registry.render(s), "tokens");
    ASSERT(tokens.find("20") != std::string::npos);
    ASSERT(tokens.find(std::string(agent::bar::cached()) + "80") != std::string::npos);
    ASSERT(tokens.find("cached") == std::string::npos);
    ASSERT(tokens.find("5") != std::string::npos);

    // Anthropic's prompt already includes the read and the write. The write
    // is not the discount, so it leaves the full-price figure too.
    s.usage.prompt_tokens = 2400;
    s.usage.cache_read_tokens = 900;
    s.usage.cache_write_tokens = 300;
    const std::string anthropic = text_of(registry.render(s), "tokens");
    ASSERT(anthropic.find("1.2k") != std::string::npos);
    ASSERT(anthropic.find(std::string(agent::bar::cached()) + "900") != std::string::npos);

    // A cache count larger than the prompt is not a subset. Show the total.
    s.usage.prompt_tokens = 10;
    s.usage.cache_read_tokens = 40;
    s.usage.cache_write_tokens = 0;
    const std::string broken = text_of(registry.render(s), "tokens");
    ASSERT(broken.find("cached") == std::string::npos);
    ASSERT(broken.find("10") != std::string::npos);
}

// The lag readout is TTFB of the last exchange, and a slow first token on a
// cold model is thousands of milliseconds: raw "lag 12400ms" is eleven columns
// of a bar that has to hold five other readouts. Seconds above one second.
TEST(core_segments_compact_a_long_latency) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.latency_ms = 12345;
    ASSERT_EQ(text_of(registry.render(s), "lag"), std::string("  ") + bar::lag() + " 12s");

    s.latency_ms = 1500;
    ASSERT_EQ(text_of(registry.render(s), "lag"), std::string("  ") + bar::lag() + " 1.5s");

    s.latency_ms = 2000;
    ASSERT_EQ(text_of(registry.render(s), "lag"), std::string("  ") + bar::lag() + " 2s");

    s.latency_ms = 999;
    ASSERT_EQ(text_of(registry.render(s), "lag"), std::string("  ") + bar::lag() + " 999ms");
}

int drop_of(const std::vector<StatusSegment>& segments, const std::string& id) {
    for (const auto& s : segments)
        if (s.id == id)
            return s.drop_priority;
    ASSERT(false && "segment did not render");
    return 0;
}

// The transients go first (lag is one exchange old, tps likewise), then the
// scroll position, then the session's cost readout; identity and mode stay
// longest. Tokens dropping before lag is what made the meter look broken on a
// 100-column terminal.
TEST(core_segments_drop_the_transients_before_the_token_meter) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.scroll_mode = true;
    s.scroll_pct = 42;
    s.running_tasks = 1;
    s.running_tool = "search";
    auto out = registry.render(s);
    ASSERT(drop_of(out, "lag") > drop_of(out, "tps"));
    ASSERT(drop_of(out, "tps") > drop_of(out, "position"));
    ASSERT(drop_of(out, "position") > drop_of(out, "tokens"));
    ASSERT(drop_of(out, "tokens") > drop_of(out, "model"));
    ASSERT(drop_of(out, "model") > drop_of(out, "window"));
    ASSERT(drop_of(out, "window") > drop_of(out, "mode"));
    ASSERT(drop_of(out, "mode") > drop_of(out, "activity"));
    ASSERT(drop_of(out, "activity") > drop_of(out, "scroll"));
}

// The bar uses no backgrounds: a cell that names the provider must be a plain
// foreground colour on the bar's own background. Accent (P_BUTTON_ACT) is
// white-on-YELLOW and rendered as a filled frame glued to the window indicator,
// which is what this pins against.
TEST(core_segments_model_cell_uses_a_foreground_colour_not_a_filled_pair) {
    auto registry = core_registry();
    auto out = registry.render(base_snapshot());
    bool have = false;
    for (const auto& s : out)
        if (s.id == "model") {
            have = true;
            ASSERT_TRUE(s.tone == StatusTone::Warn);
            ASSERT_FALSE(s.tone == StatusTone::Accent); // no button background
        }
    ASSERT(have);
}

// With no provider there is no "|" and no stray separator: the cell is just the
// model, so the bar never renders "[|model]".
TEST(core_segments_model_cell_omits_an_empty_reasoning_badge) {
    auto s = base_snapshot();
    s.reasoning_effort.clear();
    auto out = core_registry().render(s);
    ASSERT_EQ(text_of(out, "model"), std::string(" [kilocode|qwen3]"));
}

TEST(core_segments_model_cell_omits_an_unknown_provider) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.provider.clear();
    auto out = registry.render(s);
    ASSERT_EQ(text_of(out, "model"), std::string(" [qwen3(high)]"));
}

// A provider name is never allowed to swallow the model: the separator is always
// present between them exactly once.
TEST(core_segments_model_cell_always_separates_provider_from_model) {
    auto registry = core_registry();
    StatusSnapshot s = base_snapshot();
    s.provider = "openrouter";
    s.model = "anthropic/claude-opus-4.8";
    auto out = registry.render(s);
    const std::string cell = text_of(out, "model");
    ASSERT_EQ(cell, std::string(" [openrouter|anthropic/claude-opus-4.8(high)]"));
    ASSERT_EQ(cell.find('|'), cell.rfind('|'));
}

TEST(core_segments_mode_words_and_tones) {
    auto registry = core_registry();

    StatusSnapshot read = base_snapshot();
    read.mode = AgentMode::Read;
    auto read_out = registry.render(read);
    ASSERT_EQ(text_of(read_out, "mode"), std::string(" read "));
    for (const auto& s : read_out)
        if (s.id == "mode")
            ASSERT_TRUE(s.tone == StatusTone::Good);

    StatusSnapshot yolo = base_snapshot();
    yolo.mode = AgentMode::Yolo;
    auto yolo_out = registry.render(yolo);
    ASSERT_EQ(text_of(yolo_out, "mode"), std::string(" yolo "));
    for (const auto& s : yolo_out)
        if (s.id == "mode")
            ASSERT_TRUE(s.tone == StatusTone::Accent);
}

// The scroll position is one chevron plus the percentage, and nothing at the
// live edge: the default state needs no badge. Colour is Banner, not a
// green/yellow/red ramp, because on this bar colour means health.
TEST(core_segments_show_the_scroll_position_only_when_scrolled) {
    auto registry = core_registry();

    StatusSnapshot fits = base_snapshot();
    fits.scroll_pct = -1;
    ASSERT_TRUE(text_of(registry.render(fits), "position").empty());

    StatusSnapshot live = base_snapshot();
    live.scroll_pct = 0;
    ASSERT_TRUE(text_of(registry.render(live), "position").empty());

    StatusSnapshot up = base_snapshot();
    up.scroll_pct = 42;
    auto out = registry.render(up);
    ASSERT_EQ(text_of(out, "position"), std::string("  \u25b2"
                                                    "42%"));
    for (const auto& s : out)
        if (s.id == "position")
            ASSERT_TRUE(s.tone == StatusTone::Banner);

    // 100 is the one three-digit percentage; the arrow alone says it.
    StatusSnapshot top = base_snapshot();
    top.scroll_pct = 100;
    ASSERT_EQ(text_of(registry.render(top), "position"), std::string("  \u25b2"));
}

TEST(core_segments_omit_what_is_not_known) {
    auto registry = core_registry();
    StatusSnapshot unknown;
    unknown.window_count = 1;
    unknown.window_index = 1;
    unknown.model = "m";
    unknown.mode = AgentMode::Read;
    // No latency, no tps, no token counts, no jobs, no tool, no balance, no mcp.

    auto out = registry.render(unknown);
    // The placeholders are still shown (the bar has always reserved the room)...
    ASSERT_FALSE(text_of(out, "lag").empty());
    ASSERT_FALSE(text_of(out, "tps").empty());
    // ...while the segments with nothing to say are absent entirely.
    ASSERT_TRUE(text_of(out, "scroll").empty());
    ASSERT_TRUE(text_of(out, "position").empty());
    ASSERT_TRUE(text_of(out, "balance").empty());
    ASSERT_TRUE(text_of(out, "activity").empty());
    ASSERT_TRUE(text_of(out, "mcp").empty());
}

TEST(core_segments_show_tasks_and_agents_as_separate_cells) {
    auto registry = core_registry();
    StatusSnapshot one = base_snapshot();
    one.running_tasks = 1;
    one.undelivered_tasks = 1;
    one.subagents_available = true;
    one.active_agents = 1;
    one.max_agents = 2;
    auto out = registry.render(one);
    ASSERT_EQ(text_of(out, "tasks"), std::string("[t1!1]"));
    ASSERT_EQ(text_of(out, "agents"), std::string("[a1/2]"));
    ASSERT_TRUE(text_of(out, "activity").empty());

    StatusSnapshot many = base_snapshot();
    many.running_tasks = 3;
    many.subagents_available = true;
    many.active_agents = 1;
    many.max_agents = 4;
    many.waiting_agents = 2;
    out = registry.render(many);
    ASSERT_EQ(text_of(out, "tasks"), std::string("[t3]"));
    ASSERT_EQ(text_of(out, "agents"), std::string("[a1/4+2]"));
}

TEST(core_segments_prefer_a_running_tool_over_idle) {
    auto registry = core_registry();
    StatusSnapshot tool = base_snapshot();
    tool.running_tool = "search";
    ASSERT_EQ(text_of(registry.render(tool), "activity"), std::string("  search\u2026"));
}

TEST(core_segments_show_scroll_mode_only_when_on) {
    auto registry = core_registry();
    StatusSnapshot scrolling = base_snapshot();
    scrolling.scroll_mode = true;
    auto out = registry.render(scrolling);
    ASSERT_EQ(text_of(out, "scroll"), std::string(" S "));
    for (const auto& s : out)
        if (s.id == "scroll")
            ASSERT_EQ(s.drop_priority, 0); // never dropped
}

TEST(core_segments_escalate_lag_tone) {
    auto registry = core_registry();

    StatusSnapshot slow = base_snapshot();
    slow.latency_ms = 7000;
    for (const auto& s : registry.render(slow))
        if (s.id == "lag")
            ASSERT_TRUE(s.tone == StatusTone::Crit);

    StatusSnapshot warm = base_snapshot();
    warm.latency_ms = 2000;
    for (const auto& s : registry.render(warm))
        if (s.id == "lag")
            ASSERT_TRUE(s.tone == StatusTone::Warn);

    StatusSnapshot fast = base_snapshot();
    fast.latency_ms = 100;
    for (const auto& s : registry.render(fast))
        if (s.id == "lag")
            ASSERT_TRUE(s.tone == StatusTone::Dim);
}

// ---------------------------------------------------------------------------
// Panels (PF-3.2)
// ---------------------------------------------------------------------------

TEST(panel_registry_preserves_registration_order) {
    PanelRegistry panels;
    panels.add("plug", {"first", "First", [](int) { return std::vector<std::string>{"a"}; }, {}});
    panels.add("plug", {"second", "Second", [](int) { return std::vector<std::string>{"b"}; }, {}});

    auto all = panels.all();
    ASSERT_EQ(all.size(), 2u);
    ASSERT_EQ(all[0].id, std::string("first"));
    ASSERT_EQ(all[1].id, std::string("second"));
    ASSERT_EQ(panels.size(), 2u);
}

TEST(panel_registry_passes_the_offered_width) {
    PanelRegistry panels;
    int seen = 0;
    panels.add("plug", {"w",
                        "W",
                        [&seen](int width) {
                            seen = width;
                            return std::vector<std::string>{"x"};
                        },
                        {}});

    const auto* spec = panels.find("w");
    ASSERT(spec != nullptr);
    ASSERT_EQ(spec->lines(42).size(), 1u);
    ASSERT_EQ(seen, 42);
    ASSERT(panels.find("missing") == nullptr);
}

TEST(panel_registry_routes_keys_to_the_panel_first) {
    PanelRegistry panels;
    int consumed_keys = 0;
    panels.add("plug", {"k", "K", [](int) { return std::vector<std::string>{}; },
                        [&consumed_keys](int key) {
                            ++consumed_keys;
                            return key == 'x'; // consumes one key only
                        }});

    const auto* spec = panels.find("k");
    ASSERT(spec != nullptr);
    ASSERT_TRUE(spec->on_key('x'));
    ASSERT_FALSE(spec->on_key('y'));
    ASSERT_EQ(consumed_keys, 2);
}

TEST(panel_registry_removal_takes_only_that_panel) {
    PanelRegistry panels;
    auto keep =
        panels.add("plug", {"keep", "K", [](int) { return std::vector<std::string>{}; }, {}});
    auto drop =
        panels.add("plug", {"drop", "D", [](int) { return std::vector<std::string>{}; }, {}});
    ASSERT_EQ(panels.size(), 2u);

    drop.remove();
    ASSERT_EQ(panels.size(), 1u);
    ASSERT(panels.find("keep") != nullptr);
    ASSERT(panels.find("drop") == nullptr);
    keep.remove();
    ASSERT_TRUE(panels.all().empty());
}

TEST(panel_capability_installs_and_unwinds) {
    ToolRegistry tools;
    PromptRegistry prompts;
    StatusRegistry status;
    PanelRegistry panels;
    WalletRegistry wallets;
    EventBus bus;
    CommandRegistry commands;
    SettingsRegistry settings;
    auto search_backends = std::make_shared<SearchBackendRegistry>();
    PluginServices services(tools, prompts, status, panels, wallets, search_backends, bus,
                            commands);
    services.set_settings(settings);
    services.set_owner("gemini");

    PanelCapability cap(PanelSpec{
        "gemini_models", "Gemini models", [](int) { return std::vector<std::string>{"m1"}; }, {}});
    InstallResult r = cap.install(services);
    ASSERT_TRUE(r.ok);
    ASSERT_TRUE(r.contribution.kind == CapabilityKind::Panel);
    ASSERT_EQ(panels.size(), 1u);

    r.contribution.remove();
    ASSERT_EQ(panels.size(), 0u);
}

TEST(console_panel_lists_plugins_and_their_contributions) {
    const std::string dir = "/tmp/amber_plugin_test_console";
    std::filesystem::remove_all(dir);
    setenv("XDG_CONFIG_HOME", dir.c_str(), 1);

    ToolRegistry tools;
    Config cfg;
    Workspace ws;
    PluginRuntime runtime(tools, cfg, ws);
    agent::add_bundled_plugins(runtime);
    runtime.start();

    // The console is registered by the runtime itself, before any plugin, so
    // "open the panels" always lands on it.
    const auto panels = runtime.panels().all();
    ASSERT(!panels.empty());
    ASSERT_EQ(panels[0].id, std::string("plugins"));

    std::string text;
    for (const auto& line : plugin_console_lines(runtime))
        text += line + "\n";
    ASSERT(text.find("metrics") != std::string::npos);
    ASSERT(text.find("gemini") != std::string::npos);
    ASSERT(text.find("provider:gemini") != std::string::npos);
    // kilocode contributes a wallet (its fetch), not a bespoke bar segment:
    // the readout itself is core, so every provider renders the same way.
    ASSERT(text.find("wallet:kilocode") != std::string::npos);
    ASSERT(text.find("/set plugin on|off <id>") != std::string::npos);

    // Grouped by category, so a long list is scanned by heading rather than
    // read line by line. Providers come first, by design.
    const std::size_t provider_at = text.find("\nprovider\n");
    const std::size_t obs_at = text.find("\nobservability\n");
    ASSERT(provider_at != std::string::npos);
    ASSERT(obs_at != std::string::npos);
    ASSERT(provider_at < obs_at);
    // Each entry carries its one-line summary.
    ASSERT(text.find("Kilo gateway") != std::string::npos);
    ASSERT(text.find("Counts turns") != std::string::npos);

    // A disabled plugin reports itself as off, and its contributions are gone.
    ASSERT_TRUE(runtime.set_state("gemini", false));
    std::string after;
    for (const auto& line : plugin_console_lines(runtime))
        after += line + "\n";
    ASSERT(after.find("provider:gemini") == std::string::npos);

    unsetenv("XDG_CONFIG_HOME");
    std::filesystem::remove_all(dir);
}

namespace {

// A plugin that invents its own category: the vocabulary is core-declared but
// open, so no core edit is needed to add one.
class AcmePlugin : public IPlugin {
public:
    std::string id() const override { return "acme"; }
    std::string version() const override { return "2.1.0"; }
    std::string name() const override { return "Acme"; }
    std::string description() const override { return "Picked its own group."; }
    std::string category() const override { return "acme"; }
    bool initialize(const PluginContext&) override { return true; }
    void shutdown() override {}
};

// A plugin that declares none of the optional metadata.
class BarePlugin : public IPlugin {
public:
    std::string id() const override { return "bare"; }
    std::string version() const override { return "1.0.0"; }
    std::string name() const override { return "Bare"; }
    bool initialize(const PluginContext&) override { return true; }
    void shutdown() override {}
};

} // namespace

TEST(plugin_console_gives_an_unknown_category_its_own_group) {
    const std::string dir = "/tmp/amber_plugin_test_unknown_cat";
    std::filesystem::remove_all(dir);
    setenv("XDG_CONFIG_HOME", dir.c_str(), 1);

    ToolRegistry tools;
    Config cfg;
    Workspace ws;
    PluginRuntime runtime(tools, cfg, ws);
    runtime.add(std::make_shared<AcmePlugin>());
    runtime.start();

    std::string text;
    for (const auto& line : plugin_console_lines(runtime))
        text += line + "\n";

    ASSERT(text.find("\nacme\n") != std::string::npos);
    ASSERT(text.find("Picked its own group.") != std::string::npos);
    // Unknown groups sort after the known set but before "other".
    ASSERT(text.find("\nacme\n") < text.find("\nother\n"));

    // And the status carries the metadata through to the detail view.
    const auto status = runtime.status("acme");
    ASSERT_EQ(status.category, std::string("acme"));
    ASSERT_EQ(status.description, std::string("Picked its own group."));
    ASSERT_EQ(status.version, std::string("2.1.0"));

    unsetenv("XDG_CONFIG_HOME");
    std::filesystem::remove_all(dir);
}

TEST(plugin_console_makes_undeclared_metadata_visible) {
    const std::string dir = "/tmp/amber_plugin_test_bare_meta";
    std::filesystem::remove_all(dir);
    setenv("XDG_CONFIG_HOME", dir.c_str(), 1);

    ToolRegistry tools;
    Config cfg;
    Workspace ws;
    PluginRuntime runtime(tools, cfg, ws);
    runtime.add(std::make_shared<BarePlugin>());
    runtime.start();

    std::string text;
    for (const auto& line : plugin_console_lines(runtime))
        text += line + "\n";

    // Undeclared metadata is shown as such rather than silently omitted: a
    // missing category or description is a gap the author can see.
    ASSERT(text.find("\nother\n") != std::string::npos);
    ASSERT(text.find("(no description)") != std::string::npos);

    const auto status = runtime.status("bare");
    ASSERT_EQ(status.category, std::string("other"));
    ASSERT_TRUE(status.description.empty());

    unsetenv("XDG_CONFIG_HOME");
    std::filesystem::remove_all(dir);
}

TEST(status_segment_capability_installs_and_unwinds) {
    ToolRegistry tools;
    PromptRegistry prompts;
    StatusRegistry status;
    PanelRegistry panels;
    WalletRegistry wallets;
    EventBus bus;
    CommandRegistry commands;
    SettingsRegistry settings;
    auto search_backends = std::make_shared<SearchBackendRegistry>();
    PluginServices services(tools, prompts, status, panels, wallets, search_backends, bus,
                            commands);
    services.set_settings(settings);
    services.set_owner("gemini");

    StatusSegmentCapability cap("balance", 850, 4, [](const StatusSnapshot&) {
        return StatusText{"$3.50", StatusTone::Good};
    });
    InstallResult r = cap.install(services);
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(status.size(), 1u);

    auto out = status.render(StatusSnapshot{});
    ASSERT_EQ(out.size(), 1u);
    ASSERT_EQ(out[0].text, std::string("$3.50"));
    ASSERT_EQ(out[0].drop_priority, 4);

    r.contribution.remove();
    ASSERT_EQ(status.size(), 0u);
    ASSERT_TRUE(status.render(StatusSnapshot{}).empty());
}
