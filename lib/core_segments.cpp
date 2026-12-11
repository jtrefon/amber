#include "agent/core_segments.h"

#include "agent/compact.h"
#include "agent/extensions.h"
#include "agent/statusbar.h"

#include <cmath>
#include <string>
#include <utility>

namespace agent {

namespace {

// Priorities leave gaps so a plugin can slot a segment between the built-ins
// without renumbering them.
enum Priority {
    kWindow = 100,
    kTasks = 150,
    kAgents = 175,
    kModel = 200,
    kMode = 300,
    kScroll = 400,
    kPosition = 450,
    kLag = 500,
    kTps = 600,
    kTokens = 700,
    kActivity = 900,
};

// Drop priority is what goes first when the terminal is too narrow: the
// least-important segment has the highest number. Scroll mode never drops (0
// means "keep"), because the user asked for it explicitly.
//
// The transients go before the cost readout. Lag and tps describe ONE completed
// exchange and are stale until the next one; the token meter is the session's
// spend, and it used to drop first (drop 7, ahead of everything), which on a
// ~100-column terminal made it look broken rather than crowded.
enum Drop {
    kScrollDrop = 0,
    kActivityDrop = 1,
    kTasksDrop = 2,
    kAgentsDrop = 2,
    kModeDrop = 2,
    kWindowDrop = 3,
    kModelDrop = 4,
    kTokensDrop = 5,
    kPositionDrop = 6,
    kTpsDrop = 7,
    kLagDrop = 8,
};

std::string dashed(const char* glyph) {
    return {glyph};
}

std::unique_ptr<Capability> segment(const char* id, int priority, int drop_priority,
                                    StatusRegistry::Render render) {
    return std::make_unique<StatusSegmentCapability>(id, priority, drop_priority,
                                                     std::move(render));
}

StatusText render_window(const StatusSnapshot& s) {
    // The leading "s" named a session when the cell also counted background
    // queues. Those moved to their own readout, so the letter only confused
    // the count of open windows.
    return StatusText{"[" + compact::count(s.window_index) + "/" + compact::count(s.window_count) +
                          "]",
                      StatusTone::Banner};
}

StatusText render_tasks(const StatusSnapshot& s) {
    if (s.running_tasks <= 0 && s.undelivered_tasks <= 0)
        return StatusText{};
    std::string text = "[t" + compact::count(s.running_tasks);
    if (s.undelivered_tasks > 0)
        text += "!" + compact::count(s.undelivered_tasks);
    text += "]";
    return StatusText{std::move(text), StatusTone::Warn};
}

StatusText render_agents(const StatusSnapshot& s) {
    if (!s.subagents_available || (s.active_agents <= 0 && s.waiting_agents <= 0))
        return StatusText{};
    std::string text = "[a" + compact::count(s.active_agents) + "/" + compact::count(s.max_agents);
    if (s.waiting_agents > 0)
        text += "+" + compact::count(s.waiting_agents);
    text += "]";
    return StatusText{std::move(text), StatusTone::Good};
}

// One cell: provider, model, reasoning badge. The provider sits INSIDE the model
// cell, separated by "|", rather than in a cell of its own.
//
// A separate cell was tried first and rejected: StatusTone::Accent maps to
// P_BUTTON_ACT, which is white-on-YELLOW -- a filled button pair that rendered as
// a yellow frame glued to the window indicator and away from the model. The bar
// does not use backgrounds, so the provider takes StatusTone::Warn, which is
// P_GAUGE_WARN: yellow foreground on the bar's own blue, no background.
//
// One segment rather than two abutting ones: a dropped segment would otherwise
// leave an unbalanced bracket ("model(high)]" with no "[provider|"), and the bar
// drops by width on a narrow terminal.
StatusText render_model(const StatusSnapshot& s) {
    std::string cell;
    if (!s.provider.empty())
        cell += s.provider + "|";
    cell += s.model;
    if (!s.reasoning_effort.empty())
        cell += bar::reasoning_badge(s.reasoning_effort);
    // The profile qualifies the connection the way the provider qualifies the
    // model. The implicit default is omitted: on a single-account install it
    // would take bar width to say nothing, and /profile always answers.
    if (!s.profile.empty() && s.profile != "default")
        cell += " @" + s.profile;
    return StatusText{" [" + cell + "]", StatusTone::Warn};
}

StatusText render_mode(const StatusSnapshot& s) {
    switch (s.mode) {
    case AgentMode::Read:
        return StatusText{" read ", StatusTone::Good};
    case AgentMode::Write:
        return StatusText{" write ", StatusTone::Warn};
    case AgentMode::Yolo:
        return StatusText{" yolo ", StatusTone::Accent};
    }
    return StatusText{};
}

StatusText render_scroll(const StatusSnapshot& s) {
    if (!s.scroll_mode)
        return StatusText{};
    return StatusText{" S ", StatusTone::Good};
}

// How far the viewport is above the live edge. Nothing at the edge -- the
// default state needs no badge -- then one chevron plus the percentage, and the
// chevron alone at the very top (100 is the one three-digit percentage, and the
// arrow already says it). Tone is Banner, not a green/yellow/red ramp: on this
// bar colour means health, and position is not a health state.
StatusText render_position(const StatusSnapshot& s) {
    if (s.scroll_pct <= 0)
        return StatusText{};
    if (s.scroll_pct >= 100)
        return StatusText{"  " + dashed(bar::chevron_up()), StatusTone::Banner};
    return StatusText{"  " + dashed(bar::chevron_up()) + compact::percent(s.scroll_pct) + "%",
                      StatusTone::Banner};
}

StatusText render_lag(const StatusSnapshot& s) {
    // One space: the stopwatch's right edge sits on the first digit otherwise.
    const std::string mark = std::string("  ") + bar::lag() + " ";
    if (s.latency_ms < 0)
        return StatusText{mark + dashed(bar::emdash()), StatusTone::Dim};
    StatusTone tone = StatusTone::Dim;
    if (s.latency_ms > 5000)
        tone = StatusTone::Crit;
    else if (s.latency_ms > 1000)
        tone = StatusTone::Warn;
    return StatusText{mark + compact::duration_ms(s.latency_ms), tone};
}

StatusText render_tps(const StatusSnapshot& s) {
    if (s.tps <= 0.0)
        return StatusText{"  " + dashed(bar::emdash()) + " t/s", StatusTone::Dim};
    return StatusText{"  " + compact::count(std::lround(s.tps)) + " t/s", StatusTone::Dim};
}

// Upstream is the wire, not the context fill. When the provider reported a
// cache, the first number is the full-price delta and the second is the
// discounted reread. Downstream is generated tokens and is never split.
StatusText render_tokens(const StatusSnapshot& s) {
    const std::string down =
        s.usage.measured ? compact::count(s.usage.completion_tokens) : dashed(bar::emdash());
    std::string up = dashed(bar::emdash());
    if (s.usage.measured) {
        const UpstreamSplit split = upstream_split(s.usage);
        up = compact::count(split.split ? split.full : s.usage.prompt_tokens);
        if (split.split)
            up += std::string(" ") + bar::cached() + compact::count(split.cached);
    }
    return StatusText{"  " + dashed(bar::up()) + up + " " + dashed(bar::down()) + down,
                      StatusTone::Dim};
}

StatusText render_activity(const StatusSnapshot& s) {
    if (!s.running_tool.empty())
        return StatusText{"  " + s.running_tool + "\u2026", StatusTone::Warn};
    return StatusText{};
}

} // namespace

std::vector<std::unique_ptr<Capability>> core_status_capabilities() {
    std::vector<std::unique_ptr<Capability>> caps;
    caps.push_back(segment("window", kWindow, kWindowDrop, render_window));
    caps.push_back(segment("tasks", kTasks, kTasksDrop, render_tasks));
    caps.push_back(segment("agents", kAgents, kAgentsDrop, render_agents));
    caps.push_back(segment("model", kModel, kModelDrop, render_model));
    caps.push_back(segment("mode", kMode, kModeDrop, render_mode));
    caps.push_back(segment("scroll", kScroll, kScrollDrop, render_scroll));
    caps.push_back(segment("position", kPosition, kPositionDrop, render_position));
    caps.push_back(segment("lag", kLag, kLagDrop, render_lag));
    caps.push_back(segment("tps", kTps, kTpsDrop, render_tps));
    caps.push_back(segment("tokens", kTokens, kTokensDrop, render_tokens));
    caps.push_back(segment("activity", kActivity, kActivityDrop, render_activity));
    return caps;
}

} // namespace agent
