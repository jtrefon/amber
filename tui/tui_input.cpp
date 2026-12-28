
#include "tui.h"
#include "cache_note.h"
#include "usage_report.h"

#include <agent/compact.h>
#include <agent/next_suggestion.h>
#include "feed_manager.h"
#include "tui/list_panel.h"
#include "tui/model_picker.h"
#include "tui/confirm_panel.h"
#include "tui/path_confine.h"
#include "tui/provider_form.h"
#include "tui/toggle_value.h"
#include "tui/window_ops.h"
#include "tui/widgets.h"
#include "tui/theme.h"
#include "tui/keys.h"
#include "tui/drawer_rows.h"
#include "tui/screen_view.h"
#include "plugins/watch/watch_plugin.h"
#include "tui/research_workspace.h"
#include "agent/model_probe.h"
#include "agent/provider_health.h"
#include "agent/config_paths.h"
#include "agent/data_path.h"
#include "agent/skill_shelves.h"
#include "agent/plugin_console.h"
#include "agent/plugin_runtime.h"
#include "agent/skill_cli.h"
#include "agent/skill_commands.h"
#include "agent/skill_install.h"
#include "agent/skill_index.h"
#include "agent/skill_ledger.h"
#include "tui/skills_explorer.h"
#include "agent/mcp_commands.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <agent/job.h>
#include <agent/task.h>
#include <agent/task_format.h>
#include <agent/task_job.h>
#include <agent/workspace.h>
#include <agent/worktree.h>

