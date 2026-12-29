#include "tui.h"
#include "bracket_paste.h"
#include "command_line.h"
#include "menu_controller.h"
#include "confirm_panel.h"
#include "modal_host.h"
#include "draft_store.h"
#include "tool_display.h"
#include "scroll_dispatch.h"
#include "help_page.h"
#include "completion_context.h"
#include "option_key_decode.h"
#include "signal_guard.h"
#include "event_router.h"
#include "worker_approval.h"
#include "work_auto_attach.h"
#include "feed_manager.h"
#include "path_confine.h"
#include "panel_view.h"
#include "tui_window_ops_hooks.h"
#include "watch_cancel.h"
#include "task_runtime.h"
#include "window_ops.h"
#include "key_binder.h"

#include <agent.h>
#include <agent/providers.h>
#include <agent/run_scope.h>
#include <agent/checkpoint_turn.h>
#include <agent/compressor.h>
#include <agent/experience.h>
#include <agent/tools.h>
#include <agent/data_path.h>
#include <agent/plugin.h>
#include "agent/task_format.h"
#include "agent/task_inbox.h"

#include "plugins/watch/watch_plugin.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <sstream>
#include <stdexcept>

#include "widgets.h"
#include "textutil.h"
#include "welcome.h"

#include <unistd.h>

#include <clocale>
#include <csignal>
#include <cstring>
#include <ctime>
#include <exception>
#include <functional>

