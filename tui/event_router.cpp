#include "event_router.h"
#include "tui.h"
#include "tool_display.h"
#include "confirm_panel.h"
#include "widgets.h"
#include "textutil.h"

#include <iterator>
#include <unordered_set>
#include <utility>

namespace tui {

EventRouter::EventRouter(Tui& tui) : tui_(tui) {}

void EventRouter::push(AgentEvent ev) {
    std::scoped_lock lk(mtx_);
    queue_.push(std::move(ev));
}

std::vector<AgentEvent> EventRouter::pop_all() {
    std::vector<AgentEvent> out;
    std::scoped_lock lk(mtx_);
    while (!queue_.empty()) {
        out.push_back(std::move(queue_.front()));
        queue_.pop();
    }
    return out;
}

bool EventRouter::empty() const {
    std::scoped_lock lk(mtx_);
    return queue_.empty();
}

void EventRouter::shutdown_queues(std::queue<AgentEvent>& pending_approvals,
                                  std::queue<AgentEvent>& pending_api_keys,
                                  std::queue<AgentEvent>& pending_asks) {
    std::scoped_lock lk(mtx_);
    shutting_down_ = true;
    deny_all_pending_approvals(queue_);
    deny_all_pending_approvals(pending_approvals);
    deny_all_pending_api_keys(pending_api_keys);
    deny_all_pending_asks(pending_asks);
}

EventRouter::PushFn EventRouter::make_push(size_t window_id, const std::atomic<bool>& cancel) {
    return [this, window_id, &cancel](AgentEvent ev) {
        // A cancelled window's trailing events are dropped; sibling windows
        // keep streaming — cancel is per-slot, never global. Read the slot's
        // atomic directly: the registry map lock is held across joins.
        if (cancel.load())
            return;
        ev.window_id = window_id;
        std::scoped_lock lk(mtx_);
        queue_.push(std::move(ev));
    };
}

std::function<void(const agent::UsageSample&)> EventRouter::emit_usage(const PushFn& push) {
    return [push](const agent::UsageSample& sample) {
        AgentEvent ev;
        ev.type = AgentEvent::Usage;
        ev.usage = sample;
        push(std::move(ev));
    };
}

std::function<void(const std::string&)> EventRouter::emit_text(const PushFn& push,
                                                               AgentEvent::Type type) {
    return [push, type](const std::string& text) {
        AgentEvent ev;
        ev.type = type;
        ev.text = text;
        push(std::move(ev));
    };
}

std::function<void(const std::string&)> EventRouter::debug_sink(const PushFn& push) {
    return [this, push](const std::string& text) {
        if (!tui_.cfg_.debug)
            return;
        AgentEvent ev;
        ev.type = AgentEvent::Status;
        ev.text = "debug: " + text;
        push(std::move(ev));
    };
}

void EventRouter::wire_stream_hooks(agent::AgentHooks& hooks, const PushFn& push) {
    hooks.on_reasoning = emit_text(push, AgentEvent::Reasoning);
    hooks.on_token = emit_text(push, AgentEvent::Token);
    hooks.on_status = emit_text(push, AgentEvent::Status);
    hooks.on_assistant = emit_text(push, AgentEvent::Assistant);
    hooks.on_suggestion = emit_text(push, AgentEvent::Suggestion);
    hooks.on_state = [push](agent::RunState s) {
        AgentEvent ev;
        ev.type = AgentEvent::StateChange;
        ev.state = s;
        push(std::move(ev));
    };
    hooks.on_stats = [push](const agent::Stats& s) {
        AgentEvent ev;
        ev.type = AgentEvent::Stats;
        ev.stats = s;
        push(std::move(ev));
    };
    hooks.on_usage = emit_usage(push);
    hooks.on_tool_call = [push](const std::string& n, const agent::json& a) {
        AgentEvent ev;
        ev.type = AgentEvent::ToolCall;
        ev.tool_name = n;
        ev.tool_args = a;
        push(std::move(ev));
    };
    hooks.on_tool_result = [push](const std::string& n, const agent::ToolResult& r,
                                  const agent::json& a) {
        AgentEvent ev;
        ev.type = AgentEvent::ToolResult;
        ev.tool_name = n;
        ev.tool_args = a;
        ev.tool_result = r;
        push(std::move(ev));
    };
    // The agent's diagnostics sink, wired here so `/set debug on` shows what the
    // loop is doing while it happens (iteration counts, gate decisions, repairs)
    // instead of leaving it to the transcript on disk.
    hooks.on_debug = debug_sink(push);
}

namespace {

// Queue an event for the UI thread. False when the router is shutting down, in
// which case the caller must answer with its own fallback rather than block.
bool enqueue_event(EventRouter& router, AgentEvent& ev, size_t window_id) {
    std::scoped_lock lk(router.mutex());
    if (router.shutting_down())
        return false;
    ev.window_id = window_id;
    router.queue().push(std::move(ev));
    return true;
}

} // namespace

void EventRouter::wire_blocking_hooks(agent::AgentHooks& hooks, size_t window_id,
                                      const std::atomic<bool>& cancel) {
    hooks.on_approval = [this, window_id, &cancel](const std::string& name, const agent::json& args,
                                                   const std::string& summary) -> agent::Approval {
        if (cancel.load())
            return agent::Approval::Deny;
        auto p = std::make_shared<std::promise<agent::Approval>>();
        auto f = p->get_future();
        AgentEvent ev;
        ev.type = AgentEvent::Approval;
        ev.text = summary;
        ev.approval_promise = p;
        (void)name;
        (void)args;
        return enqueue_event(*this, ev, window_id) ? f.get() : agent::Approval::Deny;
    };

    hooks.on_api_key = [this, window_id, &cancel](const std::string& reason) -> std::string {
        if (cancel.load())
            return "";
        auto p = std::make_shared<std::promise<std::string>>();
        auto f = p->get_future();
        AgentEvent ev;
        ev.type = AgentEvent::ApiKey;
        ev.text = reason;
        ev.api_key_promise = p;
        return enqueue_event(*this, ev, window_id) ? f.get() : std::string();
    };
}

agent::AgentHooks EventRouter::make_hooks(size_t window_id, const std::atomic<bool>& cancel) {
    agent::AgentHooks hooks;
    const PushFn push = make_push(window_id, cancel);
    wire_stream_hooks(hooks, push);
    wire_blocking_hooks(hooks, window_id, cancel);
    return hooks;
}

// Event types handled inline on the UI thread, as a table rather than a chain of
// twelve identical branches: AgentEvent::Type is a contiguous enum, so indexing by
// it is safe, and the mapping from event to handler becomes data you can read in
// one pass. Types the UI does not handle inline (Approval, ApiKey, Ask) are absent
// and fall through to the deferred path.
bool EventRouter::handle_window_event(Window* w, AgentEvent& ev) {
    using Handler = void (EventRouter::*)(Window*, const AgentEvent&);
    static constexpr Handler kInline[] = {
        /* Token */ &EventRouter::on_token,
        /* Reasoning */ &EventRouter::on_reasoning,
        /* StateChange */ &EventRouter::handle_state_change,
        /* ToolCall */ &EventRouter::on_tool_call,
        /* ToolResult */ &EventRouter::on_tool_result,
        /* Status */ &EventRouter::handle_status,
        /* Stats */ &EventRouter::handle_stats,
        /* Assistant */ &EventRouter::on_assistant,
        /* Approval */ nullptr,
        /* ApiKey */ nullptr,
        /* Ask */ nullptr,
        /* Error */ &EventRouter::on_error,
        /* Done */ &EventRouter::on_done,
        /* CompressResult */ &EventRouter::on_compress_result,
        /* Usage */ &EventRouter::handle_usage,
        /* Suggestion */ &EventRouter::on_suggestion,
    };
    static_assert(std::size(kInline) == static_cast<size_t>(AgentEvent::Suggestion) + 1,
                  "every AgentEvent::Type needs a row, or the table is indexed wrong");
    const auto index = static_cast<size_t>(ev.type);
    if (index >= std::size(kInline) || kInline[index] == nullptr)
        return false;
    (this->*kInline[index])(w, ev);
    return true;
}

void EventRouter::mark_needs_input(const AgentEvent& ev) {
    Window* w = tui_.window_by_id(ev.window_id);
    if (w && w != &tui_.win())
        w->attention = Window::Attention::NeedsInput;
}

void EventRouter::clear_needs_input(const AgentEvent& ev) {
    Window* w = tui_.window_by_id(ev.window_id);
    if (w && w->attention == Window::Attention::NeedsInput)
        w->attention = Window::Attention::None;
}

bool EventRouter::defer_event(AgentEvent&& ev) {
    switch (ev.type) {
    case AgentEvent::Approval:
        mark_needs_input(ev);
        defer_or_resolve_approval(std::move(ev));
        return true;
    case AgentEvent::ApiKey:
        mark_needs_input(ev);
        defer_or_resolve_api_key(std::move(ev));
        return true;
    case AgentEvent::Ask:
        mark_needs_input(ev);
        defer_or_resolve_ask(std::move(ev));
        return true;
    default:
        return false;
    }
}

bool EventRouter::drain_events() {
    std::vector<AgentEvent> batch = pop_all();

    if (batch.empty())
        return false;

    // Wrapping a growing Markdown preview for every delta blocks input even
    // when the stream belongs to a background tab. Keep delta accounting and
    // ordering, but settle the viewport only once per window per stream burst.
    std::unordered_set<size_t> pending;
    auto settle = [&](Window& w) {
        if (pending.erase(w.id))
            w.scroll_top = tui_.render_engine_->max_scroll(w);
    };
    for (auto& ev : batch) {
        Window* w = route_event(tui_.window_manager_->all(), ev, tui_.window_manager_->active());
        if (w && (ev.type == AgentEvent::Token ||
                  (ev.type == AgentEvent::Reasoning && tui_.render_engine_->show_reasoning())))
            pending.insert(w->id);
        // Each stream chunk also emits a state change. It has no transcript row.
        else if (w && ev.type != AgentEvent::StateChange)
            settle(*w); // A following status line needs the previous live edge.
        if (handle_window_event(w, ev))
            continue;
        defer_event(std::move(ev));
    }

    for (const auto& window : tui_.window_manager_->all())
        settle(*window);
    pump_pending_approvals();
    pump_pending_api_keys();
    pump_pending_asks();
    return true;
}

void EventRouter::handle_state_change(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    w->state = ev.state;
    if (ev.state == agent::RunState::Idle || ev.state == agent::RunState::Error) {
        w->running_tool.clear();
        w->running_intent.clear();
    }
}

void EventRouter::handle_status(Window* w, const AgentEvent& ev) {
    // Worker status belongs to the conversation that emitted it.
    if (w)
        tui_.append_line_to(*w, P_STATUS, ev.text);
}

void EventRouter::handle_stats(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    w->stats = ev.stats;
    if (ev.stats.prompt_tokens >= 0) {
        w->ctx_used.store(ev.stats.prompt_tokens);
        w->live_ctx_offset = 0;
    }
}

void EventRouter::handle_usage(Window* w, const AgentEvent& ev) {
    Window* target = ev.usage.source == agent::UsageSource::Subagent
                         ? tui_.window_manager_->by_owner_id(ev.usage.owner_id)
                         : w;
    if (!target)
        return;
    apply_usage(target->ledger, ev.usage);
    target->usage = target->ledger.tree();
}

void EventRouter::enqueue_global(AgentEvent ev) {
    std::scoped_lock lk(mtx_);
    if (shutting_down_)
        return;
    queue_.push(std::move(ev));
}

void EventRouter::defer_or_resolve_approval(AgentEvent ev) {
    // While a modal dialog is open the main thread is not in the event loop;
    // queue the approval so we don't nest ncurses dialogs or deadlock the
    // worker on its promise. Resolved in redraw_after_modal() once the modal
    // closes.
    if (modal_open()) {
        pending_approvals_.push(std::move(ev));
        return;
    }
    resolve_approval(ev);
}

void EventRouter::defer_or_resolve_api_key(AgentEvent ev) {
    if (modal_open()) {
        pending_api_keys_.push(std::move(ev));
        return;
    }
    resolve_api_key(ev);
}

void EventRouter::defer_or_resolve_ask(AgentEvent ev) {
    // A plugin's question while a modal is already up queues the same way, so we
    // never nest ncurses dialogs or deadlock its worker.
    if (modal_open()) {
        pending_asks_.push(std::move(ev));
        return;
    }
    resolve_ask(ev);
}

void EventRouter::pump_pending_approvals() {
    // Resolve any approvals queued while a modal was open. Only one per pump
    // so a nested approval (during the approval dialog) queues and resolves
    // on a later tick rather than re-entering this loop.
    if (modal_open() || pending_approvals_.empty())
        return;
    AgentEvent ev = std::move(pending_approvals_.front());
    pending_approvals_.pop();
    resolve_approval(ev);
}

void EventRouter::resolve_approval(const AgentEvent& ev) {
    // A background worker's approval belongs to the window that owns the
    // worker. If that window closed while the question was queued, nobody can
    // answer for it; the active tab is not a substitute.
    if (!ev.owner_id.empty() && !tui_.window_manager_->by_owner_id(ev.owner_id)) {
        tui_.append_line(P_STATUS, "approval denied: the worker's owner window has closed");
        if (ev.approval_promise)
            ev.approval_promise->set_value(agent::Approval::Deny);
        clear_needs_input(ev);
        return;
    }
    // With concurrent per-window runs, name the asking window — an approval
    // dialog with no origin would be unanswerable ("who wants to run this?").
    std::string prompt = ev.text;
    if (Window* w = tui_.window_by_id(ev.window_id))
        prompt = "[" + w->title + "] " + ev.text;
    agent::Approval d = approve_dialog(prompt, tui_.policy_timeout_, 0);
    const char* verdict = "denied";
    if (d == agent::Approval::AllowOnce)
        verdict = "allowed once";
    else if (d == agent::Approval::AllowSession)
        verdict = "allowed session";
    else if (d == agent::Approval::AlwaysAllow)
        verdict = "always allow";
    else if (d == agent::Approval::AlwaysDeny)
        verdict = "always deny";
    tui_.append_line(P_STATUS, std::string("approval: ") + verdict + "  (" + ev.text + ")");
    if (ev.approval_promise)
        ev.approval_promise->set_value(d);
    clear_needs_input(ev);
}

void EventRouter::pump_pending_asks() {
    // Same cadence as the other deferred questions: one per tick, so a question
    // asked from inside a dialog's handler queues rather than re-entering.
    if (modal_open() || pending_asks_.empty())
        return;
    AgentEvent ev = std::move(pending_asks_.front());
    pending_asks_.pop();
    resolve_ask(ev);
}

void EventRouter::pump_pending_api_keys() {
    // Resolve key requests queued while a modal was open (same cadence as
    // pending approvals: one per pump).
    if (modal_open() || pending_api_keys_.empty())
        return;
    AgentEvent ev = std::move(pending_api_keys_.front());
    pending_api_keys_.pop();
    resolve_api_key(ev);
}

// A plugin's question, answered with the modal that matches it. The plugin's
// worker is blocked on the promise throughout; the answer is always set, even
// on cancel, so no plugin thread is left waiting.
void EventRouter::resolve_ask(const AgentEvent& ev) {
    AskAnswer answer;
    switch (ev.ask_kind) {
    case AgentEvent::AskText:
    case AgentEvent::AskSecret: {
        std::vector<FieldSpec> fields{
            {ev.ask_spec.prompt.empty() ? std::string("Value") : ev.ask_spec.prompt,
             ev.ask_spec.initial, ev.ask_kind == AgentEvent::AskSecret}};
        if (form_edit(ev.ask_spec.title.empty() ? "Input" : ev.ask_spec.title, fields))
            answer.text = fields[0].value;
        break;
    }
    case AgentEvent::AskChoose:
        answer.index = menu_select(ev.choose_spec.title, ev.choose_spec.choices);
        break;
    case AgentEvent::AskConfirm: {
        ConfirmPanel confirm(ev.confirm_spec.title, ev.confirm_spec.message);
        answer.confirmed = confirm.run();
        break;
    }
    }
    if (ev.ask_promise)
        ev.ask_promise->set_value(answer);
    clear_needs_input(ev);
}

void EventRouter::resolve_api_key(const AgentEvent& ev) {
    // Runs on the UI thread. The provider editor persists a different key and
    // hands it to the waiting agent worker. An empty result means the user
    // cancelled, or confirmed the key the endpoint just refused.
    if (!ev.owner_id.empty() && !tui_.window_manager_->by_owner_id(ev.owner_id)) {
        tui_.append_line(P_STATUS, "API key request cancelled: the worker's owner window closed");
        if (ev.api_key_promise)
            ev.api_key_promise->set_value(std::string());
        clear_needs_input(ev);
        return;
    }
    std::string key = tui_.prompt_api_key(ev.text);
    if (!key.empty()) {
        tui_.append_line(P_STATUS,
                         "API key updated for provider '" + tui_.cfg_.provider_name + "'");
    } else {
        tui_.append_line(P_STATUS, "API key request cancelled: " + ev.text);
    }
    if (ev.api_key_promise)
        ev.api_key_promise->set_value(std::move(key));
    clear_needs_input(ev);
}

void EventRouter::on_reasoning(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    // Hidden display means no live view and no fold summary, so the deltas are
    // not tracked at all.
    if (!tui_.render_engine_->show_reasoning())
        return;
    w->reason.append(ev.text);
}

void EventRouter::on_token(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    tui_.render_engine_->clear_working(); // output is displaying — row retires
    tui_.fold_reasoning(*w);
    w->stream_color = P_ASSISTANT;
    w->stream_buf += ev.text;
    w->live_ctx_offset += (static_cast<long>(ev.text.size()) / 4) + 1;
}

void EventRouter::on_tool_call(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    w->running_tool = ev.tool_name;
    w->running_tool_desc = tool_display::describe_tool_call(ev.tool_name, ev.tool_args, tui_.reg_);
    // The narration before the call is the model's own explanation of why the
    // tool is running. Capture it before flush_stream() consumes the buffer.
    w->running_intent = tool_display::intent_from_narration(w->stream_buf);
    tui_.render_engine_->mark_working();
    tui_.flush_stream(*w);
    // One "open" line per advertised call, animated together: round
    // spinner + a human description of what is actually running
    // (bash -> the command, read/write -> path, search -> pattern).
    PendingToolLine pt;
    pt.name = ev.tool_name;
    pt.fingerprint = ev.tool_args.dump();
    pt.frame = 0;
    pt.tail = " " + tool_display::describe_tool_call(ev.tool_name, ev.tool_args, tui_.reg_);
    pt.intent = w->running_intent;
    const char* frame = text::glyph::spinner_round(0);
    pt.window_id = ev.window_id;
    pt.index = tui_.append_line_to(*w, P_STATUS, std::string(frame) + pt.tail);
    pending_tools_.push_back(std::move(pt));
}

void EventRouter::on_tool_result(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    // Summary line: colored success/failure icon + one-line report,
    // closed IN PLACE on the open line (single line per tool call).
    rich::Line summary =
        tool_display::result_line(ev.tool_name, ev.tool_args, ev.tool_result.ok,
                                  ev.tool_result.output, ev.tool_result.error, tui_.reg_);
    // Match the pending line for this call (same window + name + args, FIFO).
    size_t match = find_pending_tool(ev.window_id, ev.tool_name, ev.tool_args.dump());
    if (match != std::string::npos) {
        auto& pt = pending_tools_[match];
        Window* ow = tui_.window_by_id(pt.window_id);
        if (ow && pt.index < ow->lines.size()) {
            size_t li = pt.index;
            // Close in place: keep the open line's timestamp run.
            ow->lines[li] = tool_display::close_tool_line(ow->lines[li], std::move(summary));
        } else {
            tui_.append_rich_to(*w, summary);
        }
        pending_tools_.erase(pending_tools_.begin() + match);
    } else {
        tui_.append_rich_to(*w, summary);
    }
    // The working row reflects the active call; when results close out of
    // order mid-batch, promote the next queued call of this window so the
    // verb and task text stay live until the whole batch finishes.
    w->running_tool.clear();
    w->running_tool_desc.clear();
    w->running_intent.clear();
    for (const auto& pt : pending_tools_) {
        if (pt.window_id == ev.window_id && !pt.name.empty()) {
            w->running_tool = pt.name;
            w->running_tool_desc = pt.tail.size() > 1 ? pt.tail.substr(1) : "";
            w->running_intent = pt.intent;
            break;
        }
    }
    // Tool may have modified files — refresh git state for prompt. Worker-side:
    // this runs after every tool result, so it must not fork on the UI thread.
    tui_.render_engine_->request_git_refresh(tui_.active_workspace_root());
}

void EventRouter::on_suggestion(Window* w, const AgentEvent& ev) {
    if (!w || w != &tui_.win() || ev.text.empty())
        return;
    tui_.show_next_suggestion(ev.text);
}

void EventRouter::on_assistant(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    if (w->stream_buf.empty())
        tui_.append_markdown(*w, ev.text);
}

void EventRouter::on_error(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    w->state = agent::RunState::Error;
    if (w != &tui_.win())
        w->attention = Window::Attention::Error;
    tui_.flush_stream(*w);
    tui_.append_line_to(*w, P_STATUS, std::string("error: ") + ev.error_msg);
}

void EventRouter::on_done(Window* w, const AgentEvent&) {
    if (!w)
        return;
    w->attention = Window::after_done(w == &tui_.win(), w->state, w->attention);
    if (w->state != agent::RunState::Error)
        w->state = agent::RunState::Idle;
    w->running_tool.clear();
    w->running_intent.clear();
    tui_.flush_stream(*w, true);
    w->dirty = true;
    tui_.autosave(*w);
}

void EventRouter::on_compress_result(Window* w, const AgentEvent& ev) {
    if (!w)
        return;
    auto& r = ev.compress_result;
    w->state = agent::RunState::Idle;
    w->compressing = false;
    // The server prompt count describes the PRE-compression context: mark it
    // stale and let the gauge fall back to the fresh chars/4 estimate until
    // the next chat refreshes the server truth.
    w->ctx_used.store(-1);
    w->ctx_estimate = static_cast<long>(r.tokens_after);
    {
        std::string s;
        if (!r.error.empty())
            s = "compress: " + r.error;
        else if (r.messages_before == 0)
            s = "compress: no compressor configured";
        else if (r.messages_after >= r.messages_before)
            s = "compress: nothing to prune (" + std::to_string(r.messages_before) +
                " messages, ~" + std::to_string(r.tokens_before) + " tokens)";
        else
            s = "compress: " + std::to_string(r.messages_before) + " \u2192 " +
                std::to_string(r.messages_after) + " msgs, ~" + std::to_string(r.tokens_before) +
                " \u2192 ~" + std::to_string(r.tokens_after) +
                " tokens  (core:" + std::to_string(r.core_count) +
                " ctx:" + std::to_string(r.context_count) +
                " prune:" + std::to_string(r.prune_count) + ")";
        tui_.append_line_to(*w, P_STATUS, s);
    }
    w->dirty = true;
}

size_t EventRouter::find_pending_tool(size_t window_id, const std::string& name,
                                      const std::string& fingerprint) const {
    size_t fallback = std::string::npos;
    for (size_t i = 0; i < pending_tools_.size(); ++i) {
        if (pending_tools_[i].window_id != window_id || pending_tools_[i].name != name)
            continue;
        if (pending_tools_[i].fingerprint == fingerprint)
            return i;
        if (fallback == std::string::npos)
            fallback = i;
    }
    return fallback;
}

void EventRouter::advance_tool_spinners() {
    if (pending_tools_.empty())
        return;
    bool changed = false;
    for (auto& pt : pending_tools_) {
        Window* w = tui_.window_by_id(pt.window_id);
        if (!w || pt.index >= w->lines.size()) {
            pt.index = std::string::npos;
            continue;
        }
        ++pt.frame;
        auto& runs = w->lines[pt.index].runs;
        if (runs.empty())
            continue;
        runs.back().text = std::string(text::glyph::spinner_round(pt.frame)) + pt.tail;
        changed = true;
    }
    pending_tools_.erase(
        std::remove_if(pending_tools_.begin(), pending_tools_.end(),
                       [](const PendingToolLine& pt) { return pt.index == std::string::npos; }),
        pending_tools_.end());
    if (changed)
        tui_.render_engine_->draw();
}

} // namespace tui