namespace tui {

namespace {

std::string mode_name(agent::AgentMode m) {
    if (m == agent::AgentMode::Read)
        return "read";
    if (m == agent::AgentMode::Yolo)
        return "yolo";
    return "write";
}

struct ModelChoice {
    bool found = false;
    agent::ModelCapabilities caps;
};

std::vector<std::string> split_words(const std::string& text) {
    std::istringstream in(text);
    std::vector<std::string> out;
    std::string word;
    while (in >> word)
        out.push_back(word);
    return out;
}

std::vector<std::string> learn_panel_rows(const std::vector<agent::LearnItem>& items) {
    std::vector<std::string> rows;
    rows.reserve(items.size());
    for (const auto& item : items) {
        std::string row = item.type + " · " + item.name + " · ev " + std::to_string(item.evidence);
        if (item.promoted)
            row += " · promoted";
        rows.push_back(std::move(row));
    }
    return rows;
}

const char* worktree_state_label(agent::WorktreeState state) {
    switch (state) {
    case agent::WorktreeState::Live:
        return "live";
    case agent::WorktreeState::Parked:
        return "parked";
    case agent::WorktreeState::Kept:
        return "kept";
    }
    return "?";
}

// The model row also carries the limits/reasoning the listing advertised; the
// request must respect them, so the pick hands them to the agent.
ModelChoice find_model(const std::vector<agent::ModelInfo>& models, const std::string& id) {
    for (const auto& m : models) {
        if (m.id != id)
            continue;
        agent::ModelCapabilities caps = agent::capabilities_of(m);
        if (caps.context == 0)
            caps.context = m.context_train;
        return {true, std::move(caps)};
    }
    return {};
}

} // namespace

void Tui::fold_reasoning(Window& w) {
    std::string summary = w.reason.fold();
    if (!summary.empty())
        append_line_to(w, P_REASONING, summary);
}

void Tui::flush_stream(Window& w, bool closing) {
    fold_reasoning(w);
    if (w.stream_buf.empty())
        return;
    // Commit the streamed reply through the Markdown renderer so headings,
    // code fences, lists, etc. survive into the scrollback (the live preview
    // in draw() already renders it as Markdown). A closing trailer is the
    // suggestion, already delivered to the composer, and stays out of the
    // scrollback. Any other ending releases the held line.
    std::string text = w.stream_buf;
    if (closing) {
        const agent::NextSuggestion split = agent::split_next_suggestion(text);
        if (!split.suggestion.empty())
            text = split.visible;
    }
    append_markdown(w, text);
    w.stream_buf.clear();
    w.stream_ts.clear();
    draw();
}

void SlashDispatcher::cmd_set_detection_toggle(const std::string& key, const std::string& val) {
    if (!valid_toggle(val)) {
        tui_.append_line(P_STATUS,
                         "usage: /set detection " + key + " off|on|toggle (got: " + val + ")");
        return;
    }
    // One predicate, four uses below; testing the key again at each one cost a branch
    // and made it possible to read the hint for one setting over a value set on another.
    const bool loop = key == "loop";
    bool* field = loop ? &tui_.cfg_.detection_loop : &tui_.cfg_.detection_duplicate;
    const bool new_val = parse_toggle(val, *field);
    *field = new_val;
    if (auto& agent = tui_.win().agent) {
        if (loop)
            agent->set_detection_loop(new_val);
        else
            agent->set_detection_duplicate(new_val);
    }
    const std::string hint = loop ? (new_val ? "breaks on repeat" : "runs until stop")
                                  : (new_val ? "rejects duplicates" : "may repeat calls");
    tui_.append_line(P_STATUS,
                     "detection " + key + ": " + (new_val ? "on" : "off") + " \u2014 " + hint);
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::cmd_set_subagent_parallel(const std::string& val) {
    if (!valid_toggle(val)) {
        tui_.append_line(P_STATUS,
                         "usage: /set subagent parallel on|off|toggle (got: " + val + ")");
        return;
    }
    bool new_val;
    if (val == "on")
        new_val = true;
    else if (val == "off")
        new_val = false;
    else
        new_val = !tui_.subagents_.parallel();
    tui_.subagents_.set_parallel(new_val);
    tui_.cfg_.subagent_parallel = new_val;
    tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
    tui_.append_line(P_STATUS, std::string("subagent parallel: ") + (new_val ? "on" : "off") +
                                   " \u2014 " +
                                   (new_val ? "concurrent workers" : "serial (cache-friendly)"));
    tui_.draw();
}

void SlashDispatcher::cmd_set_subagent_max(const std::string& val) {
    int n = 0;
    try {
        n = std::stoi(val);
    } catch (...) {
        n = -1;
    }
    if (n < 1 || n > 16) {
        tui_.append_line(P_STATUS, "usage: /set subagent max <1-16> (got: " + val + ")");
        return;
    }
    tui_.subagents_.set_max(n);
    tui_.cfg_.subagent_max = n;
    tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
    tui_.append_line(P_STATUS, "subagent max: " + std::to_string(n));
    tui_.draw();
}

void SlashDispatcher::cmd_get_subagent() {
    tui_.append_line(P_STATUS, std::string("subagent parallel: ") +
                                   (tui_.subagents_.parallel() ? "on" : "off") +
                                   ", max: " + std::to_string(tui_.subagents_.max()));
    tui_.draw();
}

bool SlashDispatcher::busy_reject(const std::string& what) {
    // Only the ACTIVE window's run gates settings — a sibling's agent
    // running in the background must never lock this window's commands.
    if (!tui_.runs_.busy(tui_.win().id))
        return false;
    tui_.append_line(P_STATUS, what + ": agent is busy \u2014 apply when idle");
    return true;
}

void SlashDispatcher::cmd_set_reasoning_effort(const std::string& val) {
    if (busy_reject("reasoning effort"))
        return;

    if (!agent::reasoning_effort_allowed(tui_.cfg_, val)) {
        tui_.append_line(P_STATUS, reasoning_rejection_text(tui_.cfg_, val));
        return;
    }
    tui_.cfg_.reasoning_effort = val;
    if (tui_.win().agent)
        tui_.win().agent->set_reasoning_effort(val);
    tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
    tui_.append_line(P_STATUS, "reasoning effort: " + val + " (applies from the next turn)");
    tui_.draw();
}

void SlashDispatcher::cmd_get_reasoning() {
    const std::string sent = agent::effective_reasoning_effort(tui_.cfg_);
    tui_.append_line(P_STATUS, "reasoning effort: configured=" + tui_.cfg_.reasoning_effort +
                                   " sent=" + (sent.empty() ? "(none)" : sent));
    tui_.draw();
}

// /set <dotted.key> <value>: route through the SettingRegistry. Returns true
// when the key existed and the value was applied (or the setter reported its own
// error); false lets the caller try the other /set forms.
bool SlashDispatcher::apply_setting_key(const std::string& arg) {
    const size_t sp = arg.find(' ');
    const std::string key = (sp == std::string::npos) ? arg : arg.substr(0, sp);
    const std::string val = (sp == std::string::npos) ? "" : arg.substr(sp + 1);
    const Setting* s = tui_.settings_.find(key);
    if (!s || !s->setter || val.empty())
        return false;
    try {
        s->setter(std::string(val));
    } catch (const std::exception& e) {
        tui_.append_line(P_STATUS, s->key + ": " + e.what());
        return true;
    }
    tui_.append_line(P_STATUS,
                     s->key + ": " + s->getter() + "  \u2014  " + tui_.settings_.help_for(s->key));
    tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
    return true;
}

// The bare /set overview: the current value of every documented option.
void SlashDispatcher::print_set_overview() {
    const auto& cfg = tui_.cfg_;
    tui_.append_line(P_STATUS, "detection loop: " + std::string(cfg.detection_loop ? "on" : "off"));
    tui_.append_line(P_STATUS,
                     "detection duplicate: " + std::string(cfg.detection_duplicate ? "on" : "off"));
    tui_.append_line(P_STATUS,
                     "display markdown: " + std::string(tui_.win().markdown_on ? "on" : "off"));
    tui_.append_line(P_STATUS, "policy: " + mode_name(cfg.mode));
    tui_.append_line(P_STATUS,
                     "compression threshold: " + std::to_string(compression_threshold_effective()));
    tui_.append_line(P_STATUS,
                     "compression min_turns: " + std::to_string(cfg.compression_min_turns_explicit
                                                                    ? cfg.compression_min_turns
                                                                    : 10));
    tui_.append_line(P_STATUS, "provider: " + cfg.provider_name);
    tui_.append_line(P_STATUS, "model: " + cfg.model);
    tui_.append_line(P_STATUS, "thinking: " + cfg.thinking);
    tui_.append_line(P_STATUS, "Use /set <option> <value> to change a setting");
    tui_.draw();
}

// The /set policy namespace page. Registered as the namespace's own action, so
// no handler has to recognise the name: the tree already knows which node was
// typed.
void SlashDispatcher::cmd_set_policy_usage() {
    tui_.append_line(P_STATUS,
                     "usage: /set policy mode <read|write|yolo> | /set policy rule <tool> "
                     "<allow|deny|ask> | /set policy timeout <N> | /set policy approval <on|off>");
    tui_.draw();
}

// Unknown option: the hint is derived from the tree, never hardcoded.
void SlashDispatcher::print_unknown_setting_hint(const std::string& arg) {
    std::string hint;
    for (const auto& child : tui_.settings_.children_of("set")) {
        if (!hint.empty())
            hint += ", ";
        hint += child;
    }
    tui_.append_line(P_STATUS,
                     "unknown option: " + arg + (hint.empty() ? "" : " (try: " + hint + ")"));
}

void SlashDispatcher::cmd_set(const std::string& arg) {
    // Dotted keys via SettingRegistry (e.g. "compression.threshold 0.8").
    if (arg.find('.') != std::string::npos && apply_setting_key(arg))
        return;
    if (arg.empty()) {
        print_set_overview();
        return;
    }
    print_unknown_setting_hint(arg);
}

void SlashDispatcher::cmd_get(const std::string& arg) {
    // Namespace fallback: dotted keys, namespace expansions, learn/mcp
    // summaries, and the config screen.
    const Setting* reg = tui_.settings_.find(arg);
    if (reg && reg->getter) {
        std::string help_text = tui_.settings_.help_for(arg);
        std::string msg = arg + ": " + reg->getter();
        if (!help_text.empty())
            msg += "  \u2014  " + help_text;
        tui_.append_line(P_STATUS, msg);
        return;
    }
    auto subs = tui_.settings_.keys_in(arg);
    if (!subs.empty()) {
        for (const auto& sub : subs) {
            std::string key = arg;
            key += '.';
            key += sub;
            cmd_get(key);
        }
        return;
    }
    tui_.config_screen();
    tui_.redraw_after_modal();
}

void LearnSurface::summary() {
    if (!ui_.win().agent) {
        ui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    auto lines = agent::learn_summary_lines(ui_.win().agent->memory_store(),
                                            ui_.win().agent->experience_config());
    for (const auto& line : lines)
        ui_.append_line(P_STATUS, line);
    ui_.draw();
}

void LearnSurface::usage() {
    ui_.append_line(P_STATUS, "usage: /learn show [memory|skill|tag] | show <id> | "
                              "forget <id> | pin <id> on|off | panel");
    ui_.draw();
}

void LearnSurface::show(const std::string& arg) {
    if (!ui_.win().agent) {
        ui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    agent::MemoryStore* store = ui_.win().agent->memory_store();
    if (store && !arg.empty() && arg != "memory" && arg != "skill") {
        std::string error;
        auto detail = agent::learn_inspect_lines(store, arg, error);
        if (error.empty()) {
            for (const auto& line : detail)
                ui_.append_line(P_STATUS, line);
            ui_.draw();
            return;
        }
    }
    for (const auto& line : agent::learn_show_lines(store, arg))
        ui_.append_line(P_STATUS, line);
    ui_.draw();
}

void LearnSurface::forget(const std::string& arg) {
    if (!ui_.win().agent) {
        ui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    if (arg.empty()) {
        usage();
        return;
    }
    const std::string error = ui_.win().agent->learn_forget(arg);
    ui_.append_line(P_STATUS, error.empty() ? "removed " + arg : error);
    ui_.draw();
}

void LearnSurface::pin(const std::string& arg) {
    if (!ui_.win().agent) {
        ui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    const std::size_t space = arg.find(' ');
    const std::string id = space == std::string::npos ? arg : arg.substr(0, space);
    const std::string value = space == std::string::npos ? "" : arg.substr(space + 1);
    if (id.empty() || (value != "on" && value != "off")) {
        usage();
        return;
    }
    const std::string error = ui_.win().agent->learn_pin(id, value == "on");
    ui_.append_line(P_STATUS, error.empty() ? "pinned " + id + ": " + value : error);
    ui_.draw();
}

bool LearnSurface::panel_action(const agent::LearnItem& item, agent::MemoryStore* store) {
    const int action = menu_select(item.name, {"Inspect", "Forget", "Promote/Unpromote", "Close"});
    if (action < 0 || action == 3)
        return false;
    if (action == 0) {
        std::string error;
        auto detail = agent::learn_inspect_lines(store, item.id, error);
        if (error.empty())
            info_dialog(item.name, detail);
        return true;
    }
    if (action == 1) {
        ConfirmPanel confirm("Forget learned item", "Forget \"" + item.name + "\"?");
        if (!confirm.run())
            return true;
        const std::string error = ui_.win().agent->learn_forget(item.id);
        if (!error.empty())
            ui_.append_line(P_STATUS, error);
        return true;
    }
    const std::string error = ui_.win().agent->learn_pin(item.id, !item.promoted);
    if (!error.empty())
        ui_.append_line(P_STATUS, error);
    return true;
}

void LearnSurface::panel() {
    if (!ui_.win().agent) {
        ui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    agent::MemoryStore* store = ui_.win().agent->memory_store();
    if (!store) {
        ui_.append_line(P_STATUS, "experience store disabled");
        ui_.draw();
        return;
    }

    ModalScope scope;
    bool keep_open = true;
    while (keep_open) {
        const auto items = agent::learn_items(store, "");
        if (items.empty()) {
            ui_.append_line(P_STATUS, "(no learned items)");
            break;
        }
        ListPanel panel("Learned items", learn_panel_rows(items));
        const int selected = panel.run();
        if (selected < 0 || static_cast<std::size_t>(selected) >= items.size())
            keep_open = false;
        else
            keep_open = panel_action(items[static_cast<std::size_t>(selected)], store);
    }
    ui_.draw();
}

void SlashDispatcher::cmd_get_config() {
    tui_.config_screen();
    tui_.redraw_after_modal();
}

// Where amber keeps its own files, resolved (XDG overrides included). One line
// per entry, so the readout stays greppable, and the same table the bundled
// amber-config skill renders its body from -- the two cannot describe
// different files.
void SlashDispatcher::cmd_get_config_paths() {
    for (const auto& p : agent::config_paths()) {
        std::string line = "  " + p.what;
        if (line.size() < 18)
            line += std::string(18 - line.size(), ' ');
        else
            line += "  ";
        tui_.append_line(P_STATUS, line + p.path);
    }
}

namespace {

std::string mb_text(std::uint64_t bytes) {
    return std::to_string(bytes / (1024ull * 1024ull)) + " MB";
}

// Local date, or "none" for an empty directory: the readout is for a human
// deciding whether the policy is doing the right thing.
std::string date_text(std::time_t when) {
    if (when == 0)
        return "none";
    std::tm tm{};
    localtime_r(&when, &tm);
    char buf[32];
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm) == 0)
        return "unknown";
    return buf;
}

} // namespace

void SlashDispatcher::cmd_logs_get() {
    const agent::RetentionPolicy policy = tui_.cfg_.log_retention_policy();
    const std::string dir = agent::Workspace::state_dir() + "/logs";
    const agent::FileStats logs = agent::summarize_files(agent::scan_regular_files(dir));
    const std::string sessions_dir = agent::Workspace::state_dir() + "/sessions";
    const agent::FileStats sessions =
        agent::summarize_files(agent::scan_regular_files(sessions_dir));
    tui_.append_line(P_STATUS, "  logs        " + dir);
    tui_.append_line(P_STATUS, "  files       " + std::to_string(logs.files) + " (" +
                                   mb_text(logs.bytes) + "), oldest " + date_text(logs.oldest) +
                                   ", newest " + date_text(logs.newest));
    tui_.append_line(P_STATUS, "  retention: " + std::to_string(policy.days) + " days");
    tui_.append_line(P_STATUS,
                     "  cap: " + std::to_string(policy.max_bytes / (1024ull * 1024ull)) + " MB");
    tui_.append_line(P_STATUS, "  journal     errors.jsonl (kept)");
    tui_.append_line(P_STATUS, "  sessions:   " + std::to_string(sessions.files) + " files, " +
                                   mb_text(sessions.bytes) + " (never deleted automatically)");
}

void SlashDispatcher::cmd_logs_set(const std::string& verb, const std::string& value) {
    if (verb == "prune") {
        tui_.log_retention_.start(true);
        tui_.append_line(P_STATUS, "log retention: started");
        return;
    }
    if (verb == "retention" || verb == "max") {
        const bool days = verb == "retention";
        const auto n = text::parse_setting_int(value, 1, days ? 3650 : 1048576);
        if (!n) {
            tui_.append_line(P_STATUS, "logs." + verb + ": invalid value (1-" +
                                           std::to_string(days ? 3650 : 1048576) + "): " + value);
            return;
        }
        if (days)
            tui_.cfg_.log_retention_days = *n;
        else
            tui_.cfg_.log_max_mb = *n;
        tui_.append_line(P_STATUS, days ? "logs retention: " + std::to_string(*n) + " days"
                                        : "logs cap: " + std::to_string(*n) + " MB");
        if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
            tui_.append_line(P_STATUS, "warning: could not save to " +
                                           tui_.session_controller_->settings_path());
        return;
    }
    const agent::RetentionPolicy policy = tui_.cfg_.log_retention_policy();
    tui_.append_line(P_STATUS, "logs retention: " + std::to_string(policy.days) + " days");
    tui_.append_line(P_STATUS,
                     "logs cap: " + std::to_string(policy.max_bytes / (1024ull * 1024ull)) + " MB");
}

void SlashDispatcher::cmd_get_provider() {
    tui_.append_line(P_STATUS,
                     "provider: " + tui_.cfg_.provider_name + " (" + tui_.cfg_.api_base + ")");
    // The wire protocol is not visible anywhere else, and a provider that
    // resolves to the wrong one looks like "caching is broken": the openai
    // dialect sends no breakpoint at all.
    const std::string flavor = tui_.cfg_.flavor.empty() ? "openai" : tui_.cfg_.flavor;
    tui_.append_line(P_STATUS, "flavor: " + flavor + "  (prompt cache " +
                                   tui_.cfg_.prompt_cache_ttl + ", /set provider cache 5m|1h|off)");
    // The last request's counters, not the session's lifetime sums: one hit
    // ever must not read as "reading from cache" forever, and a resumed session
    // must not inherit the reads of the process that wrote the session file.
    const agent::Stats& last = tui_.win().stats;
    const long prefix = last.valid ? last.prompt_tokens : -1;
    const long read = last.valid ? last.cache_read_tokens : -1;
    const long write = last.valid ? last.cache_write_tokens : -1;
    tui_.append_line(P_STATUS, tui::prompt_cache_note(tui_.cfg_.model, tui_.cfg_.prompt_cache_ttl,
                                                      prefix, read, write));
    if (!tui_.win().stats.cache_miss_reason.empty())
        tui_.append_line(P_STATUS, "last cache miss: " + tui_.win().stats.cache_miss_reason +
                                       " (the provider named the tier that changed)");
}

void SlashDispatcher::cmd_get_policy(const std::string& arg) {
    if (arg.empty()) {
        tui_.append_line(P_STATUS, "policy mode: " + mode_name(tui_.cfg_.mode));
        tui_.append_line(P_STATUS, "policy timeout: " + std::to_string(tui_.policy_timeout_) + "s");
        auto* ag = tui_.win().agent.get();
        if (ag) {
            for (const auto& r : ag->policy().rules()) {
                if (r.level == agent::PolicyLevel::Ask)
                    continue;
                tui_.append_line(P_STATUS, "  " + agent::scope_display(r) + " \u2192 " +
                                               agent::policy_level_name(r.level) + " (used " +
                                               std::to_string(r.count) + "x)");
            }
        }
        return;
    }
    show_policy_rule(arg);
}

// The completion feed shows dotted names ("bash.rm", "outside./etc"); the
// policy store keys on scope ids ("bash:rm", "outside:/etc"). Translate a
// user-facing name into its scope id, mapping the FIRST '.' after the tool
// back to ':'; everything after it stays literal.
std::string scope_from_display(const std::string& name) {
    std::size_t dot = name.find('.');
    if (dot == std::string::npos)
        return name;
    std::string scope = name;
    scope[dot] = ':';
    return scope;
}

void SlashDispatcher::show_policy_rule(const std::string& name) {
    if (auto* ag = tui_.win().agent.get()) {
        const auto* r = ag->policy().find(scope_from_display(name));
        if (r) {
            tui_.append_line(P_STATUS, "rule " + name + ": " + agent::policy_level_name(r->level) +
                                           " (last: " + agent::policy_level_name(r->last_choice) +
                                           ", used " + std::to_string(r->count) + "x)");
        } else {
            tui_.append_line(P_STATUS, "rule " + name + ": ask (no stored rule)");
        }
    }
}

void SlashDispatcher::cmd_get_policy_rule(const std::string& arg) {
    if (arg.empty()) {
        auto* ag = tui_.win().agent.get();
        if (!ag)
            return;
        bool any = false;
        for (const auto& r : ag->policy().rules()) {
            if (r.level == agent::PolicyLevel::Ask)
                continue;
            any = true;
            std::string line =
                "  " + agent::scope_display(r) + " \u2192 " + agent::policy_level_name(r.level);
            if (r.count > 0)
                line += " (used " + std::to_string(r.count) + "x)";
            tui_.append_line(P_STATUS, line);
        }
        if (!any)
            tui_.append_line(P_STATUS, "no stored rules \u2014 everything asks for approval");
        return;
    }
    show_policy_rule(arg);
}

void SlashDispatcher::apply_policy_rule(const std::string& name, const std::string& lvl) {
    if (lvl.empty()) {
        show_policy_rule(name);
        return;
    }
    std::string scope = scope_from_display(name);
    agent::PolicyLevel pl = agent::policy_level_from_name(lvl);
    if (pl == agent::PolicyLevel::Ask) {
        if (tui_.win().agent)
            tui_.win().agent->policy().revoke(scope);
        tui_.append_line(P_STATUS, "policy rule revoked for " + name);
    } else if (pl == agent::PolicyLevel::AlwaysAllow || pl == agent::PolicyLevel::AlwaysDeny) {
        if (tui_.win().agent)
            tui_.win().agent->policy().set_rule(scope, pl);
        tui_.append_line(P_STATUS, "policy rule " + lvl + " for " + name);
    } else {
        tui_.append_line(P_STATUS, "invalid level: " + lvl + " (use allow, deny, or ask)");
        return;
    }
    if (tui_.win().agent) {
        std::string policy_path = agent::Workspace::policy_path();
        tui_.win().agent->policy().save(policy_path);
    }
    refresh_policy_feed();
    tui_.draw();
}

void SlashDispatcher::cmd_set_policy_rule(const std::string& arg) {
    if (arg.empty()) {
        tui_.append_line(P_STATUS, "usage: /set policy rule <tool> <allow|deny|ask>");
        return;
    }
    size_t sp = arg.find(' ');
    std::string name = (sp == std::string::npos) ? arg : arg.substr(0, sp);
    std::string lvl = (sp == std::string::npos) ? "" : arg.substr(sp + 1);
    apply_policy_rule(name, lvl);
}

void SlashDispatcher::refresh_provider_feed() {
    if (tui_.feed_manager_)
        tui_.feed_manager_->refresh_provider_feed();
}

void SlashDispatcher::refresh_policy_feed() {
    if (tui_.feed_manager_)
        tui_.feed_manager_->refresh_policy_feed();
}

void SlashDispatcher::cmd_get_policy_mode() {
    tui_.append_line(P_STATUS, "policy mode: " + mode_name(tui_.cfg_.mode));
}

void SlashDispatcher::cmd_get_policy_approval() {
    tui_.append_line(P_STATUS,
                     "policy approval: " + std::string(tui_.cfg_.policy_approval ? "on" : "off"));
}

void SlashDispatcher::cmd_get_policy_timeout() {
    tui_.append_line(P_STATUS, "policy timeout: " + std::to_string(tui_.policy_timeout_) + "s");
}

void SlashDispatcher::cmd_get_display() {
    tui_.append_line(P_STATUS, "markdown: " + std::string(tui_.win().markdown_on ? "on" : "off"));
    tui_.append_line(P_STATUS, "theme: " + tui_.cfg_.ui_theme + "  glyphs: " + tui_.cfg_.ui_glyphs +
                                   "  motion: " + tui_.cfg_.ui_motion);
}

void SlashDispatcher::cmd_set_display(const std::string& key, const std::string& v) {
    if (key == "theme") {
        ThemeKind kind;
        std::string normalized = v == "high_contrast" ? "high-contrast" : v;
        if (!parse_theme_kind(normalized, kind)) {
            tui_.append_line(P_STATUS,
                             "usage: /set display theme amber|modern|high-contrast|monochrome");
            return;
        }
        tui_.cfg_.ui_theme = normalized;
        tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        tui_.apply_display_settings();
        tui_.append_line(P_STATUS, std::string("theme: ") + theme_kind_name(kind));
    } else if (key == "glyphs") {
        if (v != "auto" && v != "unicode" && v != "ascii") {
            tui_.append_line(P_STATUS, "usage: /set display glyphs auto|unicode|ascii");
            return;
        }
        tui_.cfg_.ui_glyphs = v;
        tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        tui_.apply_display_settings();
        tui_.append_line(P_STATUS, "glyphs: " + v);
    } else if (key == "motion") {
        if (v != "full" && v != "reduced") {
            tui_.append_line(P_STATUS, "usage: /set display motion full|reduced");
            return;
        }
        tui_.cfg_.ui_motion = v;
        tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        tui_.apply_display_settings();
        tui_.append_line(P_STATUS, "motion: " + v);
    }
    tui_.draw();
}

void SlashDispatcher::cmd_get_think() {
    tui_.append_line(P_STATUS, "thinking: " + tui_.cfg_.thinking);
}

void SlashDispatcher::cmd_get_detection(const std::string& sub) {
    if (sub.empty() || sub == "loop")
        tui_.append_line(P_STATUS,
                         "detection loop: " + std::string(tui_.cfg_.detection_loop ? "on" : "off"));
    if (sub.empty() || sub == "duplicate")
        tui_.append_line(P_STATUS, "detection duplicate: " +
                                       std::string(tui_.cfg_.detection_duplicate ? "on" : "off"));
}

void SlashDispatcher::cmd_get_compression() {
    auto cc = agent::load_compression_config(tui_.cfg_);
    double t = compression_threshold_effective();
    tui_.append_line(P_STATUS, "compression threshold: " + std::to_string(t));
    tui_.append_line(P_STATUS, "compression min_turns: " + std::to_string(cc.min_turns));
    tui_.append_line(P_STATUS, "compression target_pct: " + std::to_string(cc.target_pct));
    tui_.append_line(P_STATUS,
                     "compression keep_last_prompts: " + std::to_string(cc.keep_last_prompts));
}

namespace {

std::vector<std::string> skill_sources_lines() {
    const agent::SkillSources sources = agent::skill_sources(false);
    return {"index       " + sources.index_base +
                (sources.index_authenticated ? " (v1 via " + sources.token_env + ")"
                                             : " (unauthenticated search)"),
            "github api  " + sources.github_api, "github raw  " + sources.github_raw,
            "cache       " + sources.cache_dir + " (" + sources.cache_summary + ")"};
}

// "/skills install <target> [--global]" -> target + scope.
struct InstallArg {
    std::string target;
    bool global = false;
};

InstallArg split_install_arg(const std::string& arg) {
    InstallArg out;
    out.target = arg;
    const std::string flag = " --global";
    if (out.target.size() > flag.size() &&
        out.target.compare(out.target.size() - flag.size(), flag.size(), flag) == 0) {
        out.global = true;
        out.target.resize(out.target.size() - flag.size());
    }
    while (!out.target.empty() && out.target.back() == ' ')
        out.target.pop_back();
    return out;
}

// The explorer's verbs, wired as one unit so the dispatcher keeps a single
// method for the whole skills domain.
void wire_skills_explorer_verbs(
    tui::ActionRegistry& registry, const std::function<void(tui::SkillsExplorerOptions)>& run,
    const std::function<tui::SkillsExplorerOptions(const std::string&)>& options,
    const std::function<bool()>& ready) {
    for (const char* action : {"core.skills", "core.skills.browse"})
        registry.register_action(action, [run, options](const std::string& a) { run(options(a)); });
    registry.register_action("core.skills.search", [run, options, ready](const std::string& a) {
        if (!ready())
            return;
        tui::SkillsExplorerOptions opts = options("");
        opts.initial_query = a;
        run(std::move(opts));
    });
    registry.register_action("core.skills.install", [run, options, ready](const std::string& a) {
        if (!ready())
            return;
        const InstallArg parsed = split_install_arg(a);
        tui::SkillsExplorerOptions opts = options("");
        opts.install_id = parsed.target;
        opts.install_global = parsed.global;
        run(std::move(opts));
    });
    registry.register_action("core.skills.update",
                             [run, options](const std::string&) { run(options("installed")); });
    registry.register_action("core.skills.remove", [run, options, ready](const std::string& a) {
        if (!ready())
            return;
        tui::SkillsExplorerOptions opts = options("installed");
        opts.initial_filter = a;
        run(std::move(opts));
    });
}

// The readout verbs share the /set skills listing instead of duplicating it.
void wire_skills_readouts(tui::ActionRegistry& registry,
                          const std::function<std::vector<std::string>()>& list,
                          const std::function<void(const std::string&)>& append,
                          const std::function<void(const std::string&)>& show,
                          const std::function<void()>& sources) {
    registry.register_action("core.skills.list", [list, append](const std::string&) {
        for (const auto& line : list())
            append(line);
    });
    registry.register_action("core.skills.show", [show](const std::string& a) { show(a); });
    registry.register_action("core.skills.sources", [sources](const std::string&) { sources(); });
}

const char* kSkillsUsage = "usage: /set skills interop on|off | refresh | show "
                           "| create <name> [--global] | delete <name> [--global] | export <name> "
                           "| install <path|url> | uninstall <name> | enable|disable|block <name>";

// Split "/set skills <sub> <args...>", trimming both sides of each.
void split_skills_rest(const std::string& rest, std::string& sub, std::string& args) {
    auto trim = [](const std::string& s) {
        const size_t b = s.find_first_not_of(" \t");
        const size_t e = s.find_last_not_of(" \t");
        return (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
    };
    const size_t sp = rest.find(' ');
    sub = trim(rest.substr(0, sp));
    args = (sp == std::string::npos) ? "" : trim(rest.substr(sp + 1));
}

std::string skills_export_line(agent::SkillCatalog& catalog, const std::string& args) {
    if (args.empty())
        return "usage: /set skills export <name>";
    const std::string err = agent::skill_export(catalog, args);
    return err.empty() ? "exported '" + args + "' to global authored skills" : err;
}

std::string skills_override_line(agent::SkillCatalog& catalog, const std::string& args,
                                 const std::string& sub) {
    if (args.empty())
        return "usage: /set skills " + sub + " <name>";
    const std::string err = agent::skill_set_override(catalog, args, sub);
    return err.empty() ? "skill '" + args + "' " + sub + "d" : err;
}

} // namespace

std::map<std::string, agent::LedgerEntry> skill_ledger_entries(const agent::SkillScanPaths& paths) {
    std::map<std::string, agent::LedgerEntry> entries;
    for (const auto& root : {paths.project, paths.global}) {
        agent::SkillLedger ledger = agent::SkillLedger::for_root(root);
        ledger.load();
        for (const auto& [name, entry] : ledger.entries())
            entries.emplace(name, entry);
    }
    return entries;
}

std::string skill_budget_text(const agent::SkillCatalog& catalog) {
    const auto discovery = catalog.discovery_block();
    std::size_t chars = 0;
    for (const auto& line : discovery)
        chars += line.size();
    return std::to_string(discovery.size()) + " lines · ~" + std::to_string(chars / 4) +
           " tok/turn";
}

std::vector<tui::SkillRow>
installed_skill_rows(const agent::SkillCatalog& catalog,
                     const std::map<std::string, agent::LedgerEntry>& ledger) {
    std::vector<tui::SkillRow> rows;
    std::set<std::string> seen;
    for (const auto& entry : catalog.entries()) {
        tui::SkillRow row;
        row.ref.id = entry.path.empty() ? entry.name : entry.path;
        row.ref.name = entry.name;
        row.ref.source = agent::skill_scope_name(entry.scope);
        row.description = entry.meta.description;
        row.state = entry.state;
        row.installed = true;
        row.unmanaged = ledger.count(entry.name) == 0;
        seen.insert(entry.name);
        rows.push_back(std::move(row));
    }
    // The ledger is the acquisition record: a package installed moments ago
    // belongs on the shelf even if this window's catalog snapshot has not
    // rescanned yet. It is also the only source for the install path, which is
    // what remove and update need.
    const agent::SkillScanPaths paths = agent::default_scan_paths();
    for (const auto& [root, scope] :
         {std::pair{paths.project, "project"}, std::pair{paths.global, "global"}}) {
        agent::SkillLedger installed = agent::SkillLedger::for_root(root);
        installed.load();
        for (const auto& [name, entry] : installed.entries()) {
            if (seen.count(name) != 0)
                continue;
            tui::SkillRow row;
            row.ref.id = root;
            row.ref.id += "/";
            row.ref.id += name;
            row.ref.name = name;
            row.ref.source = scope;
            row.state = entry.enabled ? "enabled" : "disabled";
            row.installed = true;
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

// Acquisition settings (spec §7) and their one-session environment
// overrides, applied to the explorer's options.
void apply_skill_source_options(const agent::Config& cfg, tui::SkillsExplorerOptions& opts) {
    // Acquisition settings (spec §7), with the environment as a one-session
    // override. The two token names are configurable; an empty value keeps the
    // default variable.
    opts.review_required = cfg.skills_review_required;
    opts.audit_required = cfg.skills_audit_required;
    opts.install_global = cfg.skills_install_scope == "global";
    if (cfg.skills_index == "none")
        opts.index_disabled = true;
    else if (cfg.skills_index != "skills.sh")
        opts.index_base = cfg.skills_index;
    if (const char* token = std::getenv(cfg.skills_index_token_env.c_str()))
        opts.token = token;
    else if (const char* fallback = std::getenv("SKILLS_SH_TOKEN"))
        opts.token = fallback;
    if (const char* token = std::getenv(cfg.skills_github_token_env.c_str()))
        opts.github_token = token;
    if (const char* base = std::getenv("AMBER_SKILLS_INDEX_URL")) {
        opts.index_base = base;
        opts.index_disabled = false;
    }
    if (const char* api = std::getenv("AMBER_GITHUB_API_URL"))
        opts.github_api_base = api;
    if (const char* raw = std::getenv("AMBER_GITHUB_RAW_URL"))
        opts.github_raw_base = raw;
}

// The bundled shelf tables, resolved through the same data-path rules as every
// other data file. A missing or invalid table leaves the shelf empty; the
// loader records the reason and the explorer simply has nothing to show.
void load_skill_shelves(tui::SkillsExplorerOptions& opts) {
    std::string error;
    const std::string signals = agent::resolve_data_path("data/project-signals.json", nullptr);
    if (!signals.empty())
        opts.project_signals = agent::load_project_signals(signals, error);
    const std::string collections =
        agent::resolve_data_path("data/skill-collections.json", nullptr);
    if (!collections.empty())
        opts.collections = agent::load_collections(collections, error);
    const std::string owners = agent::resolve_data_path("data/skill-owners.json", nullptr);
    if (owners.empty())
        return;
    for (const auto& owner : agent::load_curated_owners(owners, error))
        opts.owners.push_back(owner.name);
}

void Tui::configure_skills_explorer(tui::SkillsExplorerOptions& opts, const std::string& arg) {
    opts.rows = render_engine_->height();
    opts.cols = render_engine_->width();
    const agent::SkillScanPaths paths = agent::default_scan_paths();
    opts.repo_root = agent::Workspace::project_root();
    opts.project_root = paths.project;
    opts.global_root = paths.global;
    opts.cache_root = agent::skills_index_cache_dir();
    opts.ui_state_path = agent::Workspace::state_dir() + "/skills-ui.json";
    // Shelf data. A missing or invalid file is reported once, here, and the
    // shelf simply has nothing to show.
    load_skill_shelves(opts);
    apply_skill_source_options(cfg_, opts);
    if (arg == "installed")
        opts.initial_tab = tui::SkillTab::Installed;
    const auto ledger = skill_ledger_entries(paths);
    opts.ledger = [ledger](const std::string& name) -> std::optional<agent::LedgerEntry> {
        const auto it = ledger.find(name);
        return it == ledger.end() ? std::nullopt : std::optional<agent::LedgerEntry>(it->second);
    };
    opts.set_state = [this](const std::string& name, const std::string& state) {
        return win().agent->skills().apply_override(name, state);
    };
    opts.is_active = [this](const std::string& name) {
        const auto active = win().agent->activated_skills();
        return std::any_of(
            active.begin(), active.end(),
            [&name](const agent::ActivatedSkill& skill) { return skill.name == name; });
    };
    opts.budget = skill_budget_text(win().agent->skills());
    opts.body_budget_tokens =
        cfg_.skills_body_budget_tokens > 0 ? cfg_.skills_body_budget_tokens : 5000;
    opts.installed = [this, ledger] { return installed_skill_rows(win().agent->skills(), ledger); };
}

void Tui::open_skills_explorer(const std::string& arg) {
    if (!win().agent) {
        append_line(P_STATUS, "no agent in this window");
        return;
    }
    // Reflect what is on disk now: a skill installed from this explorer (or by
    // a pack/CLI in the same session) must appear on the Installed shelf
    // without a restart.
    win().agent->skills().refresh();
    tui::SkillsExplorerOptions opts;
    configure_skills_explorer(opts, arg);
    tui::run_skills_explorer(opts,
                             [this](const std::string& line) { append_line(P_STATUS, line); });
    redraw_after_modal();
}

void SlashDispatcher::cmd_skills_set(const std::string& rest) {
    std::string sub;
    std::string args;
    split_skills_rest(rest, sub, args);
    // Acquisition settings are host-level: they apply before a window exists
    // and do not depend on the catalog.
    if (sub == "review" || sub == "audit" || sub == "scope" || sub == "index" ||
        sub == "update-review" || sub == "update-check") {
        std::string message;
        if (!agent::apply_skill_acquisition_setting(tui_.cfg_, sub, args, message)) {
            tui_.append_line(P_STATUS, message);
        } else {
            tui_.append_line(P_STATUS, message);
            if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
                tui_.append_line(P_STATUS, "warning: could not save " +
                                               tui_.session_controller_->settings_path());
        }
        tui_.draw();
        return;
    }
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        tui_.draw();
        return;
    }
    agent::SkillCatalog& catalog = tui_.win().agent->skills();

    // Namespace fallback: export / enable / disable / block + usage.
    if (sub == "export")
        tui_.append_line(P_STATUS, skills_export_line(catalog, args));
    else if (sub == "enable" || sub == "disable" || sub == "block")
        tui_.append_line(P_STATUS, skills_override_line(catalog, args, sub));
    else
        tui_.append_line(P_STATUS, kSkillsUsage);
    tui_.draw();
}

void SlashDispatcher::cmd_skills_interop(const std::string& val) {
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    if (val != "on" && val != "off") {
        tui_.append_line(P_STATUS, "usage: /set skills interop on|off");
        return;
    }
    agent::SkillCatalog& catalog = tui_.win().agent->skills();
    tui_.cfg_.skills_interop = (val == "on");
    catalog.set_interop_enabled(val == "on");
    catalog.refresh();
    tui_.append_line(P_STATUS, "skills interop: " + val +
                                   " \u2014 .claude/skills and "
                                   ".codex/skills " +
                                   (val == "on" ? "scanned" : "ignored"));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::cmd_skills_refresh() {
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    tui_.win().agent->skills().refresh();
    tui_.append_line(P_STATUS, "skills refreshed");
    tui_.draw();
}

void SlashDispatcher::cmd_skills_create(const std::string& args) {
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    auto trim = [](const std::string& s) {
        size_t b = s.find_first_not_of(" \t");
        size_t e = s.find_last_not_of(" \t");
        return (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
    };
    std::string name = trim(args);
    std::string scope = "project";
    if (name.rfind("--global", 0) == 0) {
        scope = "global";
        name.clear();
    } else if (name.find(" --global") != std::string::npos) {
        scope = "global";
        name = trim(name.substr(0, name.find(" --global")));
    }
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /set skills create <name> [--global]");
        return;
    }
    std::string err = agent::skill_create(tui_.win().agent->skills(), name, name,
                                          "## " + name + "\n\n(instructions)", scope);
    tui_.append_line(P_STATUS,
                     err.empty() ? ("skill '" + name + "' created (" + scope + ")") : err);
    tui_.draw();
}

void SlashDispatcher::cmd_skills_delete(const std::string& args) {
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        return;
    }
    auto trim = [](const std::string& s) {
        size_t b = s.find_first_not_of(" \t");
        size_t e = s.find_last_not_of(" \t");
        return (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
    };
    std::string name = trim(args);
    std::string scope = "project";
    if (name.find(" --global") != std::string::npos) {
        scope = "global";
        name = trim(name.substr(0, name.find(" --global")));
    }
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /set skills delete <name> [--global]");
        return;
    }
    std::string err = agent::skill_delete(tui_.win().agent->skills(), name, scope);
    tui_.append_line(P_STATUS,
                     err.empty() ? ("skill '" + name + "' deleted (" + scope + ")") : err);
    tui_.draw();
}

void SlashDispatcher::cmd_skills_install(const std::string& source) {
    if (source.empty()) {
        tui_.append_line(P_STATUS, "usage: /set skills install <path|url>");
        return;
    }
    std::string global = agent::default_scan_paths().global;
    std::string err = agent::install_skill_pack(source, global);
    if (!err.empty()) {
        tui_.append_line(P_STATUS, "install failed: " + err);
        return;
    }
    if (tui_.win().agent)
        tui_.win().agent->skills().refresh();
    tui_.append_line(P_STATUS, "skill installed to " + global);
    tui_.draw();
}

void SlashDispatcher::cmd_skills_uninstall(const std::string& name) {
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /set skills uninstall <name>");
        return;
    }
    std::string global = agent::default_scan_paths().global;
    std::string err = agent::uninstall_skill(name, global);
    if (!err.empty()) {
        tui_.append_line(P_STATUS, "uninstall failed: " + err);
        return;
    }
    if (tui_.win().agent)
        tui_.win().agent->skills().refresh();
    tui_.append_line(P_STATUS, "skill removed: " + name);
    tui_.draw();
}

void SlashDispatcher::cmd_skills_get(const std::string& sub) {
    std::string name = sub;
    if (!name.empty() && name[0] == ' ')
        name = name.substr(1);
    if (name == "settings") {
        for (const auto& line : agent::skill_acquisition_settings_lines(tui_.cfg_))
            tui_.append_line(P_STATUS, line);
        tui_.draw();
        return;
    }
    if (!tui_.win().agent) {
        tui_.append_line(P_STATUS, "no agent in this window");
        tui_.draw();
        return;
    }
    auto lines = agent::skill_show_lines(tui_.win().agent->skills());
    bool any = false;
    for (const auto& l : lines) {
        if (!name.empty() && l.find(name) == std::string::npos)
            continue;
        any = true;
        tui_.append_line(P_STATUS, l);
    }
    if (!any)
        tui_.append_line(P_STATUS,
                         name.empty() ? "(no skills)" : "no skill matching '" + name + "'");
    tui_.draw();
}

namespace {

// The registered ids, for usage pages and settings listings: derived from the
// runtime, never a hardcoded list.
std::string plugin_ids(const agent::PluginRuntime& runtime) {
    std::string ids;
    for (const auto& p : runtime.list()) {
        if (!ids.empty())
            ids += ' ';
        ids += p.id;
    }
    return ids.empty() ? std::string("(none registered)") : ids;
}

} // namespace

void SlashDispatcher::cmd_plugin_state_usage(const std::string& verb) {
    tui_.append_line(P_STATUS, "usage: /set plugin " + verb +
                                   " <id>  [plugins: " + plugin_ids(tui_.plugin_runtime_) + "]");
}

// Plugin settings are a typed host surface, not a command root. Bundled
// plugins register a SettingsCapability; external plugins keep their manifest
// store until they adopt it.
namespace {

bool print_runtime_settings(const agent::SettingsRegistry& settings, const std::string& id,
                            const std::string& key,
                            const std::function<void(const std::string&)>& out) {
    bool any = false;
    bool key_found = false;
    std::string values;
    std::string selected;
    for (const auto& entry : settings.all()) {
        if (entry.owner != id)
            continue;
        any = true;
        if (key.empty())
            values += entry.spec.key + "=" + settings.get(id, entry.spec.key) + " ";
        else if (entry.spec.key == key) {
            key_found = true;
            selected = settings.get(id, key);
        }
    }
    if (!any)
        return false;
    if (key.empty())
        out("settings " + id + ": " + (values.empty() ? "(none)" : values));
    else if (!key_found)
        out("unknown setting: " + id + " " + key);
    else
        out(id + " " + key + " = " + selected);
    return true;
}

bool print_external_settings(const agent::PluginManager& plugins, const std::string& id,
                             const std::string& key,
                             const std::function<void(const std::string&)>& out) {
    const agent::PluginInfo* plugin = plugins.find(id);
    if (!plugin)
        return false;
    if (key.empty()) {
        std::string values;
        for (auto it = plugin->settings.begin(); it != plugin->settings.end(); ++it)
            values += it.key() + "=" + it.value().dump() + " ";
        out("settings " + id + ": " + (values.empty() ? "(none)" : values));
    } else {
        out(id + " " + key + " = " + plugins.get_setting(id, key));
    }
    return true;
}

} // namespace

void SlashDispatcher::cmd_plugin_settings_get(const std::string& args) {
    const std::size_t sp = args.find(' ');
    const std::string id = (sp == std::string::npos) ? args : args.substr(0, sp);
    if (id.empty()) {
        tui_.append_line(P_STATUS, "usage: /get plugin settings <id> [key]  [plugins: " +
                                       plugin_ids(tui_.plugin_runtime_) + "]");
        return;
    }
    const std::string key = (sp == std::string::npos) ? "" : args.substr(sp + 1);
    const auto out = [this](const std::string& line) { tui_.append_line(P_STATUS, line); };
    if (print_runtime_settings(tui_.plugin_runtime_.settings(), id, key, out))
        return;
    if (print_external_settings(tui_.plugins_, id, key, out))
        return;
    tui_.append_line(P_STATUS, "unknown plugin: " + id);
}

void SlashDispatcher::cmd_plugin_settings_set(const std::string& args) {
    std::size_t sp = args.find(' ');
    if (sp == std::string::npos) {
        tui_.append_line(P_STATUS, "usage: /set plugin settings <id> <key> <value>");
        return;
    }
    const std::string id = args.substr(0, sp);
    std::string rest = args.substr(sp + 1);
    std::size_t sp2 = rest.find(' ');
    std::string key;
    std::string value;
    if (sp2 == std::string::npos) {
        const std::size_t eq = rest.find('=');
        if (eq == std::string::npos) {
            tui_.append_line(P_STATUS, "usage: /set plugin settings <id> <key> <value>");
            return;
        }
        key = rest.substr(0, eq);
        value = rest.substr(eq + 1);
    } else {
        key = rest.substr(0, sp2);
        value = rest.substr(sp2 + 1);
    }
    if (tui_.plugin_runtime_.settings().set(id, key, value)) {
        tui_.append_line(P_STATUS, "set " + id + " " + key + " = " + value);
        return;
    }
    if (tui_.plugins_.set_setting(id, key, value))
        tui_.append_line(P_STATUS, "set " + id + " " + key + " = " + value);
    else
        tui_.append_line(P_STATUS, "unknown plugin or setting: " + id + " " + key);
}

// Installing stages the archive and leaves the plugin off: activation is a
// separate, deliberate step.
void SlashDispatcher::cmd_plugin_install(const std::string& source) {
    if (source.empty()) {
        tui_.append_line(P_STATUS, "usage: /set plugin install <path|url>");
        return;
    }
    tui_.append_line(P_STATUS, "installing " + source + " ...");
    std::string err = tui_.plugins_.install(source);
    if (!err.empty()) {
        tui_.append_line(P_STATUS, "install failed: " + err);
        return;
    }
    tui_.plugins_.discover();
    // Hand the staged plugin to the runtime so it appears in the registry and
    // the feed right away; registration is idempotent per id.
    tui_.plugin_runtime_.add_external(tui_.plugins_);
    refresh_completions();
    tui_.append_line(P_STATUS, "installed \u2014 '/set plugin on <id>' activates it");
}

void SlashDispatcher::cmd_plugin_uninstall(const std::string& id) {
    if (id.empty()) {
        tui_.append_line(P_STATUS, "usage: /set plugin uninstall <id>");
        return;
    }
    // Stop a live plugin before its files go away; the registry entry itself
    // is dropped on the next start.
    const bool registered = tui_.plugin_runtime_.has(id);
    if (registered)
        tui_.plugin_runtime_.set_state(id, false);
    std::string err = tui_.plugins_.uninstall(id);
    if (!err.empty()) {
        tui_.append_line(P_STATUS, "uninstall failed: " + err);
        return;
    }
    tui_.plugins_.discover();
    // Drop the runtime row now too: a registry entry that outlives the files is
    // a ghost that cannot be enabled and reports a stale version.
    if (registered)
        tui_.plugin_runtime_.remove_external(id);
    refresh_completions();
    tui_.append_line(P_STATUS, "uninstalled: " + id);
}

const std::vector<palette::Command>& SlashDispatcher::commands() {
    if (commands_.empty())
        build_commands();
    return commands_;
}

void SlashDispatcher::build_commands() {
    commands_.clear();
    // Display-only command list, generated from the JSON tree — the tree
    // is the single source of truth; nothing here is hardcoded.
    for (const auto& name : tui_.settings_.complete("")) {
        palette::Command c;
        c.name = name;
        c.help = tui_.settings_.help_for(name);
        c.aliases = tui_.settings_.aliases_for(name);
        c.short_name = tui_.settings_.short_for(name);
        const auto kids = tui_.settings_.children_of(name);
        if (!kids.empty()) {
            std::string args;
            for (size_t i = 0; i < kids.size(); ++i) {
                if (i > 0)
                    args += '|';
                args += kids[i];
            }
            if (args.size() > 40)
                args = "option";
            c.args = "<" + args + ">";
        }
        commands_.push_back(std::move(c));
    }
    register_builtin_actions();
}

void SlashDispatcher::register_action(const std::string& action,
                                      std::function<void(const std::string&)> fn) {
    action_registry_.register_action(action, std::move(fn));
}

bool SlashDispatcher::run_action(const std::string& action, const std::string& arg) {
    return action_registry_.dispatch(action, arg);
}

bool SlashDispatcher::dispatch_key_action(const std::string& action, const std::string& arg,
                                          int key, CommandLine& cl, const InputState& state) {
    active_input_ = ActiveInput{&cl, key, state};
    const bool handled = run_action(action, arg);
    active_input_ = ActiveInput{};
    return handled;
}

void SlashDispatcher::register_builtin_actions() {
    register_core_actions();
    checkpoints_.register_actions(*this);
    profile_surface_.register_actions(*this);
    register_provider_actions();
    register_os_actions();
    register_config_set_actions();
    register_config_get_actions();
    register_actions(*this);
    register_tab_actions();
    register_mode_actions();
    register_view_actions();
    register_input_actions();
}

void SlashDispatcher::register_tab_actions() {
    auto cycle = [this](int delta) {
        const auto& all = tui_.window_manager_->all();
        if (all.empty())
            return;
        const std::size_t n = all.size();
        std::size_t idx = tui_.window_manager_->active();
        for (std::size_t step = 0; step < n; ++step) {
            idx = (idx + n + (delta < 0 ? n - 1 : 1)) % n;
            if (all[idx] && all[idx]->kind == Window::Kind::Chat) {
                tui_.switch_to(idx);
                return;
            }
        }
    };
    register_action("ui.tab.next", [cycle](const std::string&) { cycle(1); });
    register_action("ui.tab.prev", [cycle](const std::string&) { cycle(-1); });
}

void SlashDispatcher::register_mode_actions() {
    register_action("ui.mode.cycle", [this](const std::string&) {
        const auto& w = tui_.win();
        const auto acfg = w.agent ? w.agent->config_snapshot() : nullptr;
        const auto current = acfg ? acfg->mode : tui_.cfg_.mode;
        apply_policy_mode(mode_name(agent::next_mode(current)));
    });
}

void SlashDispatcher::register_view_actions() {
    register_action("ui.view.reasoning", [this](const std::string&) {
        auto& engine = *tui_.render_engine_;
        engine.set_show_reasoning(!engine.show_reasoning());
        tui_.append_line(P_STATUS,
                         engine.show_reasoning() ? "reasoning: shown" : "reasoning: hidden");
        engine.draw();
    });
    register_action("ui.mouse.toggle", [this](const std::string&) {
        tui_.toggle_mouse();
        tui_.render_engine_->draw();
    });
    register_action("ui.scroll.toggle", [this](const std::string&) {
        auto& engine = *tui_.render_engine_;
        engine.set_scroll_mode(!engine.scroll_mode());
        tui_.append_line(P_STATUS, engine.scroll_mode()
                                       ? "scroll mode — arrows/PgUp/PgDn navigate window"
                                       : "scroll mode: off");
        engine.draw();
    });
}

void SlashDispatcher::register_input_actions() {
    register_action("ui.input.delete_word", [this](const std::string&) {
        if (!active_input_.cl)
            return;
        active_input_.cl->on_ctrl_w();
        tui_.draw_input(active_input_.cl->text(), active_input_.cl->cursor(),
                        active_input_.cl->shadow());
    });
    register_action("ui.escape", [this](const std::string& arg) {
        if (!active_input_.cl)
            return;
        if (arg == "drawer") {
            active_input_.cl->on_escape();
            tui_.draw();
        } else if (arg == "busy") {
            tui_.cancel_active_run(active_input_.key, *active_input_.cl);
        } else {
            run_action("ui.scroll.toggle", "");
        }
    });
    register_action("ui.cancel_or_quit", [this](const std::string&) {
        if (active_input_.cl)
            tui_.handle_ctrl_c(active_input_.key, *active_input_.cl);
    });
    register_queue_actions();
}

void SlashDispatcher::register_queue_actions() {
    register_action("ui.queue.recall", [this](const std::string&) {
        auto queued = tui_.runs_.pop_back_pending(tui_.win().id);
        if (!queued) {
            tui_.append_line(P_STATUS, "no queued prompts");
            tui_.draw();
            return;
        }
        if (active_input_.cl) {
            const bool replaced = !active_input_.cl->text().empty();
            active_input_.cl->set_text(*queued);
            tui_.append_line(P_STATUS, std::string(replaced ? "replaced the draft with " : "") +
                                           "recalled queued prompt: > " + *queued);
            tui_.draw();
            tui_.draw_input(active_input_.cl->text(), active_input_.cl->cursor(),
                            active_input_.cl->shadow());
        }
    });
    register_action("ui.queue.clear", [this](const std::string&) {
        const size_t queued = tui_.runs_.pending_count(tui_.win().id);
        if (queued == 0) {
            tui_.append_line(P_STATUS, "no queued prompts");
            tui_.draw();
            return;
        }
        tui::ConfirmPanel confirm("Queued prompts",
                                  "Discard " + std::to_string(queued) +
                                      " queued prompt(s)? This cannot be undone.");
        if (!confirm.run())
            return;
        tui_.runs_.clear_pending(tui_.win().id);
        tui_.append_line(P_STATUS, "discarded " + std::to_string(queued) + " queued prompt(s)");
        tui_.draw();
    });
}

// /window*: screen lifecycle and resource attachment.
void SlashDispatcher::register_window_actions() {
    register_action("core.window.close", [this](const std::string&) { tui_.close_window(); });
    register_action("core.window.new", [this](const std::string& a) { cmd_window_new(false, a); });
    register_action("core.window.new.noworkdir",
                    [this](const std::string& a) { cmd_window_new(true, a); });
    register_action("core.window.list", [this](const std::string&) { cmd_window_list(); });
    register_action("core.window.rename", [this](const std::string& a) { cmd_window_rename(a); });
    register_action("core.window.set", [this](const std::string& a) { cmd_window_set(a); });
    register_action("core.window.attach", [this](const std::string& a) {
        const std::size_t sp = a.find(' ');
        if (sp == std::string::npos) {
            tui_.append_line(P_STATUS, "usage: /window attach <task|job|agent|watch> <id>");
            return;
        }
        open_resource(a.substr(0, sp), a.substr(sp + 1));
    });
    register_action("core.window.detach", [this](const std::string&) {
        if (tui_.win().kind != Window::Kind::Resource) {
            tui_.append_line(P_STATUS, "detach: active window is not a resource viewer");
            return;
        }
        tui_.close_window();
    });
    register_action("core.window", [this](const std::string& a) {
        if (!a.empty())
            tui_.append_line(P_STATUS,
                             "usage: /window new [name] | new noworkdir [name] | close | list | "
                             "rename | set <number> | attach <task|job|agent|watch> <id> | "
                             "detach");
        cmd_window_list();
    });
}

// /help, /settings, /prompt, /session reset, /window*, /stop.
void SlashDispatcher::register_core_session_actions() {
    register_action("core.help", [this](const std::string& a) { cmd_help(a); });
    register_action("core.settings", [this](const std::string&) { cmd_settings(); });
    register_action("core.settings.provider", [this](const std::string&) {
        tui_.settings_screen();
        tui_.redraw_after_modal();
    });
    register_action("core.session.reset", [this](const std::string&) { cmd_session_reset(); });
    register_window_actions();
    register_action("core.stop", [this](const std::string&) {
        // /stop cancels the ACTIVE window's run only.
        if (tui_.win().agent)
            tui_.win().agent->request_cancel();
        tui_.runs_.request_cancel(tui_.win().id);
        tui_.append_line(P_STATUS, "stop requested");
    });
}

// /compress, /tasks*, /session*, /quit.
void SlashDispatcher::register_core_task_actions() {
    register_action("core.compress", [this](const std::string&) { cmd_compress(""); });
    register_action("core.tasks", [this](const std::string& a) { cmd_tasks(a); });
    register_action("core.tasks.list", [this](const std::string&) { cmd_tasks_list(); });
    register_action("core.tasks.start", [this](const std::string& a) { cmd_tasks_start(a); });
    register_action("core.tasks.show", [this](const std::string& a) { cmd_tasks_show(a); });
    register_action("core.tasks.output", [this](const std::string& a) { cmd_tasks_output(a); });
    register_action("core.tasks.cancel", [this](const std::string& a) { cmd_tasks_cancel(a); });
    register_action("core.tasks.wait", [this](const std::string& a) { cmd_tasks_wait(a); });
    register_action("core.session.save",
                    [this](const std::string&) { tui_.session_controller_->save_session(); });
    register_action("core.session.list",
                    [this](const std::string&) { tui_.session_controller_->session_browser(); });
    register_action("core.session.load", [this](const std::string& a) { cmd_session_load(a); });
    register_action("core.session.remove", [this](const std::string& a) { cmd_session_delete(a); });
    register_action("core.session.rename", [this](const std::string& a) { cmd_session_rename(a); });
    register_action("core.session.fork",
                    [this](const std::string&) { tui_.session_controller_->fork_session(); });
    register_action("core.session", [this](const std::string& a) {
        if (!a.empty())
            tui_.append_line(P_STATUS, "usage: /session "
                                       "new|list|save|load|remove|rename|fork|stop|"
                                       "history|undo|rollback|diff");
        tui_.session_controller_->session_browser();
    });
    register_action("core.quit", [this](const std::string&) { request_quit(); });
}

void SlashDispatcher::register_core_actions() {
    register_core_session_actions();
    register_core_task_actions();
    register_worktree_actions();
}

// /worktree: the static verbs. The attach/remove name leaves are contributed by
// FeedManager::refresh_worktree_feed(), each with a host-derived action.
void SlashDispatcher::register_worktree_actions() {
    register_action("core.worktree", [this](const std::string& a) { cmd_worktree(a); });
    register_action("core.worktree.new", [this](const std::string& a) { cmd_worktree_new(a); });
    register_action("core.worktree.attach",
                    [this](const std::string& a) { cmd_worktree_attach(a); });
    register_action("core.worktree.detach", [this](const std::string&) { cmd_worktree_detach(); });
    register_action("core.worktree.remove",
                    [this](const std::string& a) { cmd_worktree_remove(a); });
    register_action("core.worktree.status", [this](const std::string&) { cmd_worktree_status(); });
    register_action("core.worktree.list", [this](const std::string&) { cmd_worktree_list(); });
    register_action("core.worktree.prune", [this](const std::string&) { cmd_worktree_prune(); });
    register_action("core.worktree.main", [this](const std::string&) { cmd_worktree_main(); });
}

void SlashDispatcher::register_provider_actions() {
    // provider
    register_action("core.provider", [this](const std::string& a) { cmd_provider(a); });
    register_action("core.provider.list", [this](const std::string&) { cmd_provider_list(); });
    register_action("core.provider.activate",
                    [this](const std::string& a) { cmd_provider_activate(a); });
    register_action("core.provider.add", [this](const std::string& a) { cmd_provider_add(a); });
    register_action("core.provider.edit", [this](const std::string& a) { cmd_provider_edit(a); });
    register_action("core.provider.delete",
                    [this](const std::string& a) { cmd_provider_delete(a); });
    register_action("core.provider.test", [this](const std::string& a) { cmd_provider_test(a); });
    // model (get/set accessor — see completions.json get.model/set.model)
}

void SlashDispatcher::register_os_actions() {
    // files
    register_action("os.files", [this](const std::string& a) {
        if (!a.empty())
            tui_.append_line(P_STATUS, "usage: /files ls|tree|open|find <path>");
        cmd_files_ls("");
    });
    register_action("os.files.ls", [this](const std::string& a) { cmd_files_ls(a); });
    register_action("os.files.tree", [this](const std::string& a) { cmd_files_tree(a); });
    register_action("os.files.open", [this](const std::string& a) { cmd_files_open(a); });
    register_action("os.files.find", [this](const std::string& a) { cmd_files_find(a); });
    // system
    register_action("os.system", [this](const std::string& a) {
        if (!a.empty())
            tui_.append_line(
                P_STATUS,
                "usage: /system exec|delete|rmdir|mkdir|mv|cp|info|ps|kill|df|uptime|uname");
        tui_.append_line(P_STATUS, "system operations: /system exec <cmd> | ps | df | uptime | "
                                   "uname | kill <pid> | info <path>");
    });
    register_action("os.system.exec", [this](const std::string& a) { cmd_system_exec(a); });
    register_action("os.system.delete", [this](const std::string& a) { cmd_system_delete(a); });
    register_action("os.system.rmdir", [this](const std::string& a) { cmd_system_rmdir(a); });
    register_action("os.system.mkdir", [this](const std::string& a) { cmd_system_mkdir(a); });
    register_action("os.system.mv", [this](const std::string& a) { cmd_system_mv(a); });
    register_action("os.system.cp", [this](const std::string& a) { cmd_system_cp(a); });
    register_action("os.system.info", [this](const std::string& a) { cmd_system_info(a); });
    register_action("os.system.ps", [this](const std::string&) { cmd_system_ps(); });
    register_action("os.system.kill", [this](const std::string& a) { cmd_system_kill(a); });
    register_action("os.system.df", [this](const std::string&) { cmd_system_df(); });
    register_action("os.system.uptime", [this](const std::string&) { cmd_system_uptime(); });
    register_action("os.system.uname", [this](const std::string&) { cmd_system_uname(); });
}

// /set detection, subagent, display and policy.
void SlashDispatcher::register_set_engine_actions() {
    register_action("core.config.set", [this](const std::string& a) { cmd_set(a); });
    register_action("core.config.set.detection.loop",
                    [this](const std::string& v) { cmd_set_detection_toggle("loop", v); });
    register_action("core.config.set.worktree",
                    [this](const std::string& v) { cmd_set_worktree(v); });
    // Routed through the generic settings path so the one save site (and its
    // documented behaviour) is shared with every other dotted setting.
    register_action("core.config.set.work.auto_attach", [this](const std::string& v) {
        if (!apply_setting_key("work.auto_attach " + v))
            tui_.append_line(P_STATUS, "usage: /set work auto_attach off|agents|jobs|all");
    });
    register_action("core.config.set.detection.duplicate",
                    [this](const std::string& v) { cmd_set_detection_toggle("duplicate", v); });
    register_action("core.config.set.debug", [this](const std::string& v) { set_debug(v); });
    register_action("core.config.set.subagent.parallel",
                    [this](const std::string& v) { cmd_set_subagent_parallel(v); });
    register_action("core.config.set.subagent.max",
                    [this](const std::string& v) { cmd_set_subagent_max(v); });
    register_action("core.config.set.display.theme",
                    [this](const std::string& v) { cmd_set_display("theme", v); });
    register_action("core.config.set.display.glyphs",
                    [this](const std::string& v) { cmd_set_display("glyphs", v); });
    register_action("core.config.set.display.motion",
                    [this](const std::string& v) { cmd_set_display("motion", v); });
    register_action("core.config.set.display.markdown", [this](const std::string& v) {
        if (v != "on" && v != "off") {
            tui_.append_line(P_STATUS, "usage: /set display markdown on|off");
            return;
        }
        tui_.win().markdown_on = (v == "on");
        tui_.append_line(P_STATUS, "markdown rendering: " + v);
        tui_.draw();
    });
    register_set_input_actions();
}

// /set input, split out so the engine group stays inside its size cap.
void SlashDispatcher::register_set_input_actions() {
    // Both leaves route through the registry so the one save site and its
    // documented behaviour is shared with every other dotted setting.
    register_action("core.config.set.input.multiline", [this](const std::string& v) {
        if (!apply_setting_key("input.multiline " + v))
            tui_.append_line(P_STATUS, "usage: /set input multiline on|off|toggle");
    });
    register_action("core.config.set.input.max_lines", [this](const std::string& v) {
        if (!apply_setting_key("input.max_lines " + v))
            tui_.append_line(P_STATUS, "usage: /set input max_lines <1-20>");
    });
}

// /set policy.
void SlashDispatcher::register_set_policy_actions() {
    register_action("core.config.set.policy.mode", [this](const std::string& v) {
        if (v != "read" && v != "write" && v != "yolo") {
            tui_.append_line(P_STATUS, "usage: /set policy mode read|write|yolo");
            return;
        }
        // One path for the command and the dotted setting: the active window's
        // agent adopts the mode (its approval gate reads it), the template gets
        // it for new windows, and set_mode publishes the snapshot the bar reads.
        apply_policy_mode(v);
        tui_.append_line(P_STATUS, "policy mode: " + v);
        tui_.draw();
    });
    register_action("core.config.set.policy.approval", [this](const std::string& v) {
        if (v != "on" && v != "off") {
            tui_.append_line(P_STATUS, "usage: /set policy approval on|off");
            return;
        }
        tui_.cfg_.policy_approval = (v == "on");
        tui_.append_line(P_STATUS, "policy approval: " + v);
    });
    register_action("core.config.set.policy.timeout", [this](const std::string& v) {
        auto n = text::parse_setting_int(v, 0, 999);
        if (!n) {
            tui_.append_line(P_STATUS, "policy.timeout: invalid value (0-999): " + v);
            return;
        }
        tui_.policy_timeout_ = *n;
        tui_.append_line(P_STATUS, "policy timeout: " + std::to_string(*n) + "s");
    });
    register_action("core.config.set.policy",
                    [this](const std::string&) { cmd_set_policy_usage(); });
    register_action("core.config.set.provider", [this](const std::string& a) { cmd_provider(a); });
    register_action("core.config.set.policy.rule",
                    [this](const std::string& a) { cmd_set_policy_rule(a); });
}

// /set compression, think and skills.
// The acquisition settings are host-level, so they register as one group next
// to the explorer verbs rather than inside the feature-settings table.
void wire_skill_setting_actions(tui::ActionRegistry& registry,
                                const std::function<void(const std::string&)>& set_skills,
                                const std::function<void(const std::string&)>& get_settings) {
    for (const char* key : {"review", "audit", "update-review", "update-check", "scope", "index"}) {
        std::string name = "core.config.set.skills.";
        name.append(key);
        const std::string verb = key;
        registry.register_action(name, [set_skills, verb](const std::string& v) {
            std::string args = verb;
            args.append(" ").append(v);
            set_skills(args);
        });
    }
    registry.register_action("core.config.get.skills.settings",
                             [get_settings](const std::string&) { get_settings("settings"); });
}

void SlashDispatcher::register_skills_actions() {
    auto run = [this](const tui::SkillsExplorerOptions& opts) {
        tui::run_skills_explorer(
            opts, [this](const std::string& line) { tui_.append_line(P_STATUS, line); });
        tui_.redraw_after_modal();
    };
    auto options = [this](const std::string& arg) {
        tui::SkillsExplorerOptions opts;
        tui_.configure_skills_explorer(opts, arg);
        return opts;
    };
    auto ready = [this] {
        if (!tui_.win().agent) {
            tui_.append_line(P_STATUS, "no agent in this window");
            return false;
        }
        tui_.win().agent->skills().refresh();
        return true;
    };
    wire_skills_explorer_verbs(action_registry_, run, options, ready);
    wire_skills_readouts(
        action_registry_, [this] { return agent::skill_show_lines(tui_.win().agent->skills()); },
        [this](const std::string& line) { tui_.append_line(P_STATUS, line); },
        [this](const std::string& a) { cmd_skills_get(a); },
        [this] {
            for (const auto& line : skill_sources_lines())
                tui_.append_line(P_STATUS, line);
        });
    wire_skill_setting_actions(
        action_registry_, [this](const std::string& a) { cmd_skills_set(a); },
        [this](const std::string& a) { cmd_skills_get(a); });
}

void SlashDispatcher::register_set_feature_actions() {
    register_action("core.config.set.compression.threshold",
                    [this](const std::string& v) { apply_compression_threshold(v); });
    register_action("core.config.set.compression.min_turns",
                    [this](const std::string& v) { apply_compression_min_turns(v); });
    register_action("core.config.set.compression.target_pct",
                    [this](const std::string& v) { apply_compression_target_pct(v); });
    register_action("core.config.set.compression.keep_last_prompts",
                    [this](const std::string& v) { apply_compression_keep_last_prompts(v); });
    register_action("core.config.set.compression", [this](const std::string& a) { cmd_set(a); });
    register_action("core.config.set.think", [this](const std::string& v) {
        if (v != "on" && v != "off" && v != "auto") {
            tui_.append_line(P_STATUS, "usage: /set think on|off|auto");
            return;
        }
        tui_.cfg_.thinking = v;
        if (tui_.win().agent)
            tui_.win().agent->set_thinking(v);
        tui_.append_line(P_STATUS, "thinking: " + v);
    });
    register_skills_actions();
    register_action("core.config.set.skills", [this](const std::string& a) { cmd_skills_set(a); });
    register_action("core.config.set.skills.interop",
                    [this](const std::string& v) { cmd_skills_interop(v); });
    register_action("core.config.set.skills.refresh",
                    [this](const std::string&) { cmd_skills_refresh(); });
    register_action("core.config.set.skills.create",
                    [this](const std::string& a) { cmd_skills_create(a); });
    register_action("core.config.set.skills.delete",
                    [this](const std::string& a) { cmd_skills_delete(a); });
    register_action("core.config.set.skills.install",
                    [this](const std::string& a) { cmd_skills_install(a); });
    register_action("core.config.set.skills.uninstall",
                    [this](const std::string& a) { cmd_skills_uninstall(a); });
}

void SlashDispatcher::register_config_set_actions() {
    register_set_engine_actions();
    register_set_policy_actions();
    register_set_feature_actions();
    register_action("core.config.set.logs",
                    [this](const std::string&) { cmd_logs_set("show", ""); });
    register_action("core.config.set.logs.retention",
                    [this](const std::string& v) { cmd_logs_set("retention", v); });
    register_action("core.config.set.logs.max",
                    [this](const std::string& v) { cmd_logs_set("max", v); });
    register_action("core.config.set.logs.prune",
                    [this](const std::string&) { cmd_logs_set("prune", ""); });
}

// /get config, model, mcp, learn and the panel.
void SlashDispatcher::register_get_config_actions() {
    register_action("core.config.get", [this](const std::string& a) { cmd_get(a); });
    register_action("core.config.get.config", [this](const std::string&) { cmd_get_config(); });
    register_action("core.config.get.config.paths",
                    [this](const std::string&) { cmd_get_config_paths(); });
    register_action("core.config.get.logs", [this](const std::string&) { cmd_logs_get(); });
    register_action("core.config.get.model", [this](const std::string&) { cmd_get_model(); });
    register_action("core.config.get.model.list",
                    [this](const std::string&) { cmd_get_model_list(); });
    register_action("core.config.get.model.context",
                    [this](const std::string&) { cmd_get_model_context(); });
    register_action("core.config.set.model", [this](const std::string& a) { cmd_model_set(a); });
    register_action("core.config.set.model.context",
                    [this](const std::string& a) { cmd_model_context(a); });
    register_action("core.config.get.learn", [this](const std::string&) { summary(); });
    register_action("core.panel", [this](const std::string& a) { tui_.open_panels(a); });
}

// /learn*: the learned-knowledge surface. /get learn is its summary.
void LearnSurface::register_actions(SlashDispatcher& dispatcher) {
    dispatcher.register_action("core.learn", [this](const std::string&) { usage(); });
    dispatcher.register_action("core.learn.show", [this](const std::string& a) { show(a); });
    dispatcher.register_action("core.learn.forget", [this](const std::string& a) { forget(a); });
    dispatcher.register_action("core.learn.pin", [this](const std::string& a) { pin(a); });
    dispatcher.register_action("core.learn.panel", [this](const std::string&) { panel(); });
}

// /get plugin, /set plugin, /get provider, /get policy, display, think,
// detection and subagent.
void SlashDispatcher::register_get_plugin_policy_actions() {
    register_plugin_actions();
    register_provider_wallet_actions();
    register_policy_actions();
    register_readout_actions();
}

// /get plugin.* and /set plugin.*
void SlashDispatcher::register_plugin_actions() {
    register_action("core.config.get.plugin",
                    [this](const std::string& a) { cmd_runtime_plugin_get(a); });
    register_action("core.config.get.plugin.list",
                    [this](const std::string&) { cmd_runtime_plugin_list(); });
    register_action("core.config.get.plugin.info",
                    [this](const std::string& a) { cmd_runtime_plugin_get(a); });
    register_action("core.config.get.plugin.settings",
                    [this](const std::string& a) { cmd_plugin_settings_get(a); });
    register_action("core.config.set.plugin.on",
                    [this](const std::string&) { cmd_plugin_state_usage("on"); });
    register_action("core.config.set.plugin.off",
                    [this](const std::string&) { cmd_plugin_state_usage("off"); });
    register_action("core.config.set.plugin.install",
                    [this](const std::string& a) { cmd_plugin_install(a); });
    register_action("core.config.set.plugin.uninstall",
                    [this](const std::string& a) { cmd_plugin_uninstall(a); });
    register_action("core.config.set.plugin.settings",
                    [this](const std::string& a) { cmd_plugin_settings_set(a); });
    register_action("core.work", [this](const std::string&) { cmd_work_board(); });
    register_action("core.usage.show", [this](const std::string&) { cmd_usage_show(); });
    register_action("core.usage.reset", [this](const std::string&) { cmd_usage_reset(); });
    register_action("core.project", [this](const std::string&) { cmd_project_list(); });
    register_action("core.project.list", [this](const std::string&) { cmd_project_list(); });
    register_action("core.project.open", [this](const std::string& a) { cmd_project_open(a); });
    register_action("core.project.show", [this](const std::string&) { cmd_project_show(); });
    register_action("core.project.close", [this](const std::string&) { cmd_project_close(); });
    register_action("core.plugin", [this](const std::string& a) {
        if (!a.empty())
            tui_.append_line(P_STATUS, "usage: /plugin <id> <command>  [see /get plugin list]");
        cmd_runtime_plugin_list();
    });
}

// /get provider*, and the wallet pair under provider.
void SlashDispatcher::register_provider_wallet_actions() {
    register_action("core.config.get.provider.wallet",
                    [this](const std::string&) { cmd_get_wallet(); });
    register_action("core.config.set.provider.wallet",
                    [this](const std::string& a) { cmd_set_wallet(a); });
    register_action("core.config.get.provider.cache",
                    [this](const std::string&) { cmd_get_provider(); });
    // The lifetime amber asks the provider for. Anthropic caches only what is
    // marked, so this is the difference between ~10% and 100% of the input price
    // on every later request; the 5m default expires between human-paced turns,
    // which is why 1h exists.
    register_action("core.config.set.provider.cache", [this](const std::string& a) {
        if (a != "5m" && a != "1h" && a != "off") {
            tui_.append_line(P_STATUS, "usage: /set provider cache 5m|1h|off (got: " + a + ")");
            return;
        }
        tui_.cfg_.prompt_cache_ttl = a;
        tui_.cfg_.save_global(agent::global_config_path());
        tui_.append_line(P_STATUS, "provider cache " + a);
    });
    register_action("core.config.get.provider", [this](const std::string&) { cmd_get_provider(); });
    register_action("core.config.get.provider.list",
                    [this](const std::string&) { cmd_provider_list(); });
}

// /get policy*
void SlashDispatcher::register_policy_actions() {
    register_action("core.config.get.policy", [this](const std::string& a) { cmd_get_policy(a); });
    register_action("core.config.get.policy.mode",
                    [this](const std::string&) { cmd_get_policy_mode(); });
    register_action("core.config.get.policy.approval",
                    [this](const std::string&) { cmd_get_policy_approval(); });
    register_action("core.config.get.policy.timeout",
                    [this](const std::string&) { cmd_get_policy_timeout(); });
    register_action("core.config.get.policy.rule",
                    [this](const std::string& a) { cmd_get_policy_rule(a); });
}

// The remaining /get readouts: display, think, detection, subagent.
void SlashDispatcher::register_readout_actions() {
    register_action("core.config.get.display", [this](const std::string&) { cmd_get_display(); });
    register_action("core.config.get.think", [this](const std::string&) { cmd_get_think(); });
    register_action("core.config.get.detection",
                    [this](const std::string& a) { cmd_get_detection(a); });
    register_action("core.config.get.detection.loop",
                    [this](const std::string&) { cmd_get_detection("loop"); });
    register_action("core.config.get.worktree", [this](const std::string&) { cmd_get_worktree(); });
    register_action("core.config.get.work", [this](const std::string&) { cmd_get("work"); });
    register_action("core.config.get.detection.duplicate",
                    [this](const std::string&) { cmd_get_detection("duplicate"); });
    register_action("core.config.get.debug", [this](const std::string&) { show_debug_status(); });
    register_action("core.config.get.subagent", [this](const std::string&) { cmd_get_subagent(); });
    register_action("core.config.get.input", [this](const std::string&) { cmd_get("input"); });
}

// /set reasoning, /get reasoning, /get compression and /get skills.
void SlashDispatcher::register_get_reasoning_actions() {
    register_action("core.config.set.reasoning.effort",
                    [this](const std::string& v) { cmd_set_reasoning_effort(v); });
    // Bare /set reasoning <val>: same handler as the effort leaf so
    // "/set reasoning high" works, not just the fully-qualified path.
    register_action("core.config.set.reasoning",
                    [this](const std::string& v) { cmd_set_reasoning_effort(v); });
    register_action("core.config.get.reasoning",
                    [this](const std::string&) { cmd_get_reasoning(); });
    register_action("core.config.get.compression",
                    [this](const std::string&) { cmd_get_compression(); });
    register_action("core.config.get.compression.threshold", [this](const std::string&) {
        tui_.append_line(P_STATUS, "compression threshold: " +
                                       std::to_string(compression_threshold_effective()));
    });
    register_action("core.config.get.compression.min_turns", [this](const std::string&) {
        tui_.append_line(P_STATUS,
                         "compression min_turns: " +
                             std::to_string(agent::load_compression_config(tui_.cfg_).min_turns));
    });
    register_action("core.config.get.compression.target_pct", [this](const std::string&) {
        tui_.append_line(P_STATUS,
                         "compression target_pct: " +
                             std::to_string(agent::load_compression_config(tui_.cfg_).target_pct));
    });
    register_action("core.config.get.compression.keep_last_prompts", [this](const std::string&) {
        tui_.append_line(
            P_STATUS,
            "compression keep_last_prompts: " +
                std::to_string(agent::load_compression_config(tui_.cfg_).keep_last_prompts));
    });
    register_action("core.config.get.skills", [this](const std::string& a) { cmd_skills_get(a); });
    // The leaf lists everything; passing "show" here made it a NAME FILTER, so
    // the documented "/get skills show" matched nothing.
    register_action("core.config.get.skills.show",
                    [this](const std::string&) { cmd_skills_get(""); });
}

void SlashDispatcher::register_config_get_actions() {
    register_get_config_actions();
    register_get_plugin_policy_actions();
    register_get_reasoning_actions();
}

const palette::Command* SlashDispatcher::find_command(const std::string& name) {
    return palette::find(commands(), name);
}

// Trailing whitespace off the command line.
std::string trim_slash_line(const std::string& line) {
    std::string trimmed = line;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t'))
        trimmed.pop_back();
    return trimmed;
}

std::vector<std::string> tokenize_slash(const std::string& text) {
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : text) {
        if (c != ' ' && c != '\t') {
            cur += c;
            continue;
        }
        if (!cur.empty()) {
            tokens.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty())
        tokens.push_back(cur);
    return tokens;
}

// The unclaimed tokens, joined back into the handler's argument string.
std::string join_tokens(const std::vector<std::string>& tokens, size_t from) {
    std::string arg;
    for (size_t i = from; i < tokens.size(); ++i) {
        if (!arg.empty())
            arg += ' ';
        arg += tokens[i];
    }
    return arg;
}

// Documented in the tree but no handler: show the node's manual page.
void SlashDispatcher::report_missing_handler(const json* node, const std::string& first) {
    if (node->contains("man") && (*node)["man"].is_string())
        tui_.append_line(P_STATUS, "/" + first + ": " + (*node)["man"].get<std::string>());
    else
        tui_.append_line(P_STATUS, "/" + first + ": no handler for this action");
}

bool SlashDispatcher::handle_slash(const std::string& line) {
    if (line.empty() || line[0] != '/')
        return false;
    const std::vector<std::string> tokens = tokenize_slash(trim_slash_line(line).substr(1));
    if (tokens.empty())
        return true;

    const tui::SettingRegistry::CommandMatch match = tui_.settings_.resolve_command(tokens);
    if (match.ambiguous) {
        std::string candidates;
        for (const auto& c : match.candidates) {
            if (!candidates.empty())
                candidates += ", ";
            candidates += "/" + c;
        }
        tui_.append_line(P_STATUS, "ambiguous command: /" + tokens[0] + " matches " + candidates +
                                       "  (type more)");
        return true;
    }
    if (!match.node) {
        tui_.append_line(P_STATUS, "unknown command: /" + tokens[0] + "  (try /help)");
        return true;
    }

    const std::string action =
        (match.node->contains("action") && (*match.node)["action"].is_string())
            ? (*match.node)["action"].get<std::string>()
            : std::string();
    if (!action_registry_.has(action)) {
        report_missing_handler(match.node, tokens[0]);
        return true;
    }
    try {
        action_registry_.dispatch(action, join_tokens(tokens, match.consumed));
    } catch (const std::exception& e) {
        // No slash command may crash the TUI (uncaught exceptions from setters
        // used to abort() with the terminal left in raw mode).
        tui_.append_line(P_STATUS, std::string("command error: ") + e.what());
    }
    return true;
}

std::string SlashDispatcher::usage(const palette::Command& c) const {
    return palette::usage(c);
}

void SlashDispatcher::cmd_model_set(const std::string& arg) {
    if (busy_reject("model"))
        return;
    if (arg.empty()) {
        tui_.append_line(P_STATUS, "model: " + tui_.cfg_.model +
                                       " \u2014 /model <name> or /set model to switch");
        return;
    }
    // Validate against the cached catalog — never a live fetch on the UI
    // thread. A cold catalog kicks the background refresh and asks the user
    // to retry once it lands.
    auto models = agent::list_model_info_cached(tui_.cfg_);
    auto entry = agent::model_catalog_read(tui_.cfg_);
    if (!entry || !agent::model_catalog_fresh(*entry))
        tui_.refresh_models_async(false);
    if (models.empty() && !entry) {
        tui_.append_line(P_STATUS, "model list not loaded yet - retry in a moment");
        return;
    }
    const ModelChoice choice = find_model(models, arg);
    if (!choice.found) {
        tui_.append_line(P_STATUS, "model \"" + arg + "\" not found in provider's model list");
        return;
    }
    // Model is per-window: apply to the ACTIVE window's agent. cfg_ stays
    // the template for future windows; siblings keep their own model.
    tui_.cfg_.model = arg;
    tui_.cfg_.model_explicit = true;
    agent::apply_model_capabilities(tui_.cfg_, choice.caps);
    if (tui_.win().agent) {
        tui_.win().agent->set_model(arg, choice.caps);
        // The gauge and the next launch read cfg_, not only the agent. A model
        // change clears a pin inside the agent; saving the old pin here would
        // put it straight back.
        if (const auto now = tui_.win().agent->config_snapshot()) {
            tui_.cfg_.context_size = now->context_size;
            tui_.cfg_.context_explicit = now->context_explicit;
            tui_.cfg_.context_limit = now->context_limit;
        }
    }
    std::string global = agent::global_config_path();
    tui_.cfg_.save_global(global);
    tui_.providers_->remember_model(tui_.cfg_.provider_name, arg);
    tui_.append_line(P_STATUS,
                     "model set to " + arg + " (remembered for " + tui_.cfg_.provider_name + ")");
}

namespace {

std::string context_window_label(const agent::Config& cfg, const agent::ServerInfo& info) {
    std::string mismatch = agent::context_pin_mismatch(cfg, info);
    if (!mismatch.empty())
        return mismatch;
    if (cfg.context_explicit && cfg.context_size > 0)
        return std::to_string(cfg.context_size) + " tokens (pinned)";
    if (cfg.context_size > 0)
        return "auto (" + std::to_string(cfg.context_size) + " tokens)";
    // An unpinned config can still know the window from the cached listing.
    if (info.ok && info.context_size > 0)
        return "auto (" + std::to_string(info.context_size) + " tokens)";
    return "auto (unknown)";
}

// One place for the detection readout: a pin above the loaded window says it was
// capped; otherwise the existing mismatch warning is unchanged.
void append_context_note(const agent::Config& cfg, int requested, const agent::ServerInfo& info,
                         const std::function<void(const std::string&)>& emit) {
    if (requested > info.context_size && info.context_size > 0) {
        emit("context: pinned " + std::to_string(requested) + " capped to " +
             std::to_string(info.context_size));
        return;
    }
    const std::string mismatch = agent::context_pin_mismatch(cfg, info);
    if (!mismatch.empty())
        emit("context: " + mismatch);
}

} // namespace

void SlashDispatcher::show_model_context() {
    const auto acfg = tui_.win().agent ? tui_.win().agent->config_snapshot() : nullptr;
    const agent::Config& effective = acfg ? *acfg : tui_.cfg_;
    agent::ServerInfo advertised = agent::probe_server_cached(effective);
    if (!advertised.ok)
        advertised = tui_.last_detected_;
    tui_.append_line(P_STATUS, "context window: " + context_window_label(effective, advertised));
}

void SlashDispatcher::clear_model_context() {
    tui_.cfg_.context_explicit = false;
    tui_.cfg_.context_size = 0;
    if (tui_.win().agent) {
        tui_.win().agent->clear_context_pin();
        const auto now = tui_.win().agent->config_snapshot();
        if (now)
            tui_.cfg_.context_size = now->context_size;
    }
    // Re-resolve from the cached catalogue now, not on the next start. A
    // smaller learned clamp wins; otherwise the listing's window becomes the
    // auto value that the gauge and compression read.
    const agent::ServerInfo advertised = agent::probe_server_cached(tui_.cfg_);
    if (advertised.ok && advertised.context_size > 0 &&
        (tui_.cfg_.context_size == 0 || advertised.context_size < tui_.cfg_.context_size)) {
        tui_.cfg_.context_size = advertised.context_size;
        if (tui_.win().agent)
            tui_.win().agent->set_context_window(advertised.context_size);
    }
    // The writer omits context_size when it is not explicit, so clearing
    // removes the file pin as well as the live one.
    tui_.cfg_.save_global(agent::global_config_path());
    std::string msg = "context window: auto";
    if (tui_.cfg_.context_size > 0)
        msg += " (" + std::to_string(tui_.cfg_.context_size) + " tokens)";
    tui_.append_line(P_STATUS, msg);
    tui_.draw();
}

void SlashDispatcher::pin_model_context(int window) {
    tui_.cfg_.context_size = window;
    tui_.cfg_.context_explicit = true;
    if (tui_.win().agent)
        tui_.win().agent->pin_context_window(window);
    tui_.cfg_.save_global(agent::global_config_path());
    tui_.append_line(P_STATUS, "context window pinned: " + std::to_string(window) + " tokens");
    tui_.draw();
}

void SlashDispatcher::cmd_model_context(const std::string& arg) {
    const std::string& v = arg;
    if (v.empty()) {
        show_model_context();
        return;
    }
    if (v == "0" || v == "auto") {
        clear_model_context();
        return;
    }
    auto n = text::parse_setting_int(v, 1024, 10000000);
    if (!n) {
        tui_.append_line(P_STATUS, "usage: /set model context <tokens >= 1024> | 0 | auto");
        return;
    }
    pin_model_context(*n);
}

void SlashDispatcher::cmd_model_set_for(const std::string& provider, const std::string& id) {
    if (busy_reject("model"))
        return;
    if (provider == tui_.cfg_.provider_name) {
        cmd_model_set(id);
        return;
    }
    // Switch first: cmd_model_set() validates against the ACTIVE provider's
    // cached catalogue, so validating before the switch would reject a model
    // that is perfectly valid for the provider the user just picked.
    auto sel = tui_.providers_->select(provider);
    // The same landing /provider gives, key prompt included: the drawer named
    // the provider, so a missing key is one form away -- not a warning the user
    // has to translate into a second command. Cancelling the form returns with
    // nothing changed.
    if (!ensure_provider_ready(provider, sel))
        return;
    agent::apply_selection(tui_.cfg_, sel);
    if (!sel.warning.empty())
        tui_.append_line(P_STATUS, "provider " + provider + ": " + sel.warning);
    // The switch has to reach the running app, not just the host template: the
    // window agent's endpoint and the bar's provider both come from IT, and on
    // the old wiring a kilo model was requested from openrouter while the bar
    // said openrouter.
    land_provider_switch();
    cmd_model_set(id);
}

void SlashDispatcher::cmd_get_model() {
    tui_.append_line(P_STATUS,
                     "model: " + tui_.cfg_.model + " (provider: " + tui_.cfg_.provider_name + ")");
}

void SlashDispatcher::cmd_get_model_list() {
    refresh_model_list();
    auto entry = agent::model_catalog_read(tui_.cfg_);
    if (!entry || !agent::model_catalog_fresh(*entry)) {
        // The refresh may fail, and the user who asked must hear why -- the
        // failure arrives after this line, through on_models_refreshed.
        tui_.report_model_failure_ = true;
        tui_.refresh_models_async(false);
    }
    if (model_info_.empty()) {
        tui_.append_line(P_STATUS, "no cached model list yet - refreshing ...");
        return;
    }
    for (const auto& m : model_info_) {
        const int ctx = m.context ? m.context : m.context_train;
        std::string line = "  " + m.id;
        if (ctx > 0)
            line += "  in " + compact_tokens(ctx);
        if (m.max_output > 0)
            line += " | out " + compact_tokens(m.max_output);
        const std::string reasoning = reasoning_capability_text(m.reasoning);
        if (!reasoning.empty())
            line += " | " + reasoning;
        if (!m.input_modalities.empty()) {
            line += " | in";
            for (const auto& modality : m.input_modalities)
                line += ":" + modality;
        }
        tui_.append_line(P_ASSISTANT, line);
    }
}

void SlashDispatcher::cmd_get_model_context() {
    const auto acfg = tui_.win().agent ? tui_.win().agent->config_snapshot() : nullptr;
    const agent::Config& effective = acfg ? *acfg : tui_.cfg_;
    agent::ServerInfo info = agent::probe_server_cached(effective);
    auto entry = agent::model_catalog_read(effective);
    if (!entry || !agent::model_catalog_fresh(*entry))
        tui_.refresh_models_async(false);
    if (!info.ok)
        info = tui_.last_detected_;
    tui_.append_line(P_STATUS, "model: " + effective.model +
                                   "  context: " + context_window_label(effective, info));
}

void SlashDispatcher::refresh_settings_feed() {
    // /settings is a namespace fed from the same tree as /set: the group list,
    // help and man are the JSON mapper's, not a code-side list. The generated
    // actions dispatch the matching /get readout. The provider child is a
    // documented JSON node (settings.provider): it opens the picker, and the
    // picker dispatches the documented /provider verbs, so no action or label
    // is authored here.
    nlohmann::json sub;
    auto& kids = sub["settings"]["children"];
    for (const auto& g : tui_.settings_.children_of("set")) {
        if (g == "provider")
            continue;
        const std::string key = "set." + g;
        kids[g]["action"] = "core.settings.group." + g;
        const std::string help = tui_.settings_.help_for(key);
        if (!help.empty())
            kids[g]["help"] = help;
        const std::string man = tui_.settings_.man_for(key);
        if (!man.empty())
            kids[g]["man"] = man;
        register_action("core.settings.group." + g,
                        [this, g](const std::string&) { cmd_settings(g); });
    }
    tui_.settings_.merge_completions_json(sub);
}

void SlashDispatcher::cmd_settings(const std::string& group) {
    if (!group.empty()) {
        const auto& tree = tui_.settings_.command_tree();
        const auto& get = tree["commands"]["get"]["children"];
        if (get.contains(group)) {
            const auto& node = get[group];
            const std::string action = (node.contains("action") && node["action"].is_string())
                                           ? node["action"].get<std::string>()
                                           : std::string();
            if (!action.empty() && action_registry_.has(action)) {
                action_registry_.dispatch(action, "");
                return;
            }
        }
        tui_.append_line(P_STATUS, "settings " + group + " \u2014 open it with /settings " + group);
        tui_.draw();
        return;
    }
    tui_.append_line(P_STATUS, "settings groups (open with /settings <group>):");
    for (const auto& g : tui_.settings_.children_of("settings")) {
        std::string line = "  " + g;
        const std::string help = tui_.settings_.help_for("settings." + g);
        if (!help.empty())
            line += "  \u2014  " + help;
        tui_.append_line(P_STATUS, line);
    }
    tui_.draw();
}

void SlashDispatcher::refresh_model_list() {
    if (tui_.feed_manager_)
        tui_.feed_manager_->refresh_model_list();
}

// First-run flow for a provider that has no endpoint yet (custom, or any
// user-added provider): seed its dedicated file from the current connection, then
// confirm via the same provider form used everywhere else. Esc leaves the seeded
// file behind for external editing — never a dead end. Which providers exist is
// the plugins' business; this flow only reacts to the state the domain reported.
// Returns false when the user cancelled.
bool SlashDispatcher::seed_new_provider(const std::string& a) {
    // The provider exists -- select() failed only because it has no endpoint --
    // so its definition carries the wire protocol, which the edit form does not
    // edit and a save must not drop.
    agent::Provider existing;
    if (auto p = tui_.providers_->find(a))
        existing = *p;
    // The seed is the provider's own definition, never the active connection's
    // credential: seeding the file used to write the active provider's key into
    // the new provider's config before the form even opened.
    agent::Config seed = agent::provider_edit_seed(tui_.cfg_, existing);
    seed.provider_name = a;
    agent::seed_provider(a, seed);
    agent::Config prov_cfg = seed;
    if (!edit_provider_form(prov_cfg, "Configure provider " + a)) {
        refresh_provider_feed();
        tui_.append_line(P_STATUS, "provider file created at " + agent::global_config_dir() +
                                       "/providers/" + a +
                                       ".conf \u2014 edit it or re-run /set provider " + a);
        return false;
    }
    tui_.providers_->save(agent::provider_from_edit(existing, prov_cfg, false));
    // Newly configured: its catalogue has never been fetched, and without it
    // the provider contributes no rows to /set model.
    tui_.refresh_provider_catalogs_async();
    refresh_model_list();
    return true;
}

// Key-requiring provider with no key configured: prompt for the key inline (same
// edit form as /settings) so switching never strands the user on a provider that
// cannot authenticate. Esc cancels the switch.
bool SlashDispatcher::prompt_provider_key(const std::string& a, const agent::Provider& p) {
    // The seed is the provider's own definition. It used to start from the
    // ACTIVE connection's key, so /provider gemini arrived pre-filled with the
    // kilocode token and OK saved it into gemini.conf.
    agent::Config prov_cfg = agent::provider_edit_seed(tui_.cfg_, p);
    prov_cfg.provider_name = a;
    if (!edit_provider_form(prov_cfg, "Configure: " + a))
        return false;
    tui_.providers_->save(agent::provider_from_edit(p, prov_cfg, p.builtin));
    return true;
}

// Bring `a` to a usable selection: seed a new provider when it is unknown, and
// prompt for a key when the provider needs one. False when the user backed out
// or the selection is unusable.
bool SlashDispatcher::ensure_provider_ready(const std::string& a, agent::ProviderSelection& sel) {
    if (!sel.ok() && sel.error.find("no endpoint") == std::string::npos) {
        tui_.append_line(P_STATUS, "error: " + sel.error);
        return false;
    }
    if (!sel.ok()) {
        if (!seed_new_provider(a))
            return false;
        sel = tui_.providers_->select(a);
    }
    if (!sel.ok()) {
        tui_.append_line(P_STATUS, "error: " + sel.error);
        return false;
    }
    // A missing key is the first-run editor. A key that is present but wrong
    // is not this branch: the switch must not pop the form on every select,
    // and the 401 path (prompt_api_key) reopens the same editor and refuses
    // to store the rejected token again. /provider edit is the manual path.
    if (sel.provider.requires_key && sel.provider.api_key.empty() && !sel.warning.empty()) {
        if (!prompt_provider_key(a, sel.provider))
            return false;
        sel = tui_.providers_->select(a);
        if (!sel.ok()) {
            tui_.append_line(P_STATUS, "error: " + sel.error);
            return false;
        }
    }
    return true;
}

void SlashDispatcher::cmd_provider(const std::string& a) {
    if (busy_reject("provider"))
        return;
    if (a.empty()) {
        tui_.append_line(P_STATUS, "current provider: " + tui_.cfg_.provider_name + " (" +
                                       tui_.cfg_.api_base + ")");
        return;
    }
    auto sel = tui_.providers_->select(a);
    if (!ensure_provider_ready(a, sel))
        return;

    agent::apply_selection(tui_.cfg_, sel);
    if (!sel.warning.empty())
        tui_.append_line(P_STATUS, "warning: " + sel.warning);
    land_provider_switch();
    tui_.append_line(P_STATUS, "provider switched to " + a + " (model: " + tui_.cfg_.model + ")");
}

void SlashDispatcher::cmd_provider_activate(const std::string& name) {
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /provider activate <name>");
        return;
    }
    cmd_provider(name);
}

void SlashDispatcher::cmd_provider_add(const std::string& name) {
    if (busy_reject("provider add"))
        return;
    tui_.add_provider(name);
}

void SlashDispatcher::cmd_provider_edit(const std::string& name) {
    if (busy_reject("provider edit"))
        return;
    tui_.edit_provider(name);
}

// Land a switch that apply_selection() has resolved into cfg_: the window agent
// adopts the connection, the wallet follows the active provider, and the feeds
// are rebuilt against the new endpoint. Shared by /set provider and by /set
// model picking a row from another provider.
void SlashDispatcher::land_provider_switch() {
    // The wallet follows the active provider, so a switch invalidates it.
    tui_.plugin_runtime_.request_wallet_refresh();
    if (tui_.win().agent)
        tui_.win().agent->set_provider(tui_.cfg_, tui_.cfg_.model);
    tui_.cfg_.save_global(agent::global_config_path());
    refresh_provider_feed();
    // The new endpoint has no catalogue yet, and /set model lists the union, so
    // fetch it (and any other configured provider that is cold) and re-merge the
    // feed when they land.
    tui_.refresh_provider_catalogs_async();
    refresh_model_list();
}

void SlashDispatcher::cmd_provider_list() {
    tui_.show_provider_list();
}

bool SlashDispatcher::adopt_provider(const std::string& id) {
    auto sel = tui_.providers_->select(id);
    if (!sel.ok()) {
        tui_.append_line(P_STATUS, "provider " + id + ": " + sel.error);
        return false;
    }
    agent::apply_selection(tui_.cfg_, sel);
    if (!sel.warning.empty())
        tui_.append_line(P_STATUS, "warning: " + sel.warning);
    land_provider_switch();
    return true;
}

// --- plugin runtime surface (/get plugin, /set plugin) --------------------
// One line per plugin, fixed column order (id, tier, state, contributions) so
// the output is both readable and stable enough to assert on.

namespace {

std::string plugin_state_word(bool enabled) {
    return enabled ? "on" : "off";
}

// Capability-kind names come from the core (plugin_console), so this command
// and the registry console cannot describe the same plugin differently.

} // namespace

void SlashDispatcher::cmd_runtime_plugin_list() {
    // One formatter for the command and the registry console: what the user
    // reads in the scrollback and what the panel shows cannot drift.
    for (const auto& line : agent::plugin_console_lines(tui_.plugin_runtime_))
        tui_.append_line(P_STATUS, line);
}

void SlashDispatcher::cmd_runtime_plugin_get(const std::string& id) {
    if (id.empty() || id == "list") {
        cmd_runtime_plugin_list();
        return;
    }
    tui_.show_plugin(id);
}

// The wallet: one readout for every provider, showing the ACTIVE provider's
// account state. A display preference, so it is a single on/off rather than a
// per-provider setting.
//
// The bar carries one number because width is the constraint; this carries the
// whole picture - the plan, each metered window and any prepaid balance. That
// division is why one mechanism needs one command pair instead of two.
namespace {

// Why a wallet cannot be shown, or "" when it is usable.
std::string wallet_unavailable_reason(const agent::WalletView& wallet) {
    if (!wallet.supported)
        return wallet.holder + " declares no wallet";
    if (wallet.failed)
        return wallet.holder + ": unavailable — check the key";
    if (!wallet.ready)
        return wallet.holder + ": not fetched yet";
    return "";
}

// One usage window row: label, percent used, remaining/entitlement, reset.
std::string wallet_window_row(const agent::WalletWindow& w, const std::string& unit) {
    std::string row = "  " + w.label;
    if (w.percent_used >= 0)
        row += "  " + std::to_string(static_cast<int>(w.percent_used)) + "% used";
    if (w.remaining >= 0 && w.entitlement >= 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "  %.2f/%.2f %s", w.remaining, w.entitlement, unit.c_str());
        row += buf;
    }
    if (!w.resets_at.empty())
        row += "  resets " + w.resets_at;
    return row;
}

} // namespace

void SlashDispatcher::cmd_get_wallet() {
    const auto wallet = tui_.plugin_runtime_.wallet();
    std::string line = std::string("provider wallet: ") + (wallet.enabled ? "on" : "off");
    if (const std::string why = wallet_unavailable_reason(wallet); !why.empty()) {
        tui_.append_line(P_STATUS, line + "  (" + why + ")");
        return;
    }

    const agent::WalletSnapshot& snapshot = wallet.snapshot;
    if (!snapshot.plan.empty())
        line += "  [" + snapshot.plan + "]";
    tui_.append_line(P_STATUS, line + "  " + wallet.holder);

    const std::string unit = snapshot.currency.empty() ? snapshot.unit : snapshot.currency;
    for (const auto& w : snapshot.windows)
        tui_.append_line(P_STATUS, wallet_window_row(w, unit));
    if (snapshot.credits_balance) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "  balance: %.2f %s", *snapshot.credits_balance,
                      unit.c_str());
        tui_.append_line(P_STATUS, buf);
    }
}

void SlashDispatcher::cmd_set_wallet(const std::string& val) {
    bool enabled;
    if (val == "on")
        enabled = true;
    else if (val == "off")
        enabled = false;
    else if (val == "toggle")
        enabled = !tui_.cfg_.wallet_enabled;
    else {
        tui_.append_line(P_STATUS, "usage: /set provider wallet on|off|toggle (got: " + val + ")");
        return;
    }
    tui_.cfg_.wallet_enabled = enabled;
    tui_.cfg_.save_global(agent::global_config_path());
    // Turning it on should show a number, not "not fetched yet".
    if (enabled)
        tui_.plugin_runtime_.request_wallet_refresh();
    tui_.append_line(P_STATUS, std::string("provider wallet ") + (enabled ? "on" : "off"));
}

void SlashDispatcher::show_plugin(const std::string& id) {
    if (!tui_.plugin_runtime_.has(id)) {
        tui_.append_line(P_STATUS, "unknown plugin: " + id);
        return;
    }
    const auto status = tui_.plugin_runtime_.status(id);
    tui_.append_line(P_STATUS, "plugin " + status.id + ": " + plugin_state_word(status.enabled) +
                                   " (" + status.category + ", " + status.tier + " v" +
                                   status.version + ")");
    if (!status.description.empty())
        tui_.append_line(P_STATUS, "  " + status.description);
    if (status.contributions.empty()) {
        tui_.append_line(P_STATUS, "  contributes nothing");
    }
    for (const auto& item : status.contributions) {
        tui_.append_line(P_STATUS, "  " + std::string(agent::capability_kind_name(item.kind)) +
                                       ": " + item.name);
    }
    // External plugins also carry a manifest: who wrote them, where they are
    // installed, and what went wrong when they did not load.
    const agent::PluginInfo* info = tui_.plugins_.find(id);
    if (!info)
        return;
    tui_.append_line(P_STATUS, "  " + info->manifest.name + " (" + info->manifest.author + ")");
    if (!info->manifest.url.empty())
        tui_.append_line(P_STATUS, "  url: " + info->manifest.url);
    if (!info->manifest.license.empty())
        tui_.append_line(P_STATUS, "  license: " + info->manifest.license);
    tui_.append_line(P_STATUS, "  dir: " + info->dir);
    tui_.append_line(P_STATUS, "  tools: " + std::to_string(info->manifest.tools.size()));
    if (!info->error.empty())
        tui_.append_line(P_STATUS, "  error: " + info->error);
}

namespace {

// " (removed 9 tool, 1 segment)" — what a disable actually took away, grouped
// by capability kind so the count is legible at a glance.
std::string removed_summary(const std::vector<agent::ExtensionItem>& items) {
    if (items.empty())
        return " (contributed nothing)";
    std::vector<std::pair<std::string, int>> counts;
    for (const auto& item : items) {
        const std::string kind = agent::capability_kind_name(item.kind);
        auto it = std::find_if(counts.begin(), counts.end(),
                               [&kind](const auto& c) { return c.first == kind; });
        if (it == counts.end())
            counts.emplace_back(kind, 1);
        else
            ++it->second;
    }
    std::string out = " (removed ";
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (i)
            out += ", ";
        out += std::to_string(counts[i].second) + " " + counts[i].first;
    }
    return out + ")";
}

} // namespace

void SlashDispatcher::set_plugin(const std::string& id, bool on) {
    if (!tui_.plugin_runtime_.has(id)) {
        tui_.append_line(P_STATUS, "unknown plugin: " + id);
        return;
    }
    const auto before = tui_.plugin_runtime_.status(id);
    if (before.enabled == on) {
        tui_.append_line(P_STATUS, "plugin " + id + (on ? " is already on" : " is already off"));
        return;
    }
    if (!tui_.plugin_runtime_.set_state(id, on)) {
        tui_.append_line(P_STATUS,
                         "plugin " + id + (on ? ": could not enable" : ": could not disable"));
        return;
    }
    // Say what a disable took away: losing the core tool set leaves an agent
    // that can read skills but cannot touch the filesystem, and that is worth
    // seeing at the moment it happens rather than when the next turn stalls.
    // (The registry is never empty: the agent always registers the skill tools,
    // so there is no "no tools at all" state to warn about.)
    tui_.append_line(P_STATUS, "plugin " + id + (on ? " on" : " off") +
                                   (on ? "" : removed_summary(before.contributions)));
    // A plugin may contribute a slash-command namespace: rebuild the tree so
    // its commands appear or disappear immediately, with no restart.
    refresh_completions();
    // What that change means for the set as a whole: a capability the harness
    // assumes is now unperformable, or two tools competing for one job. The
    // line above says what left; this says what it costs.
    report_toolset_audit();
}

void SlashDispatcher::report_toolset_audit() {
    for (const auto& finding : tui_.plugin_runtime_.audit()) {
        tui_.append_line(P_STATUS,
                         "warning (" + agent::to_string(finding.kind) + "): " + finding.message);
    }
}

void SlashDispatcher::cmd_provider_delete(const std::string& name) {
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /provider delete <name>");
        return;
    }
    const auto provider = tui_.providers_->find(name);
    if (!provider) {
        tui_.append_line(P_STATUS, name + ": unknown provider");
        return;
    }
    if (name == tui_.cfg_.provider_name) {
        tui_.append_line(P_STATUS,
                         "provider '" + name + "' is active — switch away before deleting it");
        return;
    }
    tui::ConfirmPanel confirm("Delete Provider", "Delete provider \"" + name + "\"?");
    if (!confirm.run()) {
        tui_.append_line(P_STATUS, "delete cancelled");
        return;
    }
    tui_.providers_->remove(name);
    refresh_provider_feed();
    tui_.append_line(P_STATUS, "deleted provider: " + name);
}

void SlashDispatcher::cmd_provider_test(const std::string& name) {
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /provider test <name>");
        return;
    }
    auto p = tui_.providers_->find(name);
    if (!p) {
        tui_.append_line(P_STATUS, name + ": unknown provider");
        return;
    }
    if (p->api_base.empty()) {
        tui_.append_line(P_STATUS, name + ": FAILED (no endpoint configured)");
        return;
    }
    tui_.append_line(P_STATUS, "testing " + name + "...");
    agent::Config pc;
    pc.api_base = p->api_base;
    pc.api_key = p->api_key;
    pc.flavor = p->flavor;
    agent::model_catalog_refresh_async(
        pc, tui_.ui_poster(), [this, name, pc](const agent::CatalogFetchReport& r) {
            const bool ok = r.fetched && !agent::list_model_info_cached(pc).empty();
            tui_.append_line(P_STATUS,
                             name + ": " + (ok ? "OK" : "FAILED (" + r.failure_reason() + ")"));
        });
}