namespace tui {

namespace {
// Process-global signal state. The handler may only touch async-signal-safe
// machinery: set the flag, restore the terminal, arm the alarm fallback. The
// main event loop turns the flag into a graceful teardown (workspace save +
// endwin); if the loop cannot run (e.g. blocked in a modal), SIGALRM kills the
// process two seconds later with the terminal already restored.
SignalState g_signal_state;
TerminalGuard g_terminal_guard;

// An '@' reference token ends at whitespace or punctuation.
bool is_ref_terminator(char c) {
    return c == ' ' || c == '\t' || c == ',' || c == '.' || c == '!' || c == '?' || c == ';' ||
           c == ':';
}

// The expansion of one '@' token: the file's contents in a marker block, or the
// token unchanged when it does not name a readable in-workspace file.
std::string reference_expansion(const std::string& ref) {
    std::string resolved, err;
    // Non-file tokens are returned unchanged, '@' included (issue #886): the
    // bare word here silently stripped '@' from emails and handles on send.
    if (!tui::confine_path(ref, resolved, err))
        return "@" + ref;
    namespace fs = std::filesystem;
    const fs::path ref_path(resolved);
    std::error_code ec;
    if (!fs::is_regular_file(ref_path, ec))
        return "@" + ref;
    std::ifstream f(ref_path);
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (content.size() > 4096)
        content.resize(4096);
    return "\n[file: " + ref + "]\n" + content + "\n[/file]\n";
}

agent::TaskState watch_task_state(const std::string& state) {
    if (state == "succeeded")
        return agent::TaskState::Succeeded;
    if (state == "failed")
        return agent::TaskState::Failed;
    if (state == "timed_out")
        return agent::TaskState::TimedOut;
    if (state == "cancelled")
        return agent::TaskState::Cancelled;
    if (state == "interrupted")
        return agent::TaskState::Interrupted;
    return agent::TaskState::Unknown;
}
} // namespace

// Restores the terminal and hands control back to the main loop for a
// graceful exit. No file I/O, no allocations, no locks — only async-signal-
// safe calls. If the loop never consumes the flag (modal block), the SIGALRM
// fallback terminates the process.
static void signal_handler(int sig) {
    g_signal_state.raise(sig);
    g_terminal_guard.restore();
    alarm(2);
}

// Fatal signals have no loop to defer to: undo the terminal modes and leave.
// Uncaught exceptions (any thread, including a detached worker) reach
// std::terminate -> SIGABRT, which is the case that used to leave mouse
// reporting on and drag-to-select dead.
//
// Re-raising with the default disposition is what makes the death observable.
// `_exit()` here restored the terminal and then vanished: no crash report, no
// log line, no exit status a caller could read as anything but a normal 128+sig
// quit, so a real defect left nothing to diagnose.
static void fatal_signal_handler(int sig) {
    g_terminal_guard.restore();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
    _exit(128 + sig); // unreachable when the re-raise takes effect
}

// The signal handler restores the terminal and defers the workspace save to the
// main loop (a save from inside a signal handler is async-signal-unsafe).
// SIGALRM is left at its default: the handler's alarm(2) is the fallback death
// when the main loop cannot run.
void install_signal_handlers() {
    std::signal(SIGHUP, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGINT, signal_handler);
    std::signal(SIGABRT, fatal_signal_handler);
    std::signal(SIGSEGV, fatal_signal_handler);
    std::set_terminate([]() {
        // The exception message is the only description of an uncaught throw,
        // and it dies with the process unless it reaches the terminal. Restore
        // first, then report through write(), then let the default SIGABRT
        // disposition produce a crash report instead of a silent _exit().
        const std::exception_ptr failure = std::current_exception();
        g_terminal_guard.restore();
        if (failure) {
            try {
                std::rethrow_exception(failure);
            } catch (const std::exception& e) {
                const std::string message =
                    std::string("amber: terminating after uncaught exception: ") + e.what() + "\n";
                [[maybe_unused]] auto w = ::write(STDERR_FILENO, message.data(), message.size());
            } catch (...) {
                const char* message =
                    "amber: terminating after an uncaught non-standard exception\n";
                [[maybe_unused]] auto w = ::write(STDERR_FILENO, message, std::strlen(message));
            }
        }
        std::signal(SIGABRT, SIG_DFL);
        std::raise(SIGABRT);
        _exit(128 + SIGABRT);
    });
}

Tui::Tui(agent::Config cfg, agent::ToolRegistry& reg, agent::JobService& jobs,
         agent::SubAgentExecutor& subagents, agent::PluginManager& plugins,
         agent::PluginRuntime& plugin_runtime)
    : cfg_(std::move(cfg)), providers_(agent::make_default_provider_service(cfg_)), reg_(reg),
      jobs_(jobs), subagents_(subagents), plugins_(plugins), plugin_runtime_(plugin_runtime) {
    init_terminal();
    // ~Tui does not run when a constructor body throws, so setup that fails
    // after initscr() has to undo the terminal itself — otherwise the user is
    // left in a raw, mouse-reporting, alternate-screen shell.
    try {
        install_signal_handlers();
        tasks_ = plugin_runtime_.host_services().tasks;
        if (!tasks_)
            throw std::runtime_error("the TUI requires a task inventory");
        task_runtime_ = std::make_unique<detail::TaskRuntime>(plugin_runtime_.events(), *tasks_);
        wire_plugin_runtime();
        build_managers();
        apply_display_settings();
        menu_ = std::make_unique<MenuController>(
            [this](const std::string& action, const std::string& arg) {
                return slash_dispatcher_->run_action(action, arg);
            },
            [this] { draw(); },
            [this](const std::string& message) { append_line(P_STATUS, message); });
        menu_->load_data();
        load_key_bindings();
        restore_workspace();
        // Completed tasks from the last process are delivered once. The owner
        // ids come from the restored windows, so this must follow the restore.
        task_runtime_->inbox.seed_undelivered();
    } catch (...) {
        terminal_.stop();
        g_terminal_guard.restore();
        throw;
    }
}

void Tui::toggle_mouse() {
    mouse_on_ = !mouse_on_;
    terminal_.set_mouse(mouse_on_);
    // xterm mouse reporting is what replaces the terminal's own click-drag
    // selection. Turning it off is the plain way to select and copy (Cmd/Ctrl+C
    // as usual, no Shift chord); the wheel then scrolls the terminal instead of
    // the chat log, which is the trade-off being made consciously.
    append_line(P_STATUS,
                mouse_on_
                    ? "mouse: on — wheel scrolls, tab clicks switch, Alt+M gives selection back"
                    : "mouse: off — drag selects and copies; Alt+M turns mouse reporting back on");
}

void Tui::init_terminal() {
    std::setlocale(LC_ALL, "");
    g_terminal_guard.capture();
    terminal_.start();
    terminal_.set_mouse(mouse_on_);
    // From here the terminal has modes that outlive the process: anything that
    // exits without endwin() must undo them itself.
    g_terminal_guard.arm();
}

// The runtime needs the LIVE config: the Tui owns cfg_ by value, so a plugin
// reading an API key or the active provider must be pointed at it rather than at
// the copy the runtime took at construction. The port is attached before
// activation, so a plugin that asks something during initialize() gets a real
// answer rather than the fail-closed null; activation then happens with the live
// configuration in place, so a plugin reading it sees the real thing from its
// first call.
void Tui::wire_plugin_runtime() {
    plugin_runtime_.attach_config(cfg_);
    ui_services_ = std::make_unique<TuiUiServices>(
        [this](const std::shared_ptr<AgentEvent>& ev) { return request_ask(ev); },
        [this](agent::UiLevel level, const std::string& msg) { notify_from_plugin(level, msg); },
        [this](std::function<void()> work) { post_to_ui_thread(std::move(work)); },
        [this](const std::string& text) {
            input_fill_ = text;
            draw();
            return true;
        });
    plugin_runtime_.attach_ui_services(ui_services_.get());
    // Subscribe before activation: the watch plugin can finish a short watch
    // during startup. The handler only queues (thread-safe) and posts a
    // repaint; the idle tick starts the report's turn.
    task_runtime_->watch_sub =
        agent::Events(plugin_runtime_.events())
            .subscribe<agent::WatchReportEvent>(
                [this](const agent::WatchReportEvent& ev) { on_watch_report(ev); });
    plugin_runtime_.start();
    // The global selection ran before any plugin existed, so a preset field
    // the provider file cannot store (OpenCode Go's session header) was empty
    // on the config every window copies. Re-read it now, before those windows
    // are built.
    agent::adopt_provider_preset(cfg_);
    task_runtime_->watch_plugin =
        dynamic_cast<agent::plugins::WatchPlugin*>(plugin_runtime_.find("watch"));
    task_runtime_->inbox.set_ack_hook([this](const agent::TaskCompletion& completion) {
        if (completion.kind == agent::TaskKind::Watch && task_runtime_->watch_plugin)
            task_runtime_->watch_plugin->ack(completion.backend_id.empty() ? completion.task_id
                                                                           : completion.backend_id);
    });
    feed_manager_ = std::make_unique<FeedManager>(*this);
}

void Tui::apply_display_settings() {
    ThemeKind kind = ThemeKind::Amber;
    if (!parse_theme_kind(cfg_.ui_theme, kind))
        kind = ThemeKind::Amber;

    GlyphMode mode = GlyphMode::Unicode;
    if (cfg_.ui_glyphs == "ascii") {
        text::glyph::set_ascii(true);
        mode = GlyphMode::Ascii;
    } else if (cfg_.ui_glyphs == "unicode") {
        text::glyph::set_ascii(false);
        mode = GlyphMode::Unicode;
    } else {
        text::glyph::clear_override();
        mode = text::glyph::utf8() ? GlyphMode::Unicode : GlyphMode::Ascii;
    }

    const Theme theme = Theme::make(kind, mode);
    terminal_.set_theme(theme);
    render_engine_->set_theme(theme);
    render_engine_->set_reduced_motion(cfg_.ui_motion == "reduced");
}

void Tui::build_managers() {
    window_manager_ = std::make_unique<WindowManager>(cfg_, reg_, &plugin_runtime_);
    router_ = std::make_unique<EventRouter>(*this);
    // A delegated worker carries the owner id of the turn that spawned it, so
    // its approval reaches that window (or the active one, named) instead of
    // dying on an empty hook. Headless hosts keep set_hooks().
    subagents_.set_hooks_for([this](const std::string& owner) {
        return worker_hooks(*router_, *window_manager_, owner);
    });
    render_engine_ = std::make_unique<RenderEngine>(*this);
    session_controller_ = std::make_unique<SessionController>(*this);
    slash_dispatcher_ = std::make_unique<SlashDispatcher>(*this);
    window_ops_hooks_ = std::make_unique<TuiWindowOpsHooks>(*this);
    window_ops_ = std::make_unique<WindowOps>(*window_manager_, *window_ops_hooks_);
}

// Bindings come from keybindings.json, resolved the same way as
// completions.json: a bare relative path silently leaves every binding empty
// when amber runs outside the source tree or from an install prefix.
void Tui::load_key_bindings() {
    const std::string exe = agent::exe_path();
    nlohmann::json kj;
    for (const auto& c :
         agent::data_file_candidates("keybindings.json", exe.empty() ? nullptr : exe.c_str())) {
        std::ifstream kf(c);
        if (kf.is_open()) {
            kf >> kj;
            break;
        }
    }
    std::vector<agent::KeyBinding> plugin_bindings;
    for (const auto& entry : plugin_runtime_.keybindings().all())
        plugin_bindings.push_back(entry.binding);
    key_binder_ = std::make_unique<KeyBinder>(std::move(kj), std::move(plugin_bindings));
}

// Restore the previous workspace: open saved sessions in their own windows. On
// first launch (no saved workspace) show the welcome mural instead. Each window
// comes back to the tree it was working in: the recorded root is adopted here
// (no git), and start_workspace_pass rebuilds one whose directory is gone and
// reaps the workspaces no window claims — both need git, and the first paint
// must never wait on a subprocess.
void Tui::restore_workspace() {
    auto ws = session_controller_->load_workspace();
    if (ws.windows.empty()) {
        open_welcome_window();
        return;
    }
    for (const auto& we : ws.windows) {
        if (!we.project_root.empty()) {
            std::error_code ec;
            if (!std::filesystem::is_directory(we.project_root, ec)) {
                pending_workspace_notice_ =
                    "project no longer exists; window not restored: " + we.project_root;
                continue;
            }
        }
        Window& w = new_window(we.title.empty() ? "chat" : we.title, /*prepare_workspace=*/false,
                               "", we.project_root);
        w.session_id = we.session_id;
        // The generated owner id is for this process; a saved owner id is the
        // one watches from the previous session were routed to.
        if (!we.owner_id.empty()) {
            w.owner_id = we.owner_id;
            w.agent->set_owner_id(w.owner_id);
        }
        w.prompt_history = we.prompt_history;
        w.history_pos = w.prompt_history.size();
        adopt_recorded_workspace(w, we);
    }
    if (window_manager_->count() == 0) {
        open_welcome_window();
        return;
    }
    if (ws.active < window_manager_->count())
        window_manager_->set_active(ws.active);
    lazy_load_active();
    // Pending reports are re-emitted only after the windows exist and their
    // owner ids are registered; the event handler routes by owner id.
    reemit_watch_reports();
    // Restored windows may have parked or re-claimed names after the feeds were
    // first merged; the tree must match the registry the user is looking at.
    refresh_worktree_feed();
    // A window parked by `worktree off` needs its explanation visible now, not
    // on the next window switch.
    flush_workspace_notice();
}

Tui::~Tui() {
    if (task_runtime_)
        task_runtime_->watch_sub.release();
    // Detached catalog workers post results through ui_poster(); closing the
    // gate under the queue lock guarantees no post can interleave with the
    // member teardown below. The queue itself is shared, so a late worker
    // still lands on live memory.
    {
        std::scoped_lock lk(ui_posts_->mtx);
        ui_posts_->alive = false;
    }
    cancel_all_runs();
    {
        std::scoped_lock lk(router_->mutex());
        router_->set_shutting_down(true);
        deny_all_pending_approvals(router_->queue());
        deny_all_pending_approvals(router_->pending_approvals());
        deny_all_pending_api_keys(router_->pending_api_keys());
    }
    runs_.join_all();
    // No worker can call the host's approval factory after the join. Clear it
    // before the router and window manager members are destroyed: the factory
    // captured `this`, and a late call would otherwise touch freed state.
    subagents_.set_hooks_for({});
    terminal_.stop();
    session_controller_->save_window_sessions();
    session_controller_->save_workspace_now();
}

Window& Tui::new_window(const std::string& title, bool prepare_workspace,
                        const std::string& workspace_name, const std::string& project_root) {
    std::string project = project_root;
    if (project.empty() && window_manager_->count() > 0)
        project = win().project_root;
    Window& w = window_manager_->new_window(title, project);
    // The slot must exist before the agent starts: a re-emitted completion or
    // a cancel can arrive before this window's first turn.
    (void)runs_.slot(w.id);
    if (prepare_workspace)
        prepare_window_workspace(w, workspace_name);
    return w;
}

Window& Tui::open_welcome_window() {
    return window_manager_->open_welcome_window();
}

Window& Tui::ensure_chat_window() {
    return window_manager_->ensure_chat_window();
}

Window& Tui::win() {
    return window_manager_->win();
}
const Window& Tui::win() const {
    return window_manager_->win();
}

// ---- thread / event machinery -------------------------------------------

std::string Tui::expand_at_references(const std::string& raw) const {
    std::string out;
    size_t i = 0;
    while (i < raw.size()) {
        const size_t at = raw.find('@', i);
        if (at == std::string::npos || at == 0) {
            out += raw.substr(i);
            break;
        }
        out += raw.substr(i, at - i);
        // The reference token runs to the next space or punctuation.
        size_t end = at + 1;
        while (end < raw.size() && !is_ref_terminator(raw[end]))
            ++end;
        const std::string ref = raw.substr(at + 1, end - at - 1);
        if (!ref.empty())
            out += reference_expansion(ref);
        i = end;
    }
    return out;
}

void Tui::send_async(const std::string& raw_prompt) {
    send_async_to(ensure_chat_window(), raw_prompt);
}

void Tui::send_async_to(Window& w, const std::string& raw_prompt, bool harness) {
    agent::ScopedProjectRoot project_guard(w.project_root);
    // Per-window gate: a busy window queues its own prompt; sibling windows
    // dispatch immediately — "agent is running" is a per-window fact.
    if (runs_.busy(w.id)) {
        runs_.enqueue(w.id, raw_prompt);
        const std::string depth = std::to_string(runs_.pending_count(w.id));
        // The prompt is never merely "queued": echo the whole text with its
        // position so the user can see it was captured. A background report is
        // already long; it keeps a short marker.
        append_line_to(w, P_STATUS,
                       harness ? "queued background report (" + depth + " in queue)"
                               : "queued (" + depth + " in queue): > " + raw_prompt);
        render_engine_->draw();
        return;
    }
    runs_.join(w.id); // harvest the previous worker
    runs_.clear_cancel(w.id);
    RunSlot* slot = &runs_.slot(w.id);
    slot->busy = true;
    render_engine_->mark_working();

    append_line_to(w, harness ? P_STATUS : P_USER, harness ? raw_prompt : "> " + raw_prompt);
    w.reason.begin();
    render_engine_->set_show_reasoning(cfg_.show_reasoning);
    w.stream_ts = timestamp();

    std::string prompt = expand_at_references(raw_prompt);

    // Capture the window on the UI thread: the worker must never read
    // window_manager_->all()/window_manager_->active() (the UI thread mutates them) — it gets its
    // own Window* and stamps every event with the window's stable id so drain_events can route even
    // after other windows close.
    Window* my_win = &w;
    size_t my_id = w.id;
    // The worker captures its RunSlot* — slot addresses are stable, and the
    // busy-flag write must not re-enter the registry map (erase() joins
    // under the map lock, so a map lookup from the worker would deadlock).
    slot->display_prompt = raw_prompt;
    slot->thread = std::thread(
        [this, my_win, my_id, slot, prompt] { agent_worker(*my_win, my_id, slot, prompt); });
}

// Dispatch prompts queued while their window's agent was busy. Runs on the
// UI thread each idle tick; a window only dequeues when its own slot is
// free, so queued prompts never jump the line onto a running window.
void Tui::drain_pending_prompts(bool input_empty) {
    // A profile switch queued mid-turn lands here first: the slot is idle, so
    // no worker holds the client being replaced, and the prompt below (if any)
    // already runs on the new connection.
    if (slash_dispatcher_)
        slash_dispatcher_->apply_pending_profile_switch();
    for (auto& w : window_manager_->all()) {
        if (!w || !w->agent || runs_.busy(w->id))
            continue;
        // A user prompt always beats a report.
        if (auto p = runs_.pop_pending(w->id)) {
            send_async_to(*w, *p);
            continue;
        }
        // A report never starts underneath an unsent draft in the ACTIVE
        // window. Inactive windows have no draft in front of the user, so their
        // reports may wake them without stealing focus.
        if (!input_empty && w->id == win().id)
            continue;
        auto completions = task_runtime_->inbox.take(w->owner_id);
        if (completions.empty())
            continue;
        std::vector<std::string> ids;
        ids.reserve(completions.size());
        for (const auto& completion : completions)
            ids.push_back(completion.task_id);
        // Accept before starting: the ack hook marks the durable producer
        // delivered, so a crash cannot re-emit the report after it ran.
        task_runtime_->inbox.ack(w->owner_id, ids);
        if (w->id != win().id)
            w->attention = Window::Attention::Done;
        send_async_to(*w, agent::format_task_digest(completions), /*harness=*/true);
    }
}

void Tui::on_watch_report(const agent::WatchReportEvent& ev) {
    // Runs on the watch worker. Only thread-safe queues and a posted repaint
    // happen here; the UI thread owns the run slot. Owner ids are stable
    // workspace identities, not the in-process window index.
    agent::TaskCompletion completion;
    completion.task_id = ev.task_id.empty() ? ev.watch_id : ev.task_id;
    completion.backend_id = ev.watch_id;
    completion.owner_id = ev.owner_id;
    completion.kind = agent::TaskKind::Watch;
    completion.state = watch_task_state(ev.state);
    completion.prompt_text = completion.task_id + " (watch) " + ev.state + ": " + ev.headline +
                             " — use `tasks output " + completion.task_id +
                             "` for the evidence and the artifact path.";
    completion.created_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
    task_runtime_->inbox.post(std::move(completion));
    post_to_ui_thread([this] {
        if (render_engine_)
            render_engine_->draw();
    });
}

void Tui::reemit_watch_reports() {
    if (task_runtime_ && task_runtime_->watch_plugin)
        task_runtime_->watch_plugin->reemit_pending();
}

void Tui::run_command_async(const std::string& label, const std::string& cmd) {
    agent::ScopedProjectRoot project_guard(win().project_root);
    // The job service owns execution: timeout-bounded, output-capped, visible in
    // /jobs and killable. This returns immediately — the UI thread must never
    // wait on a subprocess.
    std::string id = jobs_.start(cmd, agent::Workspace::project_root(), 60, 30,
                                 agent::JobOrigin{win().owner_id, label});
    if (id.empty()) {
        append_line(P_STATUS, label + ": failed to start: " + cmd);
        return;
    }
    append_line(P_STATUS, label + ": started " + id + " \u2014 output when it finishes");
    if (auto job = jobs_.get(id))
        watched_jobs_.push_back({std::move(job), label});
    draw();
}

void Tui::drain_pending_jobs() {
    for (auto it = watched_jobs_.begin(); it != watched_jobs_.end();) {
        if (!it->job || !it->job->is_done()) {
            ++it;
            continue;
        }
        // Job::output() is incremental, so the first read after completion is
        // the whole transcript.
        std::string out = it->job->output();
        if (out.size() > 4096)
            out.resize(4096);
        append_line(P_STATUS, it->label + ": exit " + std::to_string(it->job->exit_code()));
        if (!out.empty())
            append_line(P_ASSISTANT, out);
        draw(); // the result is on screen, not merely in the scrollback
        it = watched_jobs_.erase(it);
    }
}

void Tui::drain_pending_tasks() {
    if (!tasks_)
        return;
    for (auto it = watched_tasks_.begin(); it != watched_tasks_.end();) {
        auto record = tasks_->get(*it);
        if (!record) {
            it = watched_tasks_.erase(it);
            continue;
        }
        if (!agent::task_state_terminal(record->state)) {
            ++it;
            continue;
        }
        std::istringstream detail(agent::format_task_detail(*record));
        for (std::string line; std::getline(detail, line);)
            append_line(P_STATUS, line);
        draw();
        it = watched_tasks_.erase(it);
    }
}

void Tui::refresh_task_feed_if_changed() {
    if (!tasks_)
        return;
    const std::uint64_t generation = tasks_->generation();
    if (generation == last_task_generation_)
        return;
    last_task_generation_ = generation;
    if (slash_dispatcher_)
        slash_dispatcher_->refresh_task_feed();
}

void Tui::cancel_all_runs() {
    // Two channels per window: the agent's own token aborts its run loop
    // and in-flight cancellable tools (RunScope); the slot flag drops its
    // event stream and skips queued dispatch.
    for (auto& w : window_manager_->all()) {
        if (!w)
            continue;
        if (w->agent)
            w->agent->request_cancel();
        runs_.request_cancel(w->id);
    }
}

namespace {

void report_worker_failure(Window& window, EventRouter& router, size_t window_id,
                           const std::string& error) {
    // A failure that escaped run() never reached a recovery path inside the
    // agent, so this is the only place that can record it: without it the turn
    // dies with a transient status line and nothing on disk.
    if (window.agent)
        window.agent->log().event("error", {{"reason", "uncaught"}, {"error", error}});
    AgentEvent ev;
    ev.type = AgentEvent::Error;
    ev.window_id = window_id;
    ev.error_msg = error;
    router.push(std::move(ev));
}

agent::CheckpointTurn make_window_checkpoint(Window& window, EventRouter& router,
                                             size_t window_id) {
    const std::string root =
        window.root.empty()
            ? (window.project_root.empty() ? agent::Workspace::project_root() : window.project_root)
            : window.root;
    auto report = [&router, window_id](const std::string& line) {
        AgentEvent ev;
        ev.type = AgentEvent::Status;
        ev.window_id = window_id;
        ev.text = line;
        router.push(std::move(ev));
    };
    return {root, window.owner_id, std::move(report)};
}

} // namespace

void Tui::agent_worker(Window& my_win, size_t window_id, RunSlot* slot, const std::string& prompt) {
    agent::AgentHooks hooks = router_->make_hooks(window_id, slot->cancel);
    agent::CheckpointTurn checkpoints = make_window_checkpoint(my_win, *router_, window_id);
    checkpoints.before();
    bool ran = false;

    try {
        if (!slot->cancel.load()) {
            ran = true;
            my_win.agent->set_hooks(hooks);
            my_win.agent->run(prompt);
            my_win.dirty = true;
        }
    } catch (const std::exception& e) {
        report_worker_failure(my_win, *router_, window_id, e.what());
    } catch (...) {
        report_worker_failure(my_win, *router_, window_id, "agent thread terminated unexpectedly");
    }
    if (ran)
        checkpoints.after(slot->display_prompt);

    AgentEvent done;
    done.type = AgentEvent::Done;
    done.window_id = window_id;
    router_->push(std::move(done));
    slot->busy = false;
}

void Tui::compress_worker(Window& my_win, size_t window_id) {
    if (runs_.busy(window_id))
        return; // callers check; belt & braces
    runs_.join(window_id);
    RunSlot* slot = &runs_.slot(window_id);
    slot->busy = true;
    my_win.compressing = true;
    render_engine_->mark_working();
    slot->thread = std::thread([this, my_win = &my_win, window_id, slot]() {
        AgentEvent ev = run_compression(*my_win, window_id);
        router_->push(std::move(ev));
        slot->busy = false;
    });
}

AgentEvent Tui::run_compression(Window& my_win, size_t window_id) {
    AgentEvent ev;
    ev.type = AgentEvent::CompressResult;
    ev.window_id = window_id;
    try {
        if (my_win.agent)
            ev.compress_result = my_win.agent->compress_now();
    } catch (const std::exception& e) {
        // Same degradation as agent_worker: an exception must never escape a
        // std::thread entry (std::terminate) and the result must still be
        // reported so state_ does not stay Waiting.
        ev.type = AgentEvent::Error;
        ev.error_msg = e.what();
    } catch (...) {
        ev.type = AgentEvent::Error;
        ev.error_msg = "compress thread terminated unexpectedly";
    }
    return ev;
}

// =========================================================================
// Event loop. run() is a facade; each step below owns one thing the loop does.
// =========================================================================

void Tui::show_next_suggestion(const std::string& text) {
    if (!input_line_ || !input_line_->text().empty())
        return;
    input_line_->set_suggestion(text);
}

void Tui::dismiss_next_suggestion() {
    if (input_line_)
        input_line_->clear_suggestion();
}

void Tui::run() {
    CommandLine cl;
    input_line_ = &cl;
    run_startup(cl);
    draft_store::DraftKeeper draft(active_workspace_root(), cl.text());

    while (!quit_) {
        // Deferred signal handling: the handler only set a flag (and restored
        // the terminal). Turn it into a graceful save + teardown here, on the
        // main thread, where file I/O and endwin are safe. Never returns.
        if (g_signal_state.consume())
            shutdown_from_signal(draft);

        const bool had_events = pump_io(cl);

        int ch = terminal_.read_key();
        if (ch == keys::kNone) {
            idle_tick(had_events, cl, draft);
            continue;
        }

        menu_->note_input(std::chrono::steady_clock::now());
        if (menu_->handle_key(ch))
            continue;

        if (handle_option_key(ch, cl))
            continue;

        if (handle_key_binding(ch, cl))
            continue;
        if (handle_ctrl_c(ch, cl) || handle_mouse(ch, cl))
            continue;

        CommandLine::Result result;
        switch (route_to_command_line(ch, cl, result)) {
        case detail::PromptOutcome::Consumed:
            break;
        case detail::PromptOutcome::Routed:
            // A submitted prompt is no longer an unsent draft. Clear before the
            // command runs: leaving a worktree must not see the draft it just
            // typed as uncommitted work.
            if (result.action == CommandLine::Result::Dispatch)
                draft.clear();
            run_prompt_action(result, cl);
            break;
        case detail::PromptOutcome::NotOurs:
            flush_if_dirty();
            break;
        }
    }
    draft.flush();
    input_line_ = nullptr;
}

// First paint, config, and the command tree. The registry and tree are built
// FIRST: refresh_completions rebuilds the tree from completions.json and then
// merges the live feeds (models, providers, policy rules, jobs, plugin states),
// and merging feeds before the rebuild wiped their leaves from the tree.
void Tui::run_startup(CommandLine& cl) {
    cl.set_multiline(cfg_.input_multiline);
    cl.set_max_lines(cfg_.input_max_lines);
    const std::string restored = draft_store::load(active_workspace_root());
    if (!restored.empty())
        cl.set_text(restored);
    render_engine_->request_git_refresh(
        active_workspace_root()); // worker-side: never blocks the first paint
    render_engine_->draw();       // first paint: nothing below this line may fork before it
    render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
    render_engine_->flush();
    if (!restored.empty()) {
        append_line(P_STATUS, "draft restored \u2014 Enter sends, Ctrl+J adds a line");
        render_engine_->draw();
    }
    // Sub-agent usage is reported from the shared executor's worker threads;
    // the owner window is resolved on the UI thread at drain time.
    subagents_.set_usage_sink([this](const agent::UsageSample& sample) {
        if (!router_)
            return;
        AgentEvent ev;
        ev.type = AgentEvent::Usage;
        ev.usage = sample;
        router_->enqueue_global(std::move(ev));
    });
    start_workspace_pass(); // git, but off this thread: reap, rebuild, record heads
    detect_server(false);
    terminal_.set_timeout(kTickTimeoutMs);

    build_settings();
    (void)commands(); // force command tree build
    // Load completion metadata from JSON (help text, choices, ranges). This is
    // the single source of truth for completion metadata — code edits cannot
    // break completion unless the JSON file is damaged.
    slash_dispatcher_->refresh_completions();

    // CommandLine is pure logic (no ncurses) and fully tested via e2e tests.
    cl.set_history(win().prompt_history);
    refresh_completion_context(cl);

    // After the first paint, never before it: retention is housekeeping, and a
    // directory walk is not a reason to delay the UI.
    log_retention_.start(true);
}

// Completion context from the command tree. This is the SINGLE source of
// completions — no duplicate logic in draw_drawer (see completion_context).
void Tui::refresh_completion_context(CommandLine& cl) {
    completion_context::Context ctx = completion_context::for_input(cl.text(), settings_);
    cl.set_completions(ctx.rows, ctx.prefix);

    // Provider tabs for the model drawer. Derived from the rows rather than from
    // the command path, so a namespace whose rows are plain names gets none and
    // keeps the arrow keys for the caret. Re-seeded on every keystroke: the
    // counts must follow the filter, and a provider that lost its last hit
    // leaves the list. CommandLine keeps the user's chosen tab by NAME across
    // the re-seed, so the selection is neither reset nor re-pointed at whichever
    // provider now happens to hold that index.
    const auto tabs = make_provider_tabs(ctx.rows, cfg_.provider_name, ctx.filter);
    cl.set_provider_tabs(tab_names(tabs));
    render_engine_->set_drawer_tabs(make_tab_strip(tabs, cl.provider_tab_index()));
    render_engine_->set_drawer_provider(cl.provider_tab_provider());
}

// Graceful teardown after a signal, on the main thread. Never returns: the
// process exits with the shell-conventional 128+signal status.
[[noreturn]] void Tui::shutdown_from_signal(draft_store::DraftKeeper& draft) {
    // Persist per-window conversation sessions. snapshot() races the worker, so
    // only save when it has finished (agent_busy_ is cleared as its last
    // action); a mid-run signal exits without the final turn's session —
    // bounded shutdown beats a torn save.
    draft.flush();
    cancel_all_runs();
    {
        std::scoped_lock lk(router_->mutex());
        router_->set_shutting_down(true);
        deny_all_pending_approvals(router_->queue());
        deny_all_pending_approvals(router_->pending_approvals());
        deny_all_pending_api_keys(router_->pending_api_keys());
    }
    // endwin() first: the session-save progress writes to stderr and must not
    // interleave with a terminal ncurses still controls.
    terminal_.stop();
    // Workers observe their per-agent tokens and exit promptly; a truly wedged
    // worker (blocked read) may outlive us — bounded shutdown still beats a torn
    // save, so only idle windows save.
    runs_.join_all();
    for (auto& w : window_manager_->all())
        if (w && w->agent && !runs_.busy(w->id))
            session_controller_->autosave(*w);
    session_controller_->save_workspace_now();
    _Exit(128 + g_signal_state.signal());
}

// Drain everything the workers posted, then apply the tick. Returns true when
// any event arrived, which decides how the idle branch repaints.
bool Tui::pump_io(CommandLine& cl) {
    const bool had_events = drain_events();
    drain_ui_posts();
    jobs_.check_timeouts();
    drain_pending_jobs();
    drain_pending_tasks();
    refresh_task_feed_if_changed();
    // Time-driven plugin work (a provider's balance refresh, say). The bar reads
    // what the tick cached; segments themselves never fetch.
    plugin_runtime_.tick();
    // Tool names can change from a plugin's worker — an MCP server that
    // connects after the frame that asked for it — so nothing calls "refresh"
    // at those sites any more. The tree is re-merged when the registry
    // generation moved on, which is the one signal that cannot be missed.
    if (const std::uint64_t gen = reg_.generation(); gen != tool_registry_generation_) {
        tool_registry_generation_ = gen;
        if (slash_dispatcher_)
            slash_dispatcher_->refresh_completions();
    }
    if (!input_fill_.empty()) {
        cl.set_text(input_fill_);
        input_fill_.clear();
    }
    return had_events;
}

namespace {

// Whether a resource viewer for this work was ever focused: a focused viewer
// keeps its final output instead of closing with the work.
bool resource_ever_focused(const WindowManager& windows, const std::string& kind,
                           const std::string& id) {
    for (const auto& window : windows.all())
        if (window->kind == Window::Kind::Resource && window->resource_kind == kind &&
            window->resource_id == id)
            return window->ever_focused;
    return false;
}

} // namespace

void Tui::auto_attach_resources() {
    const auto steps = plan_auto_attach(
        cfg_.work_auto_attach, jobs_.list(), tasks_->all(), auto_attached_,
        [this](const std::string& kind, const std::string& id) {
            return resource_ever_focused(*window_manager_, kind, id);
        },
        [this](const std::string& id) { return tasks_->backend_id(id); });
    // Only work that starts while the UI is up opens a viewer. Anything already
    // running when the first tick fires belongs to the work board; opening a
    // tab for it would replay history the user did not ask to see.
    if (!next_viewer_tick_) {
        for (const auto& step : steps)
            if (step.action == AutoAttachStep::Action::Open)
                auto_attached_.insert(step.key);
        return;
    }
    for (const auto& step : steps) {
        if (step.action == AutoAttachStep::Action::Open) {
            window_manager_->new_background_resource_window(step.kind, step.id, step.title);
            auto_attached_.insert(step.key);
            continue;
        }
        if (step.action == AutoAttachStep::Action::Review)
            window_manager_->finish_viewer(step.kind, step.id);
        if (step.action == AutoAttachStep::Action::Close)
            window_manager_->close_resource_window(step.kind, step.id);
        auto_attached_.erase(step.key);
    }
}

// Watch observers run in plugin worker threads and accumulate their spend in
// the watch service; drain it here, on the UI thread, into the owning window.
void Tui::poll_watch_usage() {
    auto* watch = dynamic_cast<agent::plugins::WatchPlugin*>(plugin_runtime_.find("watch"));
    if (!watch)
        return;
    for (auto& [owner_id, spent] : watch->take_usage()) {
        tui::Window* window = window_manager_->by_owner_id(owner_id);
        if (!window)
            continue;
        agent::UsageSample sample;
        sample.source = agent::UsageSource::Watch;
        sample.prompt_tokens = spent.prompt_tokens;
        sample.completion_tokens = spent.completion_tokens;
        tui::apply_usage(window->ledger, sample);
        window->usage = window->ledger.tree();
    }
}

// No key this tick: repaint what changed, and keep the clock, the pulse and the
// tool spinners alive. The transcript keeps its 150 ms cadence; the two rows
// that animate (the working line and the status bar) repaint on every tick, so
// the sweep moves in the event loop's own steps instead of jumping at 150 ms.
void Tui::idle_tick(bool had_events, CommandLine& cl, draft_store::DraftKeeper& draft) {
    const auto now = std::chrono::steady_clock::now();
    const bool hint_eligible = cl.text().empty() && !runs_.busy(win().id) && !modal_open() &&
                               !menu_->is_open() && !render_engine_->drawer_open();
    menu_->update_hint(now, hint_eligible && !had_events);

    // Continuous worker output must not starve tab cleanup.
    if (!next_viewer_tick_ || now >= *next_viewer_tick_) {
        auto_attach_resources();
        next_viewer_tick_ = now + std::chrono::milliseconds(200);
        window_manager_->tick_viewers(now);
    }
    if (had_events) {
        draw();
    } else {
        if (runs_.busy(win().id))
            render_engine_->tick_pulse();
        if (now - render_engine_->last_status_tick() > std::chrono::milliseconds(150)) {
            render_engine_->set_last_status_tick(now);
            router_->advance_tool_spinners();
            poll_watch_usage();
            log_retention_.poll();
            log_retention_.start(false);
            if (runs_.any_busy())
                render_engine_->draw();
            else {
                render_engine_->tick_clock();
                render_engine_->tick_status();
            }
        }
    }
    draft.update(active_workspace_root(), cl.text(), std::chrono::steady_clock::now());
    render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
    drain_pending_prompts(cl.text().empty());
    if (render_engine_->dirty())
        render_engine_->flush();
}

// A bracketed paste arrives as one burst behind ESC. Drain what is already
// readable: a paste starts with the marker, and anything else goes back so a
// lone ESC (or Alt+key) still reaches the binder unchanged.
namespace {

bool consume_paste(Terminal& term, CommandLine& cl) {
    std::vector<int> ready;
    for (int b = term.read_key_timeout(0); b != keys::kNone; b = term.read_key_timeout(0))
        ready.push_back(b);
    if (ready.empty())
        return false;

    BracketPasteDecoder decoder;
    char ignored = 0;
    decoder.feed(27, ignored);
    const PasteBurst burst = consume_paste_burst(decoder, ready);
    if (!burst.started) {
        for (auto it = ready.rbegin(); it != ready.rend(); ++it)
            term.push_key(*it);
        return false;
    }
    cl.on_paste(std::string(burst.insert.begin(), burst.insert.end()));
    while (decoder.pasting()) {
        const int b = term.read_key();
        if (b == keys::kNone)
            break;
        const PasteBurst more = consume_paste_burst(decoder, {b});
        cl.on_paste(std::string(more.insert.begin(), more.insert.end()));
    }
    return true;
}

} // namespace

// literal Option characters as UTF-8 (Option+1 = '¡' U+00A1, ...) instead of an
// ESC prefix. Assemble the sequence and normalize digit-row glyphs to the
// meta-digit path so Alt+number works with no terminal configuration. Other
// Option glyphs stay non-insertable, matching the prior drop of non-ASCII
// input. Returns true when the key was consumed here; `ch` is rewritten to the
// meta-digit code when one was assembled, and the caller carries on with it.
bool Tui::handle_option_key(int& ch, CommandLine& cl) {
    if (!option_key_decode::is_lead(static_cast<unsigned char>(ch)))
        return false;
    const int need = option_key_decode::continuation_bytes(static_cast<unsigned char>(ch));
    unsigned char seq[4] = {static_cast<unsigned char>(ch)};
    int got = 0;
    for (; got < need; ++got) {
        int b = terminal_.read_key_timeout(50);
        if (b == keys::kNone)
            break;
        if ((b & 0xC0) != 0x80) {
            terminal_.push_key(b); // not a continuation byte — don't eat the key
            break;
        }
        seq[got + 1] = static_cast<unsigned char>(b);
    }
    if (got != need)
        return true; // partial sequence: consumed, nothing to act on

    const uint32_t cp = option_key_decode::codepoint(seq, need);
    if (int d = macos_option_digit(cp); d >= 0) {
        ch = 0xB0 + d; // the meta-digit continues down the normal key path
        return false;
    }
    if (cp == kMacosOptionB) {
        InputState state;
        state.scope = "input";
        slash_dispatcher_->dispatch_key_action("ui.input.delete_word", "", 'b', cl, state);
        draw_input(cl.text(), cl.cursor(), cl.shadow());
        return true;
    }
    return true; // other Option glyphs stay dropped
}

// KeyBinder dispatch for window hotkeys (Alt+1..9, Ctrl+N, ESC+digit, ESC
// stateful). The KeyBinder is pure (no ncurses); the ESC followup read is
// terminal I/O and stays here.
bool Tui::handle_key_binding(int ch, CommandLine& cl) {
    // A bracketed paste is consumed here, before route_to_command_line applies
    // the composer settings. Read them first, or a paste after
    // /set input multiline off still inserts newlines.
    cl.set_multiline(cfg_.input_multiline);
    cl.set_max_lines(cfg_.input_max_lines);
    // ESC may be a bracketed paste rather than a key. Consume the burst here,
    // before the binder decides ESC means "toggle scroll mode".
    if (ch == 27 && consume_paste(terminal_, cl)) {
        refresh_completion_context(cl);
        render_engine_->set_drawer_open(cl.drawer_open());
        render_engine_->set_drawer_sel(cl.drawer_sel());
        render_engine_->draw();
        render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
        flush_if_dirty();
        return true;
    }

    InputState state;
    state.drawer_open = cl.drawer_open();
    // "busy" to the key layer means THE ACTIVE window's agent is running — it
    // drives ESC=cancel semantics only, never gating.
    state.busy = runs_.busy(win().id);
    state.scroll_mode = render_engine_->scroll_mode();
    state.window_count = window_manager_->count();
    state.has_pending_prompt = runs_.has_pending(win().id);
    state.scope = "input";

    KeyRead kr{ch, std::nullopt};
    if (ch == 27) {
        const int n = terminal_.read_key_timeout(200);
        // Only a key from the ESC vocabulary may be a prefix. Anything else
        // belongs to the line it was typed on: putting it back is what keeps a
        // Ctrl+C queued behind ESC (a fast Esc-then-quit) from being swallowed,
        // and keeps the character the user typed from vanishing.
        if (n != keys::kNone && esc_prefix_key(n))
            kr.followup = n;
        else if (n != keys::kNone)
            terminal_.push_key(n);
    }

    const agent::KeyBinding binding = key_binder_->dispatch(kr, state);
    if (binding.action.empty())
        return false;
    const bool handled =
        slash_dispatcher_->dispatch_key_action(binding.action, binding.arg, ch, cl, state);
    if (handled) {
        // A key can run any action, including a plugin command that appends a
        // status line. The input-only repaint left that line queued until the
        // next unrelated event, so the key looked dead.
        draw();
        draw_input(cl.text(), cl.cursor(), cl.shadow());
    }
    return handled;
}

// Ctrl+C cancels the active window's run; ESC only reaches this action when the
// binder saw the ACTIVE window busy, so it always cancels. Returns false when
// the key should fall through to the quit path instead.

bool Tui::cancel_active_run(int ch, CommandLine& cl) {
    if (ch == 3 && !runs_.busy(win().id))
        return false; // idle Ctrl+C: the quit path handles it
    // Cancels the ACTIVE window's run only: the slot flag drops its event stream
    // and the agent token aborts its loop and any in-flight cancellable tool
    // (via RunScope).
    if (win().agent)
        win().agent->request_cancel();
    runs_.request_cancel(win().id);
    // A watch is background work owned by this window, not a separate world:
    // the same gesture that stops the run stops it, and abandoning it means
    // the cancellation cannot wake the window with a completion turn.
    const int watches = cancel_owned_watches(plugin_runtime_, win().owner_id);
    append_line(P_STATUS, watches > 0 ? "cancelling run and watch…" : "cancelling…");
    render_engine_->draw();
    draw_input(cl.text(), cl.cursor(), cl.shadow());
    return true;
}

// Ctrl+C on an idle window: quit. When sibling windows are still running,
// quitting needs a confirm — the destructor then cancels and joins every
// worker. Returns true when the key was handled.
bool Tui::handle_ctrl_c(int ch, CommandLine& cl) {
    if (ch != 3)
        return false;
    const int watches = cancel_owned_watches(plugin_runtime_, win().owner_id);
    if (runs_.busy(win().id)) {
        if (win().agent)
            win().agent->request_cancel();
        runs_.request_cancel(win().id);
        append_line(P_STATUS, watches > 0 ? "cancelling run and watch…" : "cancelling…");
        render_engine_->draw();
        render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
        return true;
    }
    if (watches > 0) {
        // The window was idle, but it still had work of its own: Ctrl+C stops
        // that work rather than quitting the session out from under it.
        append_line(P_STATUS, "cancelled " + std::to_string(watches) +
                                  (watches == 1 ? " watch" : " watches"));
        render_engine_->draw();
        render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
        return true;
    }
    if (runs_.any_busy()) {
        ConfirmPanel q("Quit", std::to_string(runs_.busy_count()) +
                                   " agent(s) still running — quit anyway?");
        if (!q.run()) {
            redraw_after_modal();
            render_engine_->draw();
            draw_input(cl.text(), cl.cursor(), cl.shadow());
            return true;
        }
    }
    session_controller_->save_workspace_now();
    quit_ = true;
    return true;
}

// Mouse wheel: scroll the chat log (never prompt history). Wheel ticks arrive
// as KEY_MOUSE (alt-scroll is off), so this is the only place they can land;
// Up/Down keys keep their meaning. Button 1 on the top rail selects a session
// tab; the hit map is the one the last paint used, so a click cannot land on a
// tab the user is not looking at.
bool Tui::handle_mouse(int ch, CommandLine& cl) {
    if (ch != keys::kMouse)
        return false;
    keys::MouseEvent ev;
    if (!terminal_.read_mouse(ev))
        return true;
    const bool click = (ev.bstate & keys::kButton1) != 0;
    // The mark toggles the menu in both states, so it is hit-tested from the
    // painted layout rather than a fixed column: the rail insets the mark by one
    // while tabs are shown and paints it flush while the menu is open.
    if (click && render_engine_->mark_at(ev.x, ev.y)) {
        menu_->toggle();
        return true;
    }
    if (menu_->is_open()) {
        if (!click)
            return true;
        const auto hit = render_engine_->menu_hit(ev.x, ev.y);
        if (!hit) {
            menu_->close();
            return true;
        }
        return menu_->handle_hit(*hit);
    }
    const int delta = scroll_dispatch::wheel_delta(ev.bstate);
    if (delta != 0) {
        win().scroll_top = scroll_dispatch::clamped_scroll_top(win().scroll_top, delta,
                                                               render_engine_->max_scroll(win()));
        render_engine_->draw();
        render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
        return true;
    }
    if (!click)
        return true;
    return handle_tab_click(ev);
}

bool Tui::handle_tab_click(const keys::MouseEvent& ev) {
    if (render_engine_->tab_overflow_at(ev.x, ev.y)) {
        choose_open_tab();
        return true;
    }
    const auto close_id = render_engine_->tab_close_at(ev.x, ev.y);
    const auto id = close_id ? close_id : render_engine_->tab_at(ev.x, ev.y);
    if (!id)
        return true;
    const auto& all = window_manager_->all();
    const auto it =
        std::find_if(all.begin(), all.end(), [id](const auto& wp) { return wp && wp->id == *id; });
    if (it == all.end())
        return true;
    switch_to(static_cast<std::size_t>(it - all.begin()));
    if (close_id)
        close_window();
    return true;
}

void Tui::choose_open_tab() {
    std::vector<std::string> labels;
    std::vector<std::size_t> indices;
    const auto& all = window_manager_->all();
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (!all[i])
            continue;
        // The number is the window index, the same one Alt+number and the tab
        // rail use, so a temporary viewer is reachable from the overflow list.
        const std::string title = all[i]->title.empty() ? "chat" : all[i]->title;
        labels.push_back(std::to_string(i + 1) + " " + title);
        indices.push_back(i);
    }
    const int selected = ModalHost{}.choose("Open sessions", labels);
    if (selected >= 0 && static_cast<std::size_t>(selected) < indices.size())
        switch_to(indices[static_cast<std::size_t>(selected)]);
}