void SlashDispatcher::cmd_session_load(const std::string& id) {
    if (id.empty()) {
        tui_.session_controller_->session_browser();
        return;
    }
    agent::Session sess;
    tui_.session_controller_->store().load(id, sess);
    if (sess.id.empty())
        tui_.append_line(P_STATUS, "session not found: " + id);
    else
        tui_.load_session(id);
}

void SlashDispatcher::cmd_session_delete(const std::string& id) {
    if (id.empty()) {
        tui_.append_line(P_STATUS, "usage: /session remove <id>");
        return;
    }
    tui_.session_controller_->store().remove(id);
    tui_.append_line(P_STATUS, "deleted session: " + id);
}

void SlashDispatcher::cmd_session_rename(const std::string& rest) {
    auto trim = [](const std::string& s) {
        size_t b = s.find_first_not_of(" \t");
        size_t e = s.find_last_not_of(" \t");
        return (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
    };
    size_t sp = rest.find(' ');
    std::string id = trim(sp == std::string::npos ? rest : rest.substr(0, sp));
    std::string title = sp == std::string::npos ? "" : trim(rest.substr(sp + 1));
    if (id.empty() || title.empty()) {
        tui_.append_line(P_STATUS, "usage: /session rename <id> <title>");
        return;
    }
    agent::Session sess;
    if (!tui_.session_controller_->store().load(id, sess)) {
        tui_.append_line(P_STATUS, "session not found: " + id);
        return;
    }
    sess.title = title;
    if (!tui_.session_controller_->store().save(sess))
        tui_.append_line(P_STATUS, "failed to rename session: " + id);
    else
        tui_.append_line(P_STATUS, "renamed session " + id + " to \"" + title + "\"");
}

void SlashDispatcher::cmd_files_ls(const std::string& rest) {
    namespace fs = std::filesystem;
    std::string path, err;
    if (!tui::confine_path(rest.empty() ? "." : rest, path, err)) {
        tui_.append_line(P_STATUS, "path denied: " + err);
        return;
    }
    fs::path p(path);
    if (!fs::exists(p)) {
        tui_.append_line(P_STATUS, "not found: " + path);
        return;
    }
    if (fs::is_directory(p)) {
        std::string out;
        for (const auto& e : fs::directory_iterator(p))
            out += e.path().filename().string() + "  ";
        if (out.empty())
            out = "(empty)";
        tui_.append_line(P_ASSISTANT, out);
    } else {
        tui_.append_line(P_ASSISTANT, p.filename().string());
    }
}

void SlashDispatcher::cmd_files_tree(const std::string& rest) {
    namespace fs = std::filesystem;
    std::string path, err;
    if (!tui::confine_path(rest.empty() ? "." : rest, path, err)) {
        tui_.append_line(P_STATUS, "path denied: " + err);
        return;
    }
    fs::path p(path);
    std::string out;
    if (fs::exists(p) && fs::is_directory(p)) {
        std::function<void(const fs::path&, int)> walk;
        walk = [&](const fs::path& dir, int depth) {
            if (depth > 3)
                return;
            for (const auto& e : fs::directory_iterator(dir)) {
                for (int i = 0; i < depth; ++i)
                    out += "  ";
                out += e.path().filename().string() + "\n";
                if (fs::is_directory(e))
                    walk(e.path(), depth + 1);
            }
        };
        walk(p, 0);
    }
    if (out.empty())
        out = "(empty)";
    tui_.append_line(P_ASSISTANT, out);
}

void SlashDispatcher::cmd_files_open(const std::string& rest) {
    namespace fs = std::filesystem;
    std::string path, err;
    if (!tui::confine_path(rest.empty() ? "." : rest, path, err)) {
        tui_.append_line(P_STATUS, "path denied: " + err);
        return;
    }
    fs::path p(path);
    if (!fs::exists(p) || fs::is_directory(p)) {
        tui_.append_line(P_STATUS, "not a file: " + path);
        return;
    }
    std::ifstream f(p);
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (content.size() > 4096)
        content.resize(4096);
    tui_.append_line(P_ASSISTANT, p.filename().string() + ":\n" + content);
}

void SlashDispatcher::cmd_files_find(const std::string& rest) {
    namespace fs = std::filesystem;
    std::string path, err;
    if (!tui::confine_path(rest.empty() ? "." : rest, path, err)) {
        tui_.append_line(P_STATUS, "path denied: " + err);
        return;
    }
    fs::path p(path);
    if (!fs::exists(p) || !fs::is_directory(p)) {
        tui_.append_line(P_STATUS, "not a directory: " + path);
        return;
    }
    for (const auto& e : fs::directory_iterator(p))
        tui_.append_line(P_ASSISTANT, e.path().filename().string());
}

void SlashDispatcher::cmd_system_exec(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system exec <command>");
        return;
    }
    // Route through JobService so the command is visible in /jobs, killable,
    // timeout-bounded, and output-capped — no untracked raw popen. The UI thread
    // starts it and returns; the output lands when the job finishes.
    tui_.run_command_async("exec", rest);
}