// In scroll mode the arrows and page keys move the window instead of the
// prompt. Returns true when the key was consumed here; the caller still runs the
// normal redraw path.
bool Tui::scroll_mode_nav(int ch) {
    if (!render_engine_->scroll_mode())
        return false;
    switch (ch) {
    case keys::kUp:
        win().scroll_top = std::max(0, win().scroll_top - 1);
        break;
    case keys::kDown:
        win().scroll_top += 1;
        break;
    case keys::kPPage:
        win().scroll_top = std::max(0, win().scroll_top - 10);
        break;
    case keys::kNPage:
        win().scroll_top = std::min(render_engine_->max_scroll(), win().scroll_top + 10);
        break;
    default:
        return false;
    }
    render_engine_->draw();
    return true;
}

// One entry per editing key: everything that needs more than a plain
// CommandLine call is handled around this table.
struct EditKey {
    int key;
    CommandLine::Result (CommandLine::*handler)();
};

const EditKey kEditKeys[] = {
    {'\t', &CommandLine::on_tab},           {keys::kUp, &CommandLine::on_up},
    {keys::kDown, &CommandLine::on_down},   {keys::kLeft, &CommandLine::on_left},
    {keys::kRight, &CommandLine::on_right}, {keys::kHome, &CommandLine::on_home},
    {keys::kEnd, &CommandLine::on_end},     {keys::kBackspace, &CommandLine::on_backspace},
    {127, &CommandLine::on_backspace},      {8, &CommandLine::on_backspace},
    {1, &CommandLine::on_ctrl_a},           {5, &CommandLine::on_ctrl_e},
    {11, &CommandLine::on_ctrl_k},          {20, &CommandLine::on_ctrl_t},
    {21, &CommandLine::on_ctrl_u},          {23, &CommandLine::on_ctrl_w},
    {25, &CommandLine::on_ctrl_y},          {31, &CommandLine::on_undo},
    {4, &CommandLine::on_ctrl_d},
};