void SlashDispatcher::cmd_system_delete(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system delete <path>");
        return;
    }
    std::string resolved, err;
    if (!agent::Workspace::confine(rest, resolved, err)) {
        tui_.append_line(P_STATUS, "delete denied: " + err);
        return;
    }
    std::error_code ec;
    std::filesystem::remove_all(resolved, ec);
    tui_.append_line(P_STATUS, ec ? ("delete failed: " + ec.message()) : ("deleted: " + rest));
}

void SlashDispatcher::cmd_system_rmdir(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system rmdir <path>");
        return;
    }
    std::string resolved, err;
    if (!agent::Workspace::confine(rest, resolved, err)) {
        tui_.append_line(P_STATUS, "rmdir denied: " + err);
        return;
    }
    std::error_code ec;
    std::filesystem::remove(resolved, ec);
    tui_.append_line(P_STATUS, ec ? ("rmdir failed: " + ec.message()) : ("removed dir: " + rest));
}

void SlashDispatcher::cmd_system_mkdir(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system mkdir <path>");
        return;
    }
    std::string resolved, err;
    if (!agent::Workspace::confine(rest, resolved, err)) {
        tui_.append_line(P_STATUS, "mkdir denied: " + err);
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(resolved, ec);
    tui_.append_line(P_STATUS, ec ? ("mkdir failed: " + ec.message()) : ("created: " + rest));
}

void SlashDispatcher::cmd_system_mv(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system mv <src> <dst>");
        return;
    }
    size_t sp = rest.find(' ');
    if (sp == std::string::npos) {
        tui_.append_line(P_STATUS, "usage: /system mv <src> <dst>");
        return;
    }
    std::string src, dst, err;
    if (!agent::Workspace::confine(rest.substr(0, sp), src, err) ||
        !agent::Workspace::confine(rest.substr(sp + 1), dst, err)) {
        tui_.append_line(P_STATUS, "mv denied: " + err);
        return;
    }
    std::error_code ec;
    std::filesystem::rename(src, dst, ec);
    tui_.append_line(P_STATUS, ec ? ("mv failed: " + ec.message()) : "moved");
}

void SlashDispatcher::cmd_system_cp(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system cp <src> <dst>");
        return;
    }
    size_t sp = rest.find(' ');
    if (sp == std::string::npos) {
        tui_.append_line(P_STATUS, "usage: /system cp <src> <dst>");
        return;
    }
    std::string src, dst, err;
    if (!agent::Workspace::confine(rest.substr(0, sp), src, err) ||
        !agent::Workspace::confine(rest.substr(sp + 1), dst, err)) {
        tui_.append_line(P_STATUS, "cp denied: " + err);
        return;
    }
    std::error_code ec;
    std::filesystem::copy(src, dst, std::filesystem::copy_options::recursive, ec);
    tui_.append_line(P_STATUS, ec ? ("cp failed: " + ec.message()) : "copied");
}