namespace {

bool route_edit_key(int ch, CommandLine& cl, CommandLine::Result& result) {
    for (const EditKey& b : kEditKeys) {
        if (b.key == ch) {
            result = (cl.*b.handler)();
            return true;
        }
    }
    return false;
}

// LF is Ctrl+J (and Shift+Enter on terminals that send it): a new line in the
// composer. CR / KEY_ENTER submits. With the composer off, LF keeps its old
// meaning, so single-line behaviour is untouched.
bool route_submit_key(int ch, CommandLine& cl, CommandLine::Result& result) {
    if (ch == 10 && cl.multiline()) {
        result = cl.on_newline();
        return true;
    }
    if (ch != 10 && ch != 13 && ch != keys::kEnter)
        return false;
    result = cl.on_enter();
    return true;
}

} // namespace

// Route a key to CommandLine (pure logic, unit tested).
detail::PromptOutcome Tui::route_to_command_line(int ch, CommandLine& cl,
                                                 CommandLine::Result& result) {
    // One place reads the composer settings, so /set input multiline applies to
    // the very next key rather than to the next launch.
    cl.set_multiline(cfg_.input_multiline);
    cl.set_max_lines(cfg_.input_max_lines);
    render_engine_->set_input_max_lines(cfg_.input_max_lines);

    if (scroll_mode_nav(ch))
        return detail::PromptOutcome::Routed; // redrawn; no CommandLine action

    if (route_edit_key(ch, cl, result))
        return detail::PromptOutcome::Routed;

    // Ctrl-G: send the line as typed, bypassing the completion drawer. The
    // help line has promised this key; without it, Enter while the drawer is
    // open dispatches the highlighted row and a free-form argument never
    // reaches the handler.
    if (ch == 7) {
        cl.on_escape();
        result = cl.on_enter();
        return detail::PromptOutcome::Routed;
    }

    if (route_submit_key(ch, cl, result)) {
        if (render_engine_->scroll_mode()) {
            render_engine_->set_scroll_mode(false);
            render_engine_->draw();
        }
        return detail::PromptOutcome::Routed;
    }

    if (ch == 18) {
        append_line(P_STATUS, "Ctrl-R: not yet implemented");
        render_engine_->draw();
        render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
        return detail::PromptOutcome::Consumed;
    }

    if (ch >= 32 && ch <= 126) {
        result = cl.on_char(static_cast<char>(ch));
        return detail::PromptOutcome::Routed;
    }
    return detail::PromptOutcome::NotOurs;
}

// CommandLine produced a result: sync the drawer, then act on it.
void Tui::run_prompt_action(const CommandLine::Result& result, CommandLine& cl) {
    // Update completion context for shadow computation.
    refresh_completion_context(cl);
    // CommandLine owns the drawer logic now; mirror its state into the renderer.
    render_engine_->set_drawer_open(cl.drawer_open());
    render_engine_->set_drawer_sel(cl.drawer_sel());
    switch (result.action) {
    case CommandLine::Result::Dispatch:
        dispatch_prompt(result.dispatch_text, cl);
        return;
    case CommandLine::Result::ShowPopup:
        show_prompt_popup(cl);
        return;
    case CommandLine::Result::ShowHelpPage:
        show_prompt_help(result, cl);
        return;
    default:
        break;
    }
    render_engine_->draw();
    render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
    flush_if_dirty();
}

// Remember the prompt, then run it: a slash command, or an agent turn.
void Tui::dispatch_prompt(const std::string& text, CommandLine& cl) {
    if (win().kind == Window::Kind::Resource && !text.empty() && text[0] != '/') {
        append_line(P_STATUS, "resource view is read-only; /window close to detach");
        draw();
        return;
    }
    auto& ph = win().prompt_history;
    if (!text.empty() && (ph.empty() || ph.back() != text)) {
        ph.push_back(text);
        if (ph.size() > 100)
            ph.erase(ph.begin());
    }
    win().history_pos = ph.size();
    cl.set_history(ph);
    if (!handle_slash(text))
        send_async(text);
    render_engine_->draw();
    render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
}