void SlashDispatcher::cmd_system_info(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system info <path>");
        return;
    }
    std::string resolved, err;
    if (!agent::Workspace::confine(rest, resolved, err)) {
        tui_.append_line(P_STATUS, "info denied: " + err);
        return;
    }
    std::error_code ec;
    auto st = std::filesystem::status(resolved, ec);
    if (ec) {
        tui_.append_line(P_STATUS, "info failed: " + ec.message());
        return;
    }
    tui_.append_line(P_STATUS, rest + ": " + (std::filesystem::is_directory(st) ? "dir" : "file"));
}

void SlashDispatcher::cmd_system_ps() {
    // -axo is accepted by GNU and BSD ps alike; --no-headers is GNU-only and
    // made /system ps fail on macOS.
    tui_.run_command_async("ps", "ps -axo pid,comm | head -20");
}

void SlashDispatcher::cmd_system_kill(const std::string& rest) {
    if (rest.empty()) {
        tui_.append_line(P_STATUS, "usage: /system kill <pid>");
        return;
    }
    auto pid = static_cast<pid_t>(std::atoi(rest.c_str()));
    if (pid <= 0) {
        tui_.append_line(P_STATUS, "invalid pid: " + rest);
        return;
    }
    tui_.append_line(P_STATUS, kill(pid, SIGKILL) == 0 ? ("killed " + rest) : "kill failed");
}

void SlashDispatcher::cmd_system_df() {
    // The workspace's own filesystem, not every mount: macOS CI has dozens of
    // simulator volumes, and enumerating them made the command outlive the
    // journey's window.
    tui_.run_command_async("df", "df -h . | head -10");
}

void SlashDispatcher::cmd_system_uptime() {
    tui_.run_command_async("uptime", "uptime");
}

void SlashDispatcher::cmd_system_uname() {
    tui_.run_command_async("uname", "uname -a");
}

namespace {

struct WorkItem {
    std::string kind;
    std::string id;
    std::string label;
    std::string project;
    std::size_t window_index = 0;
};

std::vector<WorkItem> collect_work_items(tui::WindowManager& windows, agent::TaskService& tasks) {
    std::vector<WorkItem> items;
    const auto& all = windows.all();
    for (std::size_t i = 0; i < all.size(); ++i) {
        const tui::Window& w = *all[i];
        if (w.kind == tui::Window::Kind::Resource || w.welcome_art)
            continue;
        const std::string project =
            w.project_root.empty() ? agent::Workspace::project_root() : w.project_root;
        items.push_back({"session", std::to_string(w.id), w.title, project, i});
    }
    for (const auto& task : tasks.list(windows.win().owner_id)) {
        const std::string project = task.owner.project_root.empty()
                                        ? agent::Workspace::process_project_root()
                                        : task.owner.project_root;
        items.push_back({"task", task.id, agent::format_task_row(task), project, 0});
    }
    return items;
}

std::string work_label(const WorkItem& item) {
    const std::string project = item.project.empty() ? "" : "  [" + item.project + "]";
    if (item.kind == "research")
        return "research  " + item.label;
    if (item.kind == "session")
        return "session  " + item.label + project;
    return "task     " + item.label + project;
}

} // namespace

namespace {

void print_command_list(const std::vector<palette::Command>& commands,
                        const std::function<void(const std::string&)>& out) {
    size_t width = 0;
    for (const auto& c : commands)
        width = std::max(width, palette::usage(c).size());
    for (const auto& c : commands) {
        std::string usage_line = palette::usage(c);
        usage_line.append(width - usage_line.size() + 2, ' ');
        std::string line = "  " + usage_line + c.help;
        if (!c.short_name.empty())
            line += "  (/" + c.short_name + ")";
        out(line);
    }
    std::string shortcuts;
    for (const auto& c : commands) {
        if (c.short_name.empty())
            continue;
        if (!shortcuts.empty())
            shortcuts += "  ";
        shortcuts += "/" + c.short_name + "=" + c.name;
    }
    if (!shortcuts.empty())
        out("Shortcuts: " + shortcuts);
    out("Glued paths: /wc = /window close, /sl = /session list");
}

} // namespace

namespace {

bool work_in_section(const WorkItem& item, int section) {
    if (section == 0)
        return true;
    if (section == 1)
        return item.kind == "session";
    return item.kind == (section == 2 ? "task" : "research");
}

std::vector<WorkItem> visible_work(const std::vector<WorkItem>& items, int section,
                                   const std::string& filter) {
    std::vector<WorkItem> out;
    for (const auto& item : items) {
        if (!work_in_section(item, section))
            continue;
        if (!filter.empty() && !tui::drawer_row_matches(work_label(item), filter))
            continue;
        out.push_back(item);
    }
    return out;
}

std::string work_key(const WorkItem& item) {
    return item.kind + ":" + item.id;
}

struct WorkBoardState {
    std::vector<WorkItem> all;
    std::vector<WorkItem> items;
    int section = 0;
    int sel = 0;
    std::string filter;
    std::string selected_key;
    bool filtering = false;

    void sync(std::vector<WorkItem> fresh, const StudyRows& studies) {
        all = std::move(fresh);
        for (const auto& study : studies)
            all.push_back({"research", study.first, study.second, {}});
        select();
    }

    void select() {
        items = visible_work(all, section, filter);
        if (!selected_key.empty()) {
            sel = 0;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (work_key(items[i]) == selected_key) {
                    sel = static_cast<int>(i);
                    break;
                }
            }
        }
        if (items.empty())
            sel = 0;
        else
            sel = std::min(std::max(0, sel), static_cast<int>(items.size()) - 1);
        selected_key = current() ? work_key(*current()) : "";
    }

    const WorkItem* current() const {
        return items.empty() ? nullptr : &items[static_cast<std::size_t>(sel)];
    }

    void cycle(int delta) {
        section = (section + delta + 4) % 4;
        sel = 0;
        selected_key.clear();
    }

    void move(int delta) {
        selected_key.clear();
        sel = std::max(0, sel + delta);
    }
};

bool work_board_filter_key(int ch, WorkBoardState& state) {
    if (ch == 27 || ch == '\n' || ch == '\r' || ch == keys::kEnter) {
        state.filtering = false;
    } else if (ch == 127 || ch == keys::kBackspace) {
        if (!state.filter.empty())
            state.filter.pop_back();
    } else if (ch >= 32 && ch <= 126) {
        state.filter.push_back(static_cast<char>(ch));
    }
    return true;
}

bool work_board_nav_key(int ch, WorkBoardState& state) {
    switch (ch) {
    case '\t':
        state.cycle(1);
        return true;
    case keys::kBtab:
        state.cycle(-1);
        return true;
    case keys::kUp:
        state.move(-1);
        return true;
    case keys::kDown:
        state.move(1);
        return true;
    case keys::kPPage:
        state.move(-10);
        return true;
    case keys::kNPage:
        state.move(10);
        return true;
    case '/':
        state.filtering = true;
        state.filter.clear();
        return true;
    default:
        return false;
    }
}

enum class WorkBoardAction { None, Close, Open, Stop, NewSession };

WorkBoardAction work_board_command_key(int ch, const WorkBoardState& state) {
    switch (ch) {
    case 27:
        return WorkBoardAction::Close;
    case '\n':
    case '\r':
    case keys::kEnter:
    case 'a':
    case 'r':
        return state.current() ? WorkBoardAction::Open : WorkBoardAction::None;
    case 'x': {
        const WorkItem* item = state.current();
        return item && (item->kind == "job" || item->kind == "watch") ? WorkBoardAction::Stop
                                                                      : WorkBoardAction::None;
    }
    case 'n':
        return WorkBoardAction::NewSession;
    default:
        return WorkBoardAction::None;
    }
}

} // namespace

namespace {

ScreenView work_board_view(const WorkBoardState& state) {
    ScreenView view;
    view.title = "Work";
    view.footer = "Enter: open   a: attach   x: cancel   Tab: section   /: filter   Esc: close";
    view.header = std::string(state.section == 0 ? "[" : " ") + "All" +
                  (state.section == 0 ? "]" : " ") + "  " +
                  (state.section == 1 ? "[Sessions]" : " Sessions ") + "  " +
                  (state.section == 2 ? "[Tasks]" : " Tasks ") + "  " +
                  (state.section == 3 ? "[Research]" : " Research ");
    if (state.section == 3 || (state.current() && state.current()->kind == "research"))
        view.footer = "Enter inspect   R refresh   Tab section   / filter   Esc close";
    for (std::size_t i = 0; i < state.items.size(); ++i)
        view.rows.push_back({work_label(state.items[i]), static_cast<int>(i) == state.sel, false});
    if (view.rows.empty())
        view.rows.push_back(
            {state.section == 3 && state.filter.empty()
                 ? "No studies in this project. Start one with amber-cli --research start."
                 : "(no matching work)",
             false, false});
    view.filter = state.filter;
    view.filter_cursor = static_cast<int>(state.filter.size());
    view.show_filter = true;
    return view;
}

WorkBoardAction work_board_step(int ch, WorkBoardState& state) {
    if (state.filtering) {
        work_board_filter_key(ch, state);
        return WorkBoardAction::None;
    }
    if (work_board_nav_key(ch, state))
        return WorkBoardAction::None;
    return work_board_command_key(ch, state);
}

class WorkBoard {
public:
    WorkBoard(WindowManager& windows, agent::TaskService& tasks)
        : windows_(windows), tasks_(tasks), research_(workspace(windows.win())) {
        sync();
    }

    WorkBoardAction run() {
        ScreenHost host;
        WorkBoardAction action = WorkBoardAction::None;
        host.run(
            [&](Size size) {
                if (research_.opened())
                    return research_.paint(size);
                auto view = work_board_view(state_);
                return paint_work(view, size, state_.sel);
            },
            [&](int ch) {
                action = step(ch);
                return action != WorkBoardAction::None;
            },
            250,
            [&] {
                if (!research_.opened())
                    sync();
            });
        return action;
    }
    const WorkItem* current() const { return state_.current(); }

private:
    static ResearchWorkspace workspace(const Window& window) {
        const auto project =
            window.project_root.empty() ? agent::Workspace::project_root() : window.project_root;
        return {agent::Workspace::state_dir_for(project) + "/research", project};
    }
    void sync() { state_.sync(collect_work_items(windows_, tasks_), research_.studies()); }
    WorkBoardAction step(int ch) {
        if (research_.key(ch)) {
            if (!research_.opened())
                sync();
            return WorkBoardAction::None;
        }
        if (ch == 'R' && !state_.filtering) {
            research_.refresh();
            sync();
            return WorkBoardAction::None;
        }
        const auto action = work_board_step(ch, state_);
        if (action == WorkBoardAction::Open && current()->kind == "research") {
            research_.open(current()->id);
            return WorkBoardAction::None;
        }
        if (action == WorkBoardAction::None)
            state_.select();
        return action;
    }
    WindowManager& windows_;
    agent::TaskService& tasks_;
    WorkBoardState state_;
    ResearchWorkspace research_;
};
} // namespace

void SlashDispatcher::cmd_work_board() {
    WorkBoard board(*tui_.window_manager_, *tui_.tasks_);
    const auto action = board.run();
    if (action == WorkBoardAction::NewSession)
        tui_.new_window("chat");
    if (action == WorkBoardAction::Open || action == WorkBoardAction::Stop) {
        const auto& item = *board.current();
        apply_work_item(item.kind, item.id, item.window_index);
    }
    tui_.draw();
}

void SlashDispatcher::cmd_usage_show() {
    std::vector<std::pair<std::string, agent::UsageTotals>> windows;
    for (const auto& window : tui_.window_manager_->all())
        if (window->kind == tui::Window::Kind::Chat)
            windows.emplace_back(window->title, window->usage);
    tui_.append_line(P_STATUS, "usage - session tree");
    for (const auto& line : tui::usage_report_lines(tui_.win().ledger, tui_.tasks_->all(), windows))
        tui_.append_line(P_STATUS, "  " + line);
    tui_.draw();
}

void SlashDispatcher::cmd_usage_reset() {
    tui_.win().ledger.reset();
    tui_.win().usage = tui_.win().ledger.tree();
    tui_.append_line(P_STATUS, "usage: session tree reset");
    tui_.draw();
}

void SlashDispatcher::open_resource(const std::string& kind, const std::string& id) {
    if (kind.empty() || id.empty()) {
        tui_.append_line(P_STATUS, "usage: /window attach <task|job|agent|watch> <id>");
        return;
    }
    if (!tui_.window_manager_->focus_resource(kind, id))
        tui_.window_manager_->new_resource_window(kind, id, kind + " " + id);
    // Explicit attachment takes ownership even if the viewer already existed.
    tui_.win().automatic_viewer = false;
    tui_.win().review_pending = false;
    tui_.refresh_active_resource();
    tui_.draw();
}

void SlashDispatcher::apply_work_item(const std::string& kind, const std::string& id,
                                      std::size_t window_index) {
    if (kind == "session") {
        tui_.switch_to(window_index);
        return;
    }
    const int action = menu_select(kind + " " + id, {"open viewer", "cancel"});
    if (action == 0) {
        open_resource(kind, id);
        return;
    }
    if (action == 1) {
        cmd_tasks_cancel(id);
        tui_.draw();
    }
}

void SlashDispatcher::cmd_project_list() {
    tui_.banner("Open projects:");
    for (const auto& window : tui_.window_manager_->all()) {
        if (window->kind == Window::Kind::Resource)
            continue;
        const std::string root =
            window->project_root.empty() ? agent::Workspace::project_root() : window->project_root;
        tui_.append_line(P_STATUS, "  " + window->title + "  ->  " + root);
    }
}

void SlashDispatcher::cmd_project_open(const std::string& args) {
    if (args.empty()) {
        tui_.append_line(P_STATUS,
                         "usage: /project open <path> [--worktree <name>] [--no-worktree]");
        return;
    }
    const std::size_t sp = args.find(' ');
    const std::string path = sp == std::string::npos ? args : args.substr(0, sp);
    bool prepare_workspace = tui_.cfg_.worktree_auto;
    std::string worktree_name;
    if (sp != std::string::npos) {
        const std::string flags = args.substr(sp + 1);
        if (flags == "--no-worktree") {
            prepare_workspace = false;
        } else if (flags.rfind("--worktree ", 0) == 0) {
            prepare_workspace = true;
            worktree_name = flags.substr(11);
        } else if (!flags.empty()) {
            tui_.append_line(P_STATUS, "usage: /project open <path> [--worktree <name>] "
                                       "[--no-worktree]");
            return;
        }
    }
    std::error_code ec;
    std::filesystem::path requested(path);
    if (requested.is_relative())
        requested = std::filesystem::absolute(requested, ec);
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(requested, ec);
    const std::string root = (ec ? requested : canonical).generic_string();
    if (!std::filesystem::is_directory(root, ec)) {
        tui_.append_line(P_STATUS, "project: not a directory: " + root);
        return;
    }
    Window& w = tui_.new_window("project", prepare_workspace, worktree_name, root);
    w.title = std::filesystem::path(root).filename().string();
    // The project may pin a profile in one line; the new window is active, so
    // the switch lands on the connection its first turn uses.
    profile_surface_.switch_project(root);
    tui_.append_line(P_STATUS, "project opened: " + root);
    tui_.draw();
}

void SlashDispatcher::cmd_project_show() {
    const std::string root = tui_.win().project_root.empty() ? agent::Workspace::project_root()
                                                             : tui_.win().project_root;
    tui_.append_line(P_STATUS, "project: " + root);
}

void SlashDispatcher::cmd_project_close() {
    if (tui_.win().kind == Window::Kind::Resource) {
        tui_.append_line(P_STATUS, "project close: active window is a resource viewer");
        return;
    }
    tui_.close_window();
}

void SlashDispatcher::cmd_help(const std::string& arg) {
    if (arg.empty()) {
        tui_.banner("Slash commands (type /help <command> for detail):");
        print_command_list(commands(),
                           [this](const std::string& line) { tui_.append_line(P_STATUS, line); });
        tui_.append_line(P_STATUS, "");
        tui_.append_line(P_STATUS,
                         "Keys:  Enter/Ctrl-G send   PgUp/PgDn scroll   Ctrl+P/N history");
        tui_.append_line(P_STATUS, "       Ctrl-N new window   Ctrl-W close   Alt+1..9 switch");
        tui_.append_line(P_STATUS, "       Ctrl-C quit");
        tui_.append_line(P_STATUS, "Type '/' to open the command drawer (filter, Tab, Enter).");
        tui_.draw();
        return;
    }
    std::string name = arg;
    if (!name.empty() && name[0] == '/')
        name = name.substr(1);
    const Command* c = find_command(name);
    if (!c) {
        tui_.append_line(P_STATUS, "no such command: /" + name);
        return;
    }
    tui_.banner(usage(*c));
    tui_.append_line(P_STATUS, "  " + c->help);
    if (!c->aliases.empty()) {
        std::string al = "  aliases:";
        for (const auto& a : c->aliases)
            al += " /" + a;
        tui_.append_line(P_STATUS, al);
    }
    tui_.draw();
}

// /set worktree: whether a new window prepares its own git worktree. Kept as a
// tree node rather than a hardcoded command check, like every other setting.
void SlashDispatcher::cmd_set_worktree(const std::string& val) {
    if (!valid_toggle(val)) {
        tui_.append_line(P_STATUS, "usage: /set worktree on|off|toggle (got: " + val + ")");
        return;
    }
    const bool on = parse_toggle(val, tui_.cfg_.worktree_auto);
    tui_.cfg_.worktree_auto = on;
    tui_.append_line(P_STATUS, std::string("worktree: ") + (on ? "on" : "off") +
                                   (on ? " \u2014 a new window prepares its own working copy"
                                       : " \u2014 new windows work in the project root"));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    // The setting is the default for NEW windows, but turning it off is also
    // the user's request for THIS one to stop sitting in a worktree. Ask, with
    // the full leave flow (cancel, stash, branch) rather than yanking the
    // directory out from under uncommitted work.
    if (!on && !tui_.win().worktree.empty())
        tui_.leave_window_workspace(tui_.win());
    tui_.draw();
}

void SlashDispatcher::cmd_get_worktree() {
    tui_.append_line(P_STATUS,
                     std::string("worktree: ") + (tui_.cfg_.worktree_auto ? "on" : "off"));
}

void SlashDispatcher::refresh_worktree_feed() {
    tui_.refresh_worktree_feed();
}

// Parse "new [name] [at <ref>]". The optional name and the optional ref may
// appear in either order, but only one of each; anything else is a usage error.
bool SlashDispatcher::parse_worktree_new_arg(const std::string& arg, std::string& name,
                                             std::string& ref) {
    ref = "HEAD";
    for (const auto& word : split_words(arg)) {
        if (word == "at") {
            ref.clear(); // the next word is the ref; a missing one is caught below
        } else if (ref.empty()) {
            ref = word;
        } else if (name.empty()) {
            name = word;
        } else {
            tui_.append_line(P_STATUS, "usage: /worktree new [name] [at <ref>]");
            return false;
        }
    }
    if (ref.empty()) {
        tui_.append_line(P_STATUS, "usage: /worktree new [name] [at <ref>]");
        return false;
    }
    return true;
}

// A name is the directory under the shared worktree base; validate it and
// refuse a registry collision. Omitting the name derives one from the window.
bool SlashDispatcher::resolve_worktree_name(const Window& w, const std::string& requested,
                                            std::string& name) {
    name = requested.empty() ? "w" + std::to_string(w.id) : requested;
    if (!agent::valid_worktree_name(name)) {
        tui_.append_line(P_STATUS, "worktree: invalid name: " + name);
        return false;
    }
    const auto entries = agent::load_worktrees(agent::Workspace::state_dir());
    const bool taken = std::any_of(entries.begin(), entries.end(),
                                   [&](const auto& entry) { return entry.name == name; });
    if (taken) {
        std::string message = "worktree: ";
        message += name;
        message += " already exists - attach it with /worktree attach ";
        message += name;
        tui_.append_line(P_STATUS, message);
        return false;
    }
    return true;
}

// Create the directory and its registry row, but leave the active window
// alone. Attaching is a separate step, so a failed create cannot park the
// workspace the window is already using.
bool SlashDispatcher::create_worktree_record(const std::string& name, const std::string& path,
                                             const std::string& base) {
    const std::string project = agent::Workspace::project_root();
    std::string err;
    if (!agent::create_worktree(project, path, base, err)) {
        tui_.append_line(P_STATUS, "worktree: could not create " + path + " - " + err);
        return false;
    }
    if (!agent::registry_add(agent::Workspace::state_dir(),
                             agent::make_worktree_entry(name, path, base, "")))
        tui_.append_line(P_STATUS, "warning: the workspace registry could not be written");
    return true;
}

// /worktree new [name] [at <ref>]: create a detached worktree and attach it.
void SlashDispatcher::cmd_worktree_new(const std::string& arg) {
    if (busy_reject("worktree"))
        return;
    std::string name;
    std::string ref;
    if (!parse_worktree_new_arg(arg, name, ref))
        return;
    const std::string project = agent::Workspace::project_root();
    if (!agent::is_git_repo(project)) {
        tui_.append_line(P_STATUS, "worktree: " + project + " is not a git repository");
        return;
    }
    const std::string base = agent::git_resolve_commit(project, ref);
    if (base.empty()) {
        tui_.append_line(P_STATUS, "worktree: unknown ref: " + ref);
        return;
    }
    Window& w = tui_.win();
    if (!resolve_worktree_name(w, name, name))
        return;
    const std::string path = agent::worktree_base_dir(project) + "/" + name;
    if (!create_worktree_record(name, path, base))
        return;
    const auto entries = agent::load_worktrees(agent::Workspace::state_dir());
    const auto found = std::find_if(entries.begin(), entries.end(),
                                    [&](const agent::WorktreeEntry& e) { return e.name == name; });
    if (found == entries.end()) {
        tui_.append_line(P_STATUS,
                         "worktree: created " + path + " but its registry row is missing");
        return;
    }
    // Only now, with the new directory safely on disk, release the window from
    // its previous workspace and claim the new one.
    if (!attach_workspace_to(w, *found, tui_.worktree_claim(w)))
        return;
    tui_.append_line(P_STATUS, "worktree: created " + name + " at " + path + " from " + ref +
                                   " - detached; create a branch before the first commit");
    refresh_worktree_feed();
    tui_.draw();
}

// Whether the active window may claim this workspace. Everything that can
// refuse is here, so the handler below only has to act.
bool SlashDispatcher::workspace_attachable(const agent::WorktreeEntry& entry,
                                           const agent::WorktreeStatus& status, const Window& w,
                                           const std::string& claim) {
    if (!status.exists) {
        tui_.append_line(P_STATUS,
                         "worktree: " + entry.name + " directory is gone (try /worktree prune)");
        return false;
    }
    if (status.live && entry.session_id != claim) {
        tui_.append_line(P_STATUS, "worktree: " + entry.name + " is in use by another window (" +
                                       status.owner + ")");
        return false;
    }
    if (w.worktree == entry.name) {
        tui_.append_line(P_STATUS,
                         "worktree: " + entry.name + " is already attached to this window");
        return false;
    }
    return true;
}

bool SlashDispatcher::attach_workspace_to(Window& w, const agent::WorktreeEntry& entry,
                                          const std::string& claim) {
    if (!w.worktree.empty()) {
        const std::string previous = w.worktree;
        tui_.detach_window_from_workspace(w, /*park=*/true);
        tui_.append_line(P_STATUS, "worktree: parked " + previous);
    }
    std::string err;
    if (!agent::claim_worktree(agent::Workspace::state_dir(), entry.name, claim,
                               tui_.live_worktree_claims(), err)) {
        tui_.append_line(P_STATUS, "worktree: could not attach " + entry.name + " - " + err);
        return false;
    }
    w.root = entry.path;
    w.worktree = entry.name;
    w.base_oid = entry.base_oid;
    if (w.agent)
        w.agent->set_workspace_root(entry.path);
    tui_.session_controller_->save_window_sessions();
    tui_.session_controller_->save_workspace_now();
    return true;
}

// /worktree attach <name>: claim an existing workspace for this window.
void SlashDispatcher::cmd_worktree_attach(const std::string& name) {
    if (busy_reject("worktree"))
        return;
    const std::string state = agent::Workspace::state_dir();
    const std::string project = agent::Workspace::project_root();
    const auto entries = agent::load_worktrees(state);
    if (name.empty()) {
        std::string names;
        for (const auto& e : entries)
            names += (names.empty() ? "" : " ") + e.name;
        tui_.append_line(P_STATUS, "usage: /worktree attach <name>" +
                                       (names.empty() ? std::string(" - no workspaces")
                                                      : " - available: " + names));
        return;
    }
    const auto found = std::find_if(entries.begin(), entries.end(),
                                    [&](const agent::WorktreeEntry& e) { return e.name == name; });
    if (found == entries.end()) {
        tui_.append_line(P_STATUS,
                         "worktree: no workspace named " + name + " (try /worktree list)");
        return;
    }
    Window& w = tui_.win();
    const std::string claim = tui_.worktree_claim(w);
    const agent::WorktreeStatus status = agent::worktree_status(
        project, *found, tui_.live_worktree_claims(), tui_.live_worktree_paths());
    if (!workspace_attachable(*found, status, w, claim))
        return;
    if (!attach_workspace_to(w, *found, claim))
        return;
    tui_.append_line(P_STATUS, "worktree: attached " + name + " at " + found->path + " (" +
                                   status.branch + ")");
    refresh_worktree_feed();
    tui_.draw();
}

void SlashDispatcher::cmd_worktree_detach() {
    if (busy_reject("worktree"))
        return;
    Window& w = tui_.win();
    if (w.worktree.empty()) {
        tui_.append_line(P_STATUS, "worktree: this window has none (it works in the project root)");
        return;
    }
    const std::string name = w.worktree;
    tui_.detach_window_from_workspace(w, /*park=*/true);
    tui_.append_line(P_STATUS, "worktree: detached; " + name +
                                   " parked (attach it again with /worktree attach " + name + ")");
    refresh_worktree_feed();
    tui_.draw();
}

// /worktree remove <name>: remove an unclaimed workspace when nothing is lost.
void SlashDispatcher::cmd_worktree_remove(const std::string& name) {
    const std::string state = agent::Workspace::state_dir();
    const std::string project = agent::Workspace::project_root();
    const auto entries = agent::load_worktrees(state);
    if (name.empty()) {
        std::string names;
        for (const auto& e : entries)
            names += (names.empty() ? "" : " ") + e.name;
        tui_.append_line(P_STATUS, "usage: /worktree remove <name>" +
                                       (names.empty() ? std::string(" - no workspaces")
                                                      : " - available: " + names));
        return;
    }
    const auto found = std::find_if(entries.begin(), entries.end(),
                                    [&](const agent::WorktreeEntry& e) { return e.name == name; });
    if (found == entries.end()) {
        tui_.append_line(P_STATUS, "worktree: no workspace named " + name);
        return;
    }
    const agent::WorktreeStatus status = agent::worktree_status(
        project, *found, tui_.live_worktree_claims(), tui_.live_worktree_paths());
    if (status.live) {
        tui_.append_line(P_STATUS, "worktree: " + name +
                                       " is in use; leave it from its window first "
                                       "(/worktree detach or /set worktree off)");
        return;
    }
    tui_.append_line(P_STATUS, agent::release_workspace(project, state, found->name, found->path));
    refresh_worktree_feed();
    tui_.draw();
}

void SlashDispatcher::cmd_worktree_status() {
    Window& w = tui_.win();
    const std::string project = agent::Workspace::project_root();
    if (w.worktree.empty() && w.root.empty()) {
        tui_.append_line(P_STATUS, "worktree: none - this window works in " + project);
        return;
    }
    const auto entries = agent::load_worktrees(agent::Workspace::state_dir());
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&](const agent::WorktreeEntry& e) {
            return (!w.worktree.empty() && e.name == w.worktree) ||
                   (!w.root.empty() && e.path == w.root);
        });
    if (found == entries.end()) {
        tui_.append_line(P_STATUS, "worktree: " + (w.worktree.empty() ? w.root : w.worktree) +
                                       " at " + w.root + " (not in the registry)");
        return;
    }
    const agent::WorktreeStatus status = agent::worktree_status(
        project, *found, tui_.live_worktree_claims(), tui_.live_worktree_paths());
    tui_.append_line(P_STATUS,
                     "worktree: " + status.name + " (" + worktree_state_label(status.state) + ")");
    tui_.append_line(P_STATUS, "  path: " + status.path);
    std::string branch = status.branch;
    if (!status.head_oid.empty())
        branch += " (" + status.head_oid.substr(0, 12) + ")";
    tui_.append_line(P_STATUS, "  branch: " + branch);
    tui_.append_line(P_STATUS, std::string("  tree: ") + (status.dirty ? status.problem : "clean"));
    tui_.append_line(P_STATUS,
                     std::string("  commits: ") +
                         (status.reachable ? "reachable from a ref" : "reachable from no ref"));
    if (!status.owner.empty())
        tui_.append_line(P_STATUS, "  owner: " + status.owner);
}

void SlashDispatcher::cmd_worktree_list() {
    const std::string project = agent::Workspace::project_root();
    const auto entries = agent::load_worktrees(agent::Workspace::state_dir());
    if (entries.empty()) {
        tui_.append_line(P_STATUS, "worktree: none in this project");
        return;
    }
    const auto statuses = agent::worktree_statuses(project, entries, tui_.live_worktree_claims(),
                                                   tui_.live_worktree_paths());
    for (const auto& s : statuses) {
        std::string line = "  " + s.name + "  " + worktree_state_label(s.state) + "  " + s.branch;
        if (!s.head_oid.empty())
            line += " (" + s.head_oid.substr(0, 8) + ")";
        line += "  " + s.path;
        if (!s.problem.empty())
            line += "  - " + s.problem;
        else if (!s.owner.empty())
            line += "  - " + s.owner;
        tui_.append_line(P_STATUS, line);
    }
}

void SlashDispatcher::cmd_worktree_prune() {
    const std::string project = agent::Workspace::project_root();
    const auto removed = agent::prune_registry(project, agent::Workspace::state_dir());
    if (removed.empty()) {
        tui_.append_line(P_STATUS, "worktree: nothing to prune");
        return;
    }
    std::string names;
    for (const auto& name : removed)
        names += (names.empty() ? "" : " ") + name;
    tui_.append_line(P_STATUS, "worktree: dropped registry entries: " + names);
    refresh_worktree_feed();
    tui_.draw();
}

void SlashDispatcher::cmd_worktree_main() {
    if (tui_.win().worktree.empty()) {
        tui_.append_line(P_STATUS, "worktree: this window is already at the project root");
        return;
    }
    tui_.leave_window_workspace(tui_.win());
}

void SlashDispatcher::cmd_worktree(const std::string& arg) {
    if (!arg.empty())
        tui_.append_line(P_STATUS,
                         "usage: /worktree new [name] [at <ref>] | attach <name> | detach | "
                         "remove <name> | show | list | prune | main");
    cmd_worktree_list();
}

void SlashDispatcher::cmd_window_new(bool noworkdir, const std::string& name) {
    tui_.new_window("chat", /*prepare_workspace=*/!noworkdir, name);
    tui_.draw();
}
// /session reset: drop the conversation and every piece of per-turn state the
// window cached about it. Extracted from register_core_session_actions, where the
// inline lambda made the action list unreadable at 40 NLOC -- exactly at the cap.
void SlashDispatcher::cmd_session_reset() {
    if (tui_.win().agent) {
        tui_.win().agent->set_context({});
        tui_.win().agent->policy().clear_session();
    }
    tui_.win().stream_buf.clear();
    tui_.win().stream_ts.clear();
    tui_.win().reason.begin();
    tui_.win().scroll_top = 0;
    tui_.win().ctx_used.store(-1);
    tui_.win().ctx_estimate = 0;
    tui_.win().live_ctx_offset = 0;
    tui_.append_line(P_STATUS, "conversation cleared \u2014 next message starts fresh");
    tui_.render_engine_->set_drawer_open(false);
    tui_.draw();
}

void SlashDispatcher::cmd_window_list() {
    std::string s = "windows:";
    for (size_t i = 0; i < tui_.window_manager_->all().size(); ++i)
        s += " " + std::to_string(i + 1) + ":" + tui_.window_manager_->all()[i]->title +
             (i == tui_.window_manager_->active() ? "*" : "");
    tui_.append_line(P_STATUS, s);
}
void SlashDispatcher::cmd_window_rename(const std::string& name) {
    if (name.empty()) {
        tui_.append_line(P_STATUS, "usage: /window rename <name>");
        return;
    }
    tui_.win().title = name;
    tui_.append_line(P_STATUS, "renamed window to " + tui_.win().title);
    tui_.draw();
}
void SlashDispatcher::cmd_window_set(const std::string& arg) {
    if (arg.empty()) {
        tui_.append_line(P_STATUS, "usage: /window set <number>");
        return;
    }
    try {
        auto n = static_cast<size_t>(std::stoul(arg));
        auto r = tui_.window_ops_->set_window(n);
        if (r.ok)
            tui_.append_line(P_STATUS, "switched to window " + std::to_string(n));
        else
            tui_.append_line(P_STATUS, r.msg);
    } catch (const std::exception&) {
        tui_.append_line(P_STATUS, "usage: /window set <number> (got: " + arg + ")");
    }
}

void SlashDispatcher::cmd_compress(const std::string&) {
    auto& w = tui_.win();
    if (!w.agent) {
        tui_.append_line(P_STATUS, "no active session to compress");
        return;
    }
    if (tui_.runs_.busy(w.id)) {
        tui_.append_line(P_STATUS, "compress: agent is busy");
        return;
    }
    tui_.append_line(P_STATUS, "compressing...");
    w.state = agent::RunState::Waiting;
    Window* my_win = &w;
    size_t my_id = w.id;
    tui_.compress_worker(*my_win, my_id);
}

void SlashDispatcher::cmd_tasks(const std::string& rest) {
    if (!rest.empty())
        tui_.append_line(
            P_STATUS,
            "usage: /tasks [list|start <cmd>|show <id>|output <id>|cancel <id>|wait <id>]");
    cmd_tasks_list();
}

void SlashDispatcher::cmd_tasks_list() {
    if (!tui_.tasks_) {
        tui_.append_line(P_STATUS, "tasks: inventory is not wired");
        return;
    }
    auto records = tui_.tasks_->list(tui_.win().owner_id);
    if (records.empty()) {
        tui_.append_line(P_STATUS, "no background tasks");
        return;
    }
    std::sort(records.begin(), records.end(),
              [](const agent::TaskRecord& a, const agent::TaskRecord& b) {
                  if (a.created_ms != b.created_ms)
                      return a.created_ms < b.created_ms;
                  return a.id < b.id;
              });
    for (const auto& record : records)
        tui_.append_line(P_STATUS, agent::format_task_row(record));
}

void SlashDispatcher::refresh_task_feed() {
    if (tui_.feed_manager_)
        tui_.feed_manager_->refresh_task_feed();
}

void SlashDispatcher::cmd_tasks_show(const std::string& id) {
    if (!tui_.tasks_ || id.empty()) {
        tui_.append_line(P_STATUS, "usage: /tasks show <id>");
        return;
    }
    auto record = tui_.tasks_->get(id);
    if (!record || record->owner.owner_id != tui_.win().owner_id) {
        tui_.append_line(P_STATUS, "no such task: " + id);
        return;
    }
    std::istringstream detail(agent::format_task_detail(*record));
    for (std::string line; std::getline(detail, line);)
        tui_.append_line(P_STATUS, line);
}

void SlashDispatcher::cmd_tasks_output(const std::string& id) {
    if (!tui_.tasks_ || id.empty()) {
        tui_.append_line(P_STATUS, "usage: /tasks output <id>");
        return;
    }
    auto record = tui_.tasks_->get(id);
    if (!record || record->owner.owner_id != tui_.win().owner_id) {
        tui_.append_line(P_STATUS, "no such task: " + id);
        return;
    }
    open_resource("task", id);
}

void SlashDispatcher::cmd_tasks_cancel(const std::string& id) {
    if (!tui_.tasks_ || id.empty()) {
        tui_.append_line(P_STATUS, "usage: /tasks cancel <id>");
        return;
    }
    auto record = tui_.tasks_->get(id);
    if (!record || record->owner.owner_id != tui_.win().owner_id) {
        tui_.append_line(P_STATUS, "no such task: " + id);
        return;
    }
    if (agent::task_state_terminal(record->state)) {
        tui_.append_line(P_STATUS,
                         "task " + id + " is already " + agent::task_state_name(record->state));
        return;
    }
    tui::ConfirmPanel confirm("Cancel task", "Cancel " + id + " \"" + record->label + "\"?");
    if (!confirm.run())
        return;
    agent::CancellationToken token;
    const bool ok = tui_.tasks_->cancel(id, "cancelled from /tasks", token);
    tui_.append_line(P_STATUS, ok ? ("cancel requested for " + id) : ("could not cancel " + id));
    refresh_task_feed();
    tui_.draw();
}

void SlashDispatcher::cmd_tasks_wait(const std::string& id) {
    if (!tui_.tasks_ || id.empty()) {
        tui_.append_line(P_STATUS, "usage: /tasks wait <id>");
        return;
    }
    auto record = tui_.tasks_->get(id);
    if (!record || record->owner.owner_id != tui_.win().owner_id) {
        tui_.append_line(P_STATUS, "no such task: " + id);
        return;
    }
    if (agent::task_state_terminal(record->state)) {
        cmd_tasks_show(id);
        return;
    }
    if (std::find(tui_.watched_tasks_.begin(), tui_.watched_tasks_.end(), id) ==
        tui_.watched_tasks_.end()) {
        tui_.watched_tasks_.push_back(id);
        tui_.append_line(P_STATUS, "waiting for task " + id + "; the final record appears here");
        tui_.draw();
    }
}

void SlashDispatcher::cmd_tasks_start(const std::string& cmd) {
    if (cmd.empty()) {
        tui_.append_line(P_STATUS, "usage: /tasks start <command>");
        return;
    }
    if (!tui_.tasks_) {
        tui_.append_line(P_STATUS, "tasks: inventory is not wired");
        return;
    }
    agent::CommandTaskStart options;
    options.command = cmd;
    options.cwd = tui_.win().root.empty() ? agent::Workspace::project_root() : tui_.win().root;
    options.label = cmd;
    options.owner.owner_id = tui_.win().owner_id;
    options.owner.project_root = tui_.win().project_root.empty() ? agent::Workspace::project_root()
                                                                 : tui_.win().project_root;
    options.owner.worktree = tui_.win().root;
    std::string error;
    const agent::StartedCommandTask started =
        agent::start_command_task(tui_.jobs_, *tui_.tasks_, options, &error);
    if (started.task_id.empty()) {
        tui_.append_line(P_STATUS, "failed to start: " + (error.empty() ? cmd : error));
        return;
    }
    tui_.append_line(P_STATUS, "started task " + started.task_id + ": " + cmd);
    refresh_task_feed();
    tui_.draw();
}

void Tui::config_screen() const {
    auto mask = [](const std::string& s) {
        return s.empty() ? std::string("(unset)") : std::string(s.size(), '*');
    };
    const auto acfg = win().agent ? win().agent->config_snapshot() : nullptr;
    const int ctx = acfg ? acfg->context_size : cfg_.context_size;
    const bool ctx_explicit = acfg ? acfg->context_explicit : cfg_.context_explicit;
    info_dialog("Configuration",
                {
                    "api_base:  " + cfg_.api_base,
                    "api_key:   " + mask(cfg_.api_key),
                    "model:     " + (acfg ? acfg->model : cfg_.model),
                    "stream:    " + std::string(cfg_.stream ? "on" : "off"),
                    "context:   " + (ctx > 0 ? std::to_string(ctx) + " tokens" +
                                                   (ctx_explicit ? "" : " (auto-detected)")
                                             : std::string("auto (not detected)")),
                    "max_iter:  " + std::to_string(cfg_.max_tool_iterations),
                    "system:    " + cfg_.system_prompt_path,
                    "tools:     " + cfg_.tools_prompt_path,
                });
}

void Tui::detect_server(bool force) {
    // Cache-only on the UI thread (stale-while-revalidate): the disk catalog
    // answers immediately and a stale or missing entry revalidates on a
    // detached worker. The status line and model feed update when it lands.
    const int requested = cfg_.context_explicit ? cfg_.context_size : 0;
    agent::ServerInfo info = agent::apply_cached_server_autodetect(cfg_);
    bool stale = true;
    if (auto e = agent::model_catalog_read(cfg_))
        stale = !agent::model_catalog_fresh(*e);
    if (info.ok) {
        last_detected_ = info;
        std::string note =
            "detected model=" + cfg_.model + " n_ctx=" + std::to_string(cfg_.context_size);
        if (info.context_train > 0 && info.context_train != cfg_.context_size)
            note += " (max " + std::to_string(info.context_train) + ")";
        append_line(P_STATUS, note);
        append_context_note(cfg_, requested, info,
                            [this](const std::string& line) { append_line(P_STATUS, line); });
        // A cached catalogue is an answer too: apply it to windows built before
        // this point, not only when a background refresh happens later.
        adopt_detected_model();
        apply_detected_context_window();
        // The window/limit may have changed behind a status row ncurses already
        // considers painted; a full frame makes the gauge show the new number.
        render_engine_->clear_screen();
        draw();
    }
    if (force || stale)
        refresh_models_async(force);
}

void Tui::refresh_provider_catalogs_async() {
    if (!providers_)
        return;
    for (const auto& p : providers_->available()) {
        // Only providers the USER configured, never a bundled preset.
        //
        // "has an api_base" is not the test: every preset ships one, so that is
        // true for all of them and startup would fire an unauthenticated /models
        // request per bundled endpoint. Presets set builtin=true (extensions.cpp
        // :523) and carry no api_key; a file-configured provider does not.
        if (p.builtin || p.api_base.empty())
            continue;
        agent::Config cfg;
        cfg.provider_name = p.name;
        cfg.api_base = p.api_base;
        cfg.api_key = p.api_key;
        cfg.flavor = p.flavor;
        auto entry = agent::model_catalog_read(cfg);
        if (entry && agent::model_catalog_fresh(*entry))
            continue; // already good
        agent::model_catalog_refresh_async(cfg, ui_poster(),
                                           [this](const agent::CatalogFetchReport&) {
                                               // Any catalogue landing changes the union, whichever
                                               // provider it came from. cfg_ is untouched: this
                                               // path exists to grow the list, not to switch or
                                               // autodetect the connection. A failure is reported
                                               // by the endpoint's own command, not from a warm-up.
                                               slash_dispatcher_->refresh_model_list();
                                               draw();
                                           });
    }
}

// /get provider list: one row per provider, printed at once, and a live GET
// /models per configured provider that settles its own row in place. Nothing is
// read from a cache: the answer is fetched when the user asks, so a row can
// never show a verdict older than the token it describes.
void Tui::show_provider_list() {
    if (!providers_)
        return;
    const unsigned request = ++provider_list_seq_;
    const std::string ts = timestamp();
    for (const auto& p : providers_->available()) {
        const bool active = p.name == cfg_.provider_name;
        // The active provider's key may live in the global config rather than in
        // its own definition; re-selecting it keeps that live key.
        const bool has_key = !p.api_key.empty() || (active && !cfg_.api_key.empty());

        ProviderListRow row;
        row.name = p.name;
        row.api_base = p.api_base;
        row.requires_key = p.requires_key;
        row.has_key = has_key;
        row.active = active;
        // Only a provider that can be queried at all is probed: no endpoint, or
        // a required key that is absent, is already a settled answer.
        row.pending = !p.api_base.empty() && (!p.requires_key || has_key);

        const size_t index = append_rich_to(win(), provider_list_line(row, ts));
        if (!row.pending)
            continue;

        provider_rows_.add(win().id, index, request, ts, row);
        agent::Config probe;
        probe.provider_name = p.name;
        probe.api_base = p.api_base;
        probe.flavor = p.flavor;
        probe.api_key = p.api_key.empty() && active ? cfg_.api_key : p.api_key;
        agent::auth_probe_async(probe, ui_poster(),
                                [this, request, name = p.name](const agent::AuthStatus& s) {
                                    settle_provider_row(request, name, s.state);
                                });
    }
    draw();
}

void Tui::settle_provider_row(unsigned request, const std::string& name, agent::AuthState state) {
    auto settled = provider_rows_.settle(request, name, state);
    if (!settled)
        return; // trimmed away, or its window's scrollback was replaced
    if (Window* w = window_by_id(settled->window_id); w && settled->index < w->lines.size())
        w->lines[settled->index] = std::move(settled->line);
    draw();
}