// '@' picks a workspace file; anything else picks a command from the palette.
void Tui::show_prompt_popup(CommandLine& cl) {
    if (!cl.text().empty() && cl.text().back() == '@')
        pick_reference_file(cl);
    else
        pick_command(cl);
    render_engine_->draw();
    render_engine_->draw_input(cl.text(), cl.cursor(), cl.shadow());
}

void Tui::pick_reference_file(CommandLine& cl) {
    namespace fs = std::filesystem;
    agent::ScopedProjectRoot project_guard(win().project_root);
    const std::string root = agent::Workspace::project_root();
    std::vector<std::string> items;
    for (const auto& e : fs::directory_iterator(root)) {
        std::string name = e.path().filename().string();
        if (name.front() == '.')
            continue;
        if (fs::is_directory(e))
            name += "/";
        items.push_back(name);
    }
    std::sort(items.begin(), items.end());
    if (items.empty())
        return;
    const int sel = menu_select("reference file:", items);
    if (sel < 0 || sel >= static_cast<int>(items.size()))
        return;
    std::string ref = items[sel];
    if (ref.back() == '/')
        ref.pop_back();
    cl.set_text_and_cursor(cl.text() + ref, cl.text().size() + ref.size());
}

void Tui::pick_command(CommandLine& cl) {
    const std::string tok = palette::token(cl.text());
    auto matches = render_engine_->filter_commands(tok);
    if (matches.empty())
        return;
    std::vector<std::string> items;
    items.reserve(matches.size());
    for (auto* c : matches)
        items.emplace_back(palette::usage(*c) + "  " + c->help);
    menu_select("options:", items);
}