void Tui::refresh_models_async(bool announce) {
    if (models_refresh_inflight_.exchange(true))
        return;
    const std::string api_base = cfg_.api_base;
    const std::string flavor = cfg_.flavor;
    agent::model_catalog_refresh_async(
        cfg_, ui_poster(), [this, announce, api_base, flavor](const agent::CatalogFetchReport& r) {
            on_models_refreshed(r, announce, api_base, flavor);
        });
}

void Tui::on_models_refreshed(const agent::CatalogFetchReport& refresh, bool announce,
                              const std::string& api_base, const std::string& flavor) {
    models_refresh_inflight_ = false;
    // /get model list asked for an answer; consume the ask here whatever the
    // endpoint, so a failure for a switched-away endpoint cannot surface later.
    const bool asked = std::exchange(report_model_failure_, false);
    // A provider switch while the fetch was in flight makes the result belong
    // to a different endpoint; drop it rather than merge the wrong catalog.
    if (cfg_.api_base != api_base || cfg_.flavor != flavor)
        return;
    // Say WHY, not just that the list is missing: the endpoint asked and the
    // status that came back are the two facts a wrong server URL (or the wrong
    // protocol) shows up in, and the user who asked is the one who can act.
    if (!refresh.fetched && (announce || asked))
        append_line(P_STATUS, refresh.failure_reason());
    const int requested = cfg_.context_explicit ? cfg_.context_size : 0;
    agent::ServerInfo info = agent::apply_cached_server_autodetect(cfg_);
    bool redraw_all = false;
    if (info.ok) {
        const bool changed =
            info.model != last_detected_.model || info.context_size != last_detected_.context_size;
        redraw_all = changed;
        last_detected_ = info;
        if (announce || changed) {
            std::string note =
                "detected model=" + cfg_.model + " n_ctx=" + std::to_string(cfg_.context_size);
            if (info.context_train > 0 && info.context_train != cfg_.context_size)
                note += " (max " + std::to_string(info.context_train) + ")";
            append_line(P_STATUS, note);
            append_context_note(cfg_, requested, info,
                                [this](const std::string& line) { append_line(P_STATUS, line); });
        }
        // Windows opened before the catalog resolved still hold an empty
        // model; adopt the detected one now — but only for idle windows: while a
        // run or compression is in flight the agent owns its config (single
        // ownership, not locking). A busy window with no model resolves it in
        // Agent::run() against this now-warm catalog.
        adopt_detected_model();
        apply_detected_context_window();
        refresh_model_list();
    }
    if (redraw_all)
        render_engine_->clear_screen();
    draw();
}

void Tui::adopt_detected_model() {
    for (auto& w : window_manager_->all()) {
        if (!w->agent || runs_.busy(w->id))
            continue;
        const auto acfg = w->agent->config_snapshot();
        if (!acfg || acfg->model.empty())
            w->agent->set_model(cfg_.model);
    }
}

// The catalogue's window belongs to the model it describes. Push it into the
// idle agents on that model: the gauge and compression read the agent
// snapshot, so without this a provider switch leaves them on the previous
// endpoint's value until the next restart. A user pin is ignored by
// set_context_window.
void Tui::apply_detected_context_window() {
    const agent::ModelCapabilities caps =
        last_detected_.ok ? agent::capabilities_of(last_detected_) : agent::capabilities_of(cfg_);
    for (auto& w : window_manager_->all()) {
        if (!w->agent || runs_.busy(w->id))
            continue;
        const auto acfg = w->agent->config_snapshot();
        if (!acfg || acfg->api_base != cfg_.api_base || acfg->provider_name != cfg_.provider_name)
            continue;
        // The limit applies even to a user pin: a pin may lower the budget, not
        // raise it above the window the server loaded.
        w->agent->set_context_limit(cfg_.context_limit);
        if (acfg->model == cfg_.model) {
            w->agent->set_context_window(cfg_.context_size);
            w->agent->set_model_capabilities(caps);
        }
    }
}

void Tui::test_connection(bool announce) {
    append_line(P_STATUS, "testing " + cfg_.api_base + "...");
    const std::string api_base = cfg_.api_base;
    const std::string flavor = cfg_.flavor;
    agent::model_catalog_refresh_async(
        cfg_, ui_poster(), [this, api_base, flavor](const agent::CatalogFetchReport& r) {
            if (cfg_.api_base != api_base || cfg_.flavor != flavor)
                return;
            if (!r.fetched) {
                append_line(P_STATUS, "test: " + r.failure_reason());
                draw();
                return;
            }
            agent::ServerInfo info = agent::apply_cached_server_autodetect(cfg_);
            if (!info.ok) {
                append_line(P_STATUS, "test: " + api_base + " answered but listed no models");
                draw();
                return;
            }
            last_detected_ = info;
            std::string note = "test: OK - " + cfg_.api_base + "  model=" + cfg_.model +
                               " n_ctx=" + std::to_string(cfg_.context_size);
            if (info.context_train > 0 && info.context_train != cfg_.context_size)
                note += " (max " + std::to_string(info.context_train) + ")";
            const std::string mismatch = agent::context_pin_mismatch(cfg_, info);
            if (!mismatch.empty())
                note += " — " + mismatch;
            append_line(P_STATUS, note);
            refresh_model_list();
            draw();
        });
    (void)announce;
}

std::string Tui::prompt_api_key(const std::string&) {
    // Runs on the UI thread (EventRouter::resolve_api_key). This is the
    // provider editor, not a second two-field prompt: that prompt started on
    // the provider name, and Enter confirmed the seeded key. The switch only
    // opens the editor while the key is empty, so an expired token had no way
    // back in. Esc returns "" and the turn degrades. The reason is the hook's
    // text; the form titles itself, so the parameter is intentionally unused.
    const std::string provider = cfg_.provider_name.empty() ? "custom" : cfg_.provider_name;
    agent::Provider existing;
    if (auto found = providers_->find(provider))
        existing = *found;
    agent::Config prov_cfg = agent::provider_edit_seed(cfg_, existing);
    prov_cfg.provider_name = provider;
    const std::string rejected = prov_cfg.api_key;
    if (!edit_provider_form(prov_cfg, "Replace API key", rejected))
        return "";
    if (!agent::replaces_rejected_key(rejected, prov_cfg.api_key))
        return "";

    providers_->save(agent::provider_from_edit(existing, prov_cfg, existing.builtin));
    cfg_.api_base = prov_cfg.api_base;
    cfg_.api_key = prov_cfg.api_key;
    cfg_.model = prov_cfg.model;
    cfg_.model_explicit = prov_cfg.model_explicit;
    cfg_.provider_name = provider;
    cfg_.save_global(agent::global_config_path());
    return prov_cfg.api_key;
}

// Build the provider picker rows: one per provider (the active one marked, with
// its key hint) plus a trailing "Add new provider..." sentinel. `ids` is the
// parallel id list; its last entry is "" for the sentinel.
void Tui::build_provider_picker(std::vector<std::string>& rows,
                                std::vector<std::string>& ids) const {
    const auto providers = providers_->available();

    std::vector<std::string> prov_display;
    for (const auto& p : providers) {
        std::string label =
            p.name + "  (" + (p.api_base.empty() ? "unconfigured" : p.api_base) + ")";
        prov_display.push_back((cfg_.provider_name == p.name ? "> " : "  ") + label);
        ids.push_back(p.name);
    }
    // Only the active provider's key tells us anything about the others, so the
    // hint is reported for it alone.
    rows.clear();
    for (size_t i = 0; i < ids.size(); ++i) {
        const std::string& id = ids[i];
        if (id.empty()) {
            rows.push_back(prov_display[i]);
            continue;
        }
        const bool active = (id == cfg_.provider_name);
        const char* key_hint = (active && cfg_.api_key.empty()) ? "no-key" : "key-set";
        std::string line;
        line.reserve(id.size() + 12);
        line.append(active ? "> " : "  ").append(id);
        line.append("  (").append(key_hint).push_back(')');
        rows.push_back(std::move(line));
    }
    rows.emplace_back("  + Add new provider...");
    ids.emplace_back(""); // sentinel
}

void Tui::add_provider(const std::string& requested_name) {
    std::string name = requested_name;
    if (name.empty()) {
        std::vector<FieldSpec> name_field = {{"Provider name", "", false}};
        if (!form_edit("New Provider", name_field))
            return;
        name = name_field[0].value;
    }
    if (name.empty())
        return;
    if (providers_->find(name)) {
        append_line(P_STATUS,
                    "provider '" + name + "' already exists — use /provider edit " + name);
        draw();
        return;
    }

    agent::Config prov_cfg;
    prov_cfg.provider_name = name;
    if (!edit_provider_form(prov_cfg, "Add: " + name))
        return;
    prov_cfg.provider_name = name;
    if (!providers_->save(agent::provider_from_edit(agent::Provider{}, prov_cfg, false))) {
        append_line(P_STATUS, "provider '" + name + "': could not write the provider file");
        draw();
        return;
    }
    // Adopt through the domain rather than assigning cfg_ here: the saved
    // definition is the single source of the protocol, the key and the model,
    // and the switch has to reach the window agent too.
    if (!slash_dispatcher_->adopt_provider(name))
        return;
    refresh_provider_feed();
    refresh_provider_catalogs_async();
    append_line(P_STATUS, "provider '" + name + "' added and activated");
    draw();
}

// Edit one provider definition. The active provider's live connection and the
// global config follow the form; an inactive provider is only written to disk,
// so editing a backup never switches the session.
void Tui::edit_provider(const std::string& requested_name) {
    const std::string name = requested_name.empty() ? cfg_.provider_name : requested_name;
    if (name.empty()) {
        append_line(P_STATUS, "no active provider — use /provider edit <name>");
        draw();
        return;
    }
    const auto existing = providers_->find(name);
    if (!existing) {
        append_line(P_STATUS, "unknown provider: " + name + " (see /provider list)");
        draw();
        return;
    }

    // The definition's own key; the live connection overlays it only when this
    // IS the active provider (its key may live in the global config).
    agent::Config prov_cfg = agent::provider_edit_seed(cfg_, *existing);
    prov_cfg.provider_name = name;
    if (!edit_provider_form(prov_cfg, "Edit: " + name))
        return;

    if (!providers_->save(agent::provider_from_edit(*existing, prov_cfg, existing->builtin))) {
        append_line(P_STATUS, "provider '" + name + "': could not write the provider file");
        draw();
        return;
    }

    if (name == cfg_.provider_name) {
        // The form is the source for the live key too. apply_selection() keeps
        // the current key when re-selecting the same provider; without this a
        // cleared key would survive in the global config.
        cfg_.api_key = prov_cfg.api_key;
        if (!slash_dispatcher_->adopt_provider(name))
            return;
        append_line(P_STATUS, "provider '" + name + "' updated");
        test_connection(false);
    } else {
        refresh_provider_feed();
        refresh_provider_catalogs_async();
        append_line(P_STATUS, "provider '" + name + "' saved (active provider unchanged)");
    }
    draw();
}

void Tui::provider_actions(const std::string& selected_id) {
    const auto provider = providers_->find(selected_id);
    if (!provider) {
        append_line(P_STATUS, "unknown provider: " + selected_id);
        draw();
        return;
    }

    std::vector<tui::ProviderVerb> verbs = tui::provider_verbs(settings_);
    // A bundled preset has no file to delete, and the active provider cannot
    // be deleted without stranding the session. The command guards both; the
    // picker only hides the rows that cannot apply.
    const bool can_delete = !provider->builtin && selected_id != cfg_.provider_name;
    if (!can_delete) {
        verbs.erase(std::remove_if(verbs.begin(), verbs.end(),
                                   [](const tui::ProviderVerb& v) { return v.verb == "delete"; }),
                    verbs.end());
    }
    if (verbs.empty()) {
        append_line(P_STATUS, "provider: no documented verbs");
        draw();
        return;
    }

    std::vector<std::string> labels;
    labels.reserve(verbs.size());
    for (const auto& v : verbs)
        labels.push_back(v.label);
    const int action = menu_select("Provider: " + selected_id, labels);
    if (action < 0 || action >= static_cast<int>(verbs.size()))
        return;
    slash_dispatcher_->run_action(verbs[action].action, selected_id);
}

void Tui::settings_screen() {
    // Step 1: build the provider picker (saved + built-in presets).
    std::vector<std::string> rows;
    std::vector<std::string> ids;
    build_provider_picker(rows, ids);
    const int add_new_idx = static_cast<int>(ids.size()) - 1; // the sentinel row

    // Step 2: select a provider, or the "Add new" action.
    ModalScope scope;
    int sel;
    {
        ListPanel lp("Providers (" + std::to_string(ids.size() - 1) + " configured)", rows);
        sel = lp.run();
    }
    if (sel < 0)
        return;

    if (sel == add_new_idx) {
        slash_dispatcher_->run_action("core.provider.add", "");
        return;
    }

    const std::string selected_id = ids[sel];
    if (selected_id.empty())
        return;

    // Step 3: dispatch the documented verb for the selected provider.
    provider_actions(selected_id);
}

void SlashDispatcher::apply_compression_threshold(const std::string& v) {
    auto t = text::parse_setting_double(v, 0.1, 1.0);
    if (!t) {
        tui_.append_line(P_STATUS, "compression.threshold: invalid value (0.1-1.0): " + v);
        return;
    }
    tui_.cfg_.compression_threshold = *t;
    tui_.cfg_.compression_threshold_explicit = true;
    if (tui_.win().agent)
        tui_.win().agent->set_compression_threshold(*t);
    tui_.append_line(P_STATUS, "compression threshold: " + std::to_string(*t));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::apply_compression_min_turns(const std::string& v) {
    auto n = text::parse_setting_int(v, 0, 999);
    if (!n) {
        tui_.append_line(P_STATUS, "compression.min_turns: invalid value (0-999): " + v);
        return;
    }
    tui_.cfg_.compression_min_turns = *n;
    tui_.cfg_.compression_min_turns_explicit = true;
    if (tui_.win().agent)
        tui_.win().agent->set_compression_min_turns(*n);
    tui_.append_line(P_STATUS, "compression min_turns: " + std::to_string(*n));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::apply_compression_target_pct(const std::string& v) {
    auto n = text::parse_setting_int(v, 1, 90);
    if (!n) {
        tui_.append_line(P_STATUS, "compression.target_pct: invalid value (1-90): " + v);
        return;
    }
    tui_.cfg_.compression_target_pct = *n;
    tui_.cfg_.compression_target_pct_explicit = true;
    if (tui_.win().agent)
        tui_.win().agent->set_compression_target_pct(*n);
    tui_.append_line(P_STATUS, "compression target_pct: " + std::to_string(*n));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::apply_compression_keep_last_prompts(const std::string& v) {
    auto n = text::parse_setting_int(v, 1, 100);
    if (!n) {
        tui_.append_line(P_STATUS, "compression.keep_last_prompts: invalid value (1-100): " + v);
        return;
    }
    tui_.cfg_.compression_keep_last_prompts = *n;
    tui_.cfg_.compression_keep_last_prompts_explicit = true;
    if (tui_.win().agent)
        tui_.win().agent->set_compression_keep_last_prompts(*n);
    tui_.append_line(P_STATUS, "compression keep_last_prompts: " + std::to_string(*n));
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
    tui_.draw();
}

void SlashDispatcher::add_setting(const std::string& key, std::function<std::string()> getter,
                                  std::function<void(const std::string&)> setter) {
    tui_.settings_.add({key, std::move(getter), std::move(setter)});
}

void SlashDispatcher::build_settings() {
    tui_.settings_ = tui::SettingRegistry{};
    add_detection_settings();
    add_debug_settings();
    add_reasoning_settings();
    add_subagent_settings();
    add_work_settings();
    add_display_settings();
    add_policy_settings();
    add_think_settings();
    add_compression_settings();
}

void SlashDispatcher::add_work_settings() {
    add_setting(
        "work.auto_attach", [this]() { return tui_.cfg_.work_auto_attach; },
        [this](const std::string& v) { cmd_set_work_auto_attach(v); });
}

void SlashDispatcher::cmd_set_work_auto_attach(const std::string& v) {
    if (v != "off" && v != "agents" && v != "jobs" && v != "all")
        throw std::invalid_argument("expected off|agents|jobs|all");
    tui_.cfg_.work_auto_attach = v;
}

void SlashDispatcher::add_detection_settings() {
    add_setting(
        "detection.loop", [this]() { return tui_.cfg_.detection_loop ? "on" : "off"; },
        [this](const std::string& v) {
            tui_.cfg_.detection_loop = parse_toggle(v, tui_.cfg_.detection_loop);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
            if (tui_.win().agent)
                tui_.win().agent->set_detection_loop(tui_.cfg_.detection_loop);
        });
    add_setting(
        "detection.duplicate", [this]() { return tui_.cfg_.detection_duplicate ? "on" : "off"; },
        [this](const std::string& v) {
            tui_.cfg_.detection_duplicate = parse_toggle(v, tui_.cfg_.detection_duplicate);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
}

// Diagnostics are opt-in: with the switch off nothing is written and every
// diagnostic path costs one bool test. Turning it on mid-session opens the
// journal for the running agent, so the next failure is recorded.
void SlashDispatcher::set_debug(const std::string& val) {
    tui_.cfg_.debug = parse_toggle(val, tui_.cfg_.debug);
    tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
    if (tui_.cfg_.debug && tui_.win().agent)
        tui_.win().agent->log().open_errors(agent::error_log_path());
    show_debug_status();
}

void SlashDispatcher::show_debug_status() {
    tui_.append_line(P_STATUS, "diagnostics: " + std::string(tui_.cfg_.debug ? "on" : "off") +
                                   "  —  " + agent::error_log_path());
}

void SlashDispatcher::add_debug_settings() {
    add_setting(
        "debug", [this]() { return tui_.cfg_.debug ? "on" : "off"; },
        [this](const std::string& v) { set_debug(v); });
}

void SlashDispatcher::add_reasoning_settings() {
    add_setting(
        "reasoning.effort", [this]() { return tui_.cfg_.reasoning_effort; },
        [this](const std::string& v) {
            if (!agent::reasoning_effort_allowed(tui_.cfg_, v))
                return;
            if (busy_reject("reasoning effort"))
                return;
            tui_.cfg_.reasoning_effort = v;
            if (tui_.win().agent)
                tui_.win().agent->set_reasoning_effort(v);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
}

void SlashDispatcher::add_subagent_settings() {
    add_setting(
        "subagent.parallel", [this]() { return tui_.subagents_.parallel() ? "on" : "off"; },
        [this](const std::string& v) {
            tui_.subagents_.set_parallel(parse_toggle(v, tui_.subagents_.parallel()));
            tui_.cfg_.subagent_parallel = tui_.subagents_.parallel();
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
    add_setting(
        "subagent.max", [this]() { return std::to_string(tui_.subagents_.max()); },
        [this](const std::string& v) {
            auto n = text::parse_setting_int(v, 1, 16);
            if (!n) {
                tui_.append_line(P_STATUS, "subagent.max: invalid value (1-16): " + v);
                return;
            }
            tui_.subagents_.set_max(*n);
            tui_.cfg_.subagent_max = *n;
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
}

void SlashDispatcher::add_display_settings() {
    add_setting(
        "display.markdown", [this]() { return tui_.win().markdown_on ? "on" : "off"; },
        [this](const std::string& v) {
            tui_.win().markdown_on = (v == "on");
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
    // The composer's two knobs. Both are read by the input route on the next
    // key, so a change applies to the prompt already on screen.
    add_setting(
        "input.multiline", [this]() { return tui_.cfg_.input_multiline ? "on" : "off"; },
        [this](const std::string& v) {
            if (!valid_toggle(v))
                throw std::invalid_argument("expected on|off|toggle");
            tui_.cfg_.input_multiline = parse_toggle(v, tui_.cfg_.input_multiline);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
    add_setting(
        "input.max_lines", [this]() { return std::to_string(tui_.cfg_.input_max_lines); },
        [this](const std::string& v) {
            auto n = text::parse_setting_int(v, 1, 20);
            if (!n)
                throw std::invalid_argument("expected 1-20");
            tui_.cfg_.input_max_lines = *n;
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
}

// Mode lives on the agent (the approval gate reads it live) — propagate to the
// ACTIVE window only; it never reached any agent before, so existing windows
// kept their launch mode.
void SlashDispatcher::apply_policy_mode(const std::string& v) {
    agent::AgentMode m = agent::AgentMode::Write;
    if (v == "read")
        m = agent::AgentMode::Read;
    else if (v == "yolo")
        m = agent::AgentMode::Yolo;
    tui_.cfg_.mode = m;
    if (tui_.win().agent)
        tui_.win().agent->set_mode(m);
    // The mode is a project setting: a restart must restore what the user chose,
    // whichever path changed it (the cycle shortcut and /set policy mode).
    if (!tui_.cfg_.save_settings(tui_.session_controller_->settings_path()))
        tui_.append_line(P_STATUS,
                         "warning: could not save to " + tui_.session_controller_->settings_path());
}

void SlashDispatcher::add_policy_settings() {
    add_setting(
        "policy.mode",
        [this]() -> std::string {
            const auto& w = tui_.win();
            const auto acfg = w.agent ? w.agent->config_snapshot() : nullptr;
            return mode_name(acfg ? acfg->mode : tui_.cfg_.mode);
        },
        [this](const std::string& v) { apply_policy_mode(v); });
    add_setting(
        "policy.timeout", [this]() -> std::string { return std::to_string(tui_.policy_timeout_); },
        [this](const std::string& v) {
            auto n = text::parse_setting_int(v, 0, 999);
            if (!n) {
                tui_.append_line(P_STATUS, "policy.timeout: invalid value (0-999): " + v);
                return;
            }
            tui_.policy_timeout_ = *n;
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
    add_setting(
        "policy.approval",
        [this]() -> std::string { return tui_.cfg_.policy_approval ? "on" : "off"; },
        [this](const std::string& v) {
            tui_.cfg_.policy_approval = parse_toggle(v, tui_.cfg_.policy_approval);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
            tui_.append_line(P_STATUS, std::string("policy approval: ") +
                                           (tui_.cfg_.policy_approval ? "on" : "off"));
        });
    // Namespace root for /get policy (no setter — children handle values).
    add_setting("policy", []() -> std::string { return ""; }, nullptr);
}

void SlashDispatcher::add_think_settings() {
    add_setting(
        "think",
        [this]() -> std::string {
            const auto& w = tui_.win();
            const auto acfg = w.agent ? w.agent->config_snapshot() : nullptr;
            return acfg ? acfg->thinking : tui_.cfg_.thinking;
        },
        [this](const std::string& v) {
            tui_.cfg_.thinking = v;
            if (tui_.win().agent)
                tui_.win().agent->set_thinking(v);
            tui_.cfg_.save_settings(tui_.session_controller_->settings_path());
        });
}

void SlashDispatcher::add_compression_settings() {
    add_setting(
        "compression.threshold",
        [this]() -> std::string { return std::to_string(compression_threshold_effective()); },
        [this](const std::string& v) { apply_compression_threshold(v); });
    add_setting(
        "compression.min_turns",
        [this]() -> std::string {
            return std::to_string(
                tui_.cfg_.compression_min_turns > 0 ? tui_.cfg_.compression_min_turns : 10);
        },
        [this](const std::string& v) { apply_compression_min_turns(v); });
    add_setting(
        "compression.target_pct",
        [this]() -> std::string {
            return std::to_string(agent::load_compression_config(tui_.cfg_).target_pct);
        },
        [this](const std::string& v) { apply_compression_target_pct(v); });
    add_setting(
        "compression.keep_last_prompts",
        [this]() -> std::string {
            return std::to_string(agent::load_compression_config(tui_.cfg_).keep_last_prompts);
        },
        [this](const std::string& v) { apply_compression_keep_last_prompts(v); });
}

} // namespace tui