// '?' opens the man page for the node; leaves fall back to a one-line status,
// then to cmd_help for top-level commands.
void Tui::show_prompt_help(const CommandLine::Result& result, CommandLine& cl) {
    const std::string help_key = help_page::key_from_node(result.help_node);
    std::vector<std::string> page = help_page::build(settings_, help_key);
    if (!page.empty()) {
        info_dialog(help_key, page);
        redraw_after_modal();
        render_engine_->draw();
        draw_input(cl.text(), cl.cursor(), cl.shadow());
        return;
    }
    const std::string msg = help_page::fallback_line(settings_, help_key);
    if (!msg.empty()) {
        append_line(P_STATUS, msg);
        render_engine_->draw();
        draw_input(cl.text(), cl.cursor(), cl.shadow());
        return;
    }
    slash_dispatcher_->cmd_help(help_page::command_from_node(result.help_node));
    render_engine_->draw();
    draw_input(cl.text(), cl.cursor(), cl.shadow());
}

void Tui::flush_if_dirty() {
    if (render_engine_->dirty()) {
        render_engine_->flush();
        render_engine_->clear_dirty();
    }
}

void Tui::redraw_after_modal() {
    session_controller_->redraw_after_modal();
}
void Tui::autosave() {
    session_controller_->autosave();
}
void Tui::autosave(Window& w) {
    session_controller_->autosave(w);
}
void Tui::load_session(const std::string& id) {
    session_controller_->load_session(id);
}
void Tui::flush() {
    terminal_.flush();
}

void Tui::draw() {
    // A notice produced while the welcome mural was active has been waiting for
    // a window that shows scrollback; this is where every path ends up, so it
    // lands on the first paint that can show it.
    flush_workspace_notice();
    refresh_active_resource();
    render_engine_->draw();
}
void Tui::draw_input(const std::string& s, size_t cursor, const std::string& shadow) {
    render_engine_->draw_input(s, cursor, shadow);
}
void Tui::build_settings() {
    slash_dispatcher_->build_settings();
}
bool Tui::drain_events() {
    return router_->drain_events();
}
const std::vector<tui::Command>& Tui::commands() {
    return slash_dispatcher_->commands();
}
bool Tui::handle_slash(const std::string& line) {
    agent::ScopedProjectRoot project_guard(win().project_root);
    agent::RunScope scope;
    scope.owner_id = &win().owner_id;
    scope.project_root = &win().project_root;
    scope.workspace_root = &win().root;
    scope.cancel_token = &cfg_.cancel_token;
    agent::ScopedRunScope run_guard(scope);
    return slash_dispatcher_->handle_slash(line);
}
void Tui::register_action(const std::string& action, std::function<void(const std::string&)> fn) {
    slash_dispatcher_->register_action(action, std::move(fn));
}
bool Tui::busy_reject(const std::string& what) {
    return slash_dispatcher_->busy_reject(what);
}
void Tui::refresh_model_list() {
    slash_dispatcher_->refresh_model_list();
}
void Tui::refresh_policy_feed() {
    slash_dispatcher_->refresh_policy_feed();
}
void Tui::refresh_provider_feed() {
    slash_dispatcher_->refresh_provider_feed();
}

void Tui::refresh_plugin_feed() {
    if (feed_manager_)
        feed_manager_->refresh_plugin_feed();
}
void Tui::cmd_model_set(const std::string& arg) {
    slash_dispatcher_->cmd_model_set(arg);
}
void Tui::cmd_provider(const std::string& arg) {
    slash_dispatcher_->cmd_provider(arg);
}
void Tui::show_plugin(const std::string& id) {
    slash_dispatcher_->show_plugin(id);
}
void Tui::report_toolset_audit() {
    slash_dispatcher_->report_toolset_audit();
}
void Tui::set_plugin(const std::string& id, bool on) {
    slash_dispatcher_->set_plugin(id, on);
    load_key_bindings();
}
void Tui::open_panels(const std::string& id) {
    const std::string shown = panel_view(plugin_runtime_.panels(), id);
    if (shown.empty()) {
        append_line(P_STATUS, "no panels registered");
        return;
    }
    // The panel view owns the screen while it is up; repaint around it.
    redraw_after_modal();
}
// A plugin's question: post it to the same queue the worker-side asks use, then
// block until the UI thread answers. Returning early while shutting down is the
// difference between a stopped shutdown and a hung one.
AskAnswer Tui::request_ask(const std::shared_ptr<AgentEvent>& ev) {
    // Before the router exists (activation) or after it stops (shutdown) there
    // is no one to answer: fail closed rather than block forever.
    if (!router_ || router_->shutting_down())
        return {};
    std::shared_future<AskAnswer> answer = ev->ask_promise->get_future().share();
    router_->push(*ev);
    return answer.get();
}

void Tui::notify_from_plugin(agent::UiLevel level, const std::string& message) {
    const int color = level == agent::UiLevel::Info ? P_STATUS : P_USER;
    const std::string line = level == agent::UiLevel::Info
                                 ? message
                                 : std::string(agent::to_string(level)) + ": " + message;
    post_to_ui_thread([this, color, line] { append_line(color, line); });
}

void Tui::post_to_ui_thread(std::function<void()> work) {
    std::scoped_lock lk(ui_posts_->mtx);
    if (ui_posts_->alive)
        ui_posts_->queue.push_back(std::move(work));
}

std::function<void(std::function<void()>)> Tui::ui_poster() {
    return [posts = ui_posts_](std::function<void()> work) {
        std::scoped_lock lk(posts->mtx);
        if (posts->alive)
            posts->queue.push_back(std::move(work));
    };
}

void Tui::drain_ui_posts() {
    std::vector<std::function<void()>> work;
    {
        std::scoped_lock lk(ui_posts_->mtx);
        if (ui_posts_->queue.empty())
            return;
        work.swap(ui_posts_->queue);
    }
    for (auto& fn : work) {
        try {
            fn();
        } catch (...) {
            // A plugin's posted callable is plugin code: a throw is a lost
            // repaint, never a dead UI thread.
        }
    }
}

void Tui::apply_policy_rule(const std::string& name, const std::string& lvl) {
    slash_dispatcher_->apply_policy_rule(name, lvl);
}
void Tui::show_policy_rule(const std::string& name) {
    slash_dispatcher_->show_policy_rule(name);
}

Window* Tui::window_by_id(size_t id) {
    return find_window(window_manager_->all(), id);
}

} // namespace tui
