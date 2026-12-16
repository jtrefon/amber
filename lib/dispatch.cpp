
#include "agent/dispatch.h"
#include "agent/artifacts.h"
#include "agent/events.h"
#include "agent/agent_helpers.h"
#include "agent/context.h"
#include "agent/policy.h"
#include "agent/policy_engine.h"
#include "agent/run_scope.h"
#include "agent/subagent.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <set>

namespace agent {

namespace {

// Build a canonical key for a tool call: "fn|args_dump".
// args is assumed to be already-parsed JSON (object).
std::string call_key(const std::string& fn, const json& args) {
    return fn + "|" + (args.is_object() ? args.dump() : json::object().dump());
}

// Look up the tool result for a given tool_call_id and extract its
// status from the envelope header (e.g. "ok", "error", "denied").
// Returns "unknown" if not found.
std::string prev_call_outcome(const std::string& tool_call_id, const std::deque<Message>& history) {
    if (tool_call_id.empty())
        return "unknown";
    for (const auto& m : history) {
        if (m.role != "tool")
            continue;
        if (m.tool_call_id != tool_call_id)
            continue;
        // Envelope: [tool=name args=... status=X meta=...]\n...
        auto pos = m.content.find("status=");
        if (pos == std::string::npos)
            return "unknown";
        pos += 7; // skip "status="
        auto end = m.content.find(' ', pos);
        if (end == std::string::npos)
            end = m.content.find(']', pos);
        if (end == std::string::npos)
            return "unknown";
        return m.content.substr(pos, end - pos);
    }
    return "unknown";
}

// Check if a previous tool call was denied (not executed) by looking for
// the corresponding tool result message in history. Returns true if the
// previous call matching the given `tool_call_id` was denied by policy.
bool was_prev_call_denied(const std::string& tool_call_id, const std::deque<Message>& history) {
    if (tool_call_id.empty())
        return false;
    return prev_call_outcome(tool_call_id, history) == "denied";
}

// True when this assistant message contains the tool call being dispatched now.
bool mentions_call_id(const Message& m, const std::string& current_id) {
    return std::any_of(m.tool_calls.begin(), m.tool_calls.end(),
                       [&](const json& tc) { return tc.value("id", "") == current_id; });
}

// The arguments recorded for a previous tool call. They are stored either as a
// JSON string (the wire form) or already as an object; anything else is
// unusable and the call is skipped.
bool parse_stored_args(const json& raw, json& stored_args) {
    if (raw.is_string()) {
        try {
            stored_args = json::parse(raw.get_ref<const std::string&>());
            return true;
        } catch (...) {
            return false;
        }
    }
    if (raw.is_object()) {
        stored_args = raw;
        return true;
    }
    return false;
}

// A short readable summary of the repeated arguments, capped so the message
// stays small.
std::string duplicate_preview(const json& args) {
    std::string preview;
    if (args.is_object()) {
        for (auto it = args.begin(); it != args.end(); ++it) {
            if (it.value().is_string())
                preview += it.value().get<std::string>() + " ";
            else
                preview += it.key() + " ";
        }
    }
    if (preview.size() > 120)
        preview.resize(120);
    return preview;
}

// The message the model gets when it repeats a call verbatim.
std::string duplicate_message(const std::string& fn, const std::string& preview,
                              const std::string& outcome) {
    return "You already ran \"" + fn + "\" with these exact parameters (" + preview +
           "...). That previous execution had status=\"" + outcome +
           "\". Repeating the same tool call will produce the "
           "same result. If it already succeeded, move on. "
           "If it failed, adjust your approach. Do not retry "
           "the exact same call.";
}

// Check if a tool call (name + arguments) already exists in a PRIOR
// assistant message — one whose tool_calls do NOT include the current
// call's `id`.  This prevents a batch of calls in the current turn from
// matching each other while still catching genuine repeats across turns.
// Calls that were previously DENIED (not executed) are skipped, allowing
// retries after the user extends permissions.
// Returns a descriptive message string if duplicate, empty string if not.
std::string find_duplicate_call(const std::string& fn, const json& args,
                                const std::deque<Message>& history, const std::string& current_id) {
    const std::string needle = call_key(fn, args);
    for (const auto& m : history) {
        if (m.role != "assistant" || m.tool_calls.is_null())
            continue;
        if (mentions_call_id(m, current_id))
            continue; // the call being dispatched right now
        for (const auto& tc : m.tool_calls) {
            const auto func = tc.value("function", json::object());
            if (func.value("name", "") != fn)
                continue;
            json stored_args;
            if (!parse_stored_args(func.value("arguments", json::object()), stored_args))
                continue;
            if (call_key(fn, stored_args) != needle)
                continue;

            // Skip if the previous call was denied (user didn't approve it).
            // The agent may retry after the user extends permissions.
            const std::string prev_id = tc.value("id", "");
            if (was_prev_call_denied(prev_id, history))
                continue;

            // The previous call's outcome tells the model whether retrying
            // makes sense.
            return duplicate_message(fn, duplicate_preview(args),
                                     prev_call_outcome(prev_id, history));
        }
    }
    return {};
}

} // namespace

// Gate one tool call: apply the decision engine, and when the verdict is
// Prompt, consult the host hook and record the outcome against the scope.
// Returns true when the call may run. With no host hook the call is denied
// (fail-safe).
namespace {

bool is_grant(Approval d) {
    return d == Approval::AllowOnce || d == Approval::AllowSession || d == Approval::AlwaysAllow;
}

// Record the user's answer against the policy, keyed by the scope so an
// "always allow" for `rm` never silently approves `dd` (and never asks again for
// the same command kind). Returns whether the call may run.
bool record_decision(Approval d, const std::string& scope, PolicyStore* policy,
                     std::set<std::string>& session_approved) {
    if (d == Approval::AlwaysAllow) {
        policy->set_rule(scope, PolicyLevel::AlwaysAllow);
        return true;
    }
    if (d == Approval::AlwaysDeny) {
        policy->set_rule(scope, PolicyLevel::AlwaysDeny);
        return false;
    }
    if (d == Approval::AllowSession) {
        session_approved.insert(scope);
        policy->grant_session(scope);
        policy->record_choice(scope, PolicyLevel::AllowSession);
        return true;
    }
    if (d == Approval::AllowOnce) {
        policy->record_choice(scope, PolicyLevel::AllowOnce);
        return true;
    }
    return false; // Deny
}

} // namespace

namespace {

// How to undo a refusal that a stored rule caused. Named in the reason so the
// user hears the way out from the same sentence that tells them what happened.
std::string rule_hint(const std::string& scope) {
    return " (change it with /set policy rule " + scope + " ask)";
}

} // namespace

namespace {

// The same reason wherever the fail-safe fires: a headless run needs to hear
// that approval was required and nobody could give it.
ApprovalDecision no_approver_denied() {
    return {false, "approval is required for this call, and this session has no approver "
                   "attached (run the TUI, or pass --yes for a headless run)"};
}

// A stored rule (or read mode) refused without asking. The scope is the handle
// the user has on it, so the reason names it.
ApprovalDecision rule_denied(const Tool& tool, const Decision& dec) {
    const std::string scope = dec.scope_id.empty() ? std::string(tool.name()) : dec.scope_id;
    return {false, "denied by the stored policy rule for scope '" + scope + "'" + rule_hint(scope)};
}

// What the model hears when the host answered "no" without a word of its own.
ApprovalDecision host_denied(const AgentHooks&) {
    return {false, "the user was asked to approve this call and declined"};
}

} // namespace

ApprovalDecision approve_tool(const Tool& tool, const json& args, const Config& cfg,
                              const AgentHooks& hooks, std::set<std::string>& session_approved,
                              PolicyStore* policy) {
    const std::string summary = tool.summarize(args);
    // No policy store: the tool's own contract decides who sees a dialog.
    if (!policy) {
        if (cfg.mode == AgentMode::Yolo || !tool.requires_approval(args))
            return {true, {}};
        if (!hooks.on_approval)
            return no_approver_denied();
        Approval d = hooks.on_approval(tool.name(), args, summary);
        if (d == Approval::AllowSession)
            session_approved.insert(tool.name());
        if (is_grant(d))
            return {true, {}};
        return host_denied(hooks);
    }
    const Decision dec = decide_approval(cfg, tool, args, *policy);
    if (dec.v == Verdict::Allow)
        return {true, {}};
    if (dec.v != Verdict::Prompt)
        return rule_denied(tool, dec);
    if (!hooks.on_approval)
        return no_approver_denied();

    const Approval d = hooks.on_approval(tool.name(), args, summary);
    if (record_decision(d, dec.scope_id, policy, session_approved))
        return {true, {}};
    if (d == Approval::AlwaysDeny)
        return {false, "the user chose 'always deny' for scope '" + dec.scope_id + "'" +
                           rule_hint(dec.scope_id)};
    return host_denied(hooks);
}

namespace {

// One requested tool call, from parse through approval.
struct Call {
    std::string id, fn;
    json args;
    bool args_ok = true;
    std::shared_ptr<Tool> tool; // lease: alive across concurrent unregister
    bool approved = false;
    bool intercepted = false; // an event interceptor blocked this call
    std::string denied_reason;
};

// A finished worker publishes its call index and wakes the dispatcher. The
// queue is why the dispatcher does not poll: a tool that finishes in a
// millisecond is recorded a millisecond later, not on the next tick.
struct CompletionQueue {
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<size_t> ready;
};

// Publish on scope exit, so an exception escaping the tool cannot leave the
// dispatcher waiting for a completion that will never arrive.
struct CompletionNotice {
    CompletionQueue& queue;
    size_t idx = 0;
    ~CompletionNotice() {
        {
            std::scoped_lock lock(queue.mtx);
            queue.ready.push_back(idx);
        }
        queue.cv.notify_one();
    }
};

// Tool events are optional: no bus attached means every publish is skipped, and
// dispatch pays nothing for the plugin surface.
template <class E> void publish_event(EventBus* events, E& event) {
    if (events)
        Events(*events).publish(event);
}

// "tool_denied" carrying a machine reason (interceptor / read_mode).
void log_denied(ConversationLog& log, const Call& c, const char* reason) {
    log.event("tool_denied", {{"name", c.fn}, {"id", c.id}, {"reason", reason}});
}

// "tool_denied" for a rejected approval: the arguments identify the call.
void log_denied_with_args(ConversationLog& log, const Call& c) {
    log.event("tool_denied", {{"name", c.fn}, {"id", c.id}, {"args", c.args}});
}

// Interceptors see every requested call before the approval gate: they can
// rewrite the arguments or veto the call outright. This fires before approval,
// so it means "the model asked", not "this will run".
void run_interceptors(EventBus* events, ConversationLog& log, Call& c) {
    if (!events)
        return;
    ToolRequestedEvent requested;
    requested.name = c.fn;
    requested.args = c.args;
    publish_event(events, requested);
    if (requested.cancel) {
        c.intercepted = true;
        c.denied_reason = "denied by interceptor: " + c.fn;
        log_denied(log, c, "interceptor");
    } else if (c.args_ok) {
        c.args = requested.args;
    }
}

// Duplicate detection: skip when disabled (/set detection duplicate off).
std::string duplicate_reason(const Config& cfg, const Call& c, Context* context) {
    if (!cfg.detection_duplicate)
        return "";
    return find_duplicate_call(c.fn, c.args, context->get_all(), c.id);
}

// The decision engine: mode (Yolo bypass / Read deny), tool contract, shell
// classifier (benign writes free), stored always-allow/deny, and per-scope
// session grants. Only a Prompt verdict reaches the host dialog.
ApprovalDecision approve_with_policy(const Config& cfg, const Call& c, const AgentHooks& hooks,
                                     std::set<std::string>& session_approved, PolicyStore* policy,
                                     ConversationLog& log) {
    // approve_tool is the gate: it consults the decision engine itself, so the
    // verdict is not taken twice here.
    const ApprovalDecision decision =
        approve_tool(*c.tool, c.args, cfg, hooks, session_approved, policy);
    if (!decision.allowed)
        log_denied_with_args(log, c);
    return decision;
}

// No policy store: Yolo bypasses, otherwise the tool's own contract decides,
// falling back to the host dialog.
ApprovalDecision approve_without_policy(const Config& cfg, const Call& c, const AgentHooks& hooks,
                                        std::set<std::string>& session_approved,
                                        ConversationLog& log) {
    if (cfg.mode == agent::AgentMode::Yolo || !c.tool->requires_approval(c.args))
        return {true, {}};
    const ApprovalDecision decision =
        approve_tool(*c.tool, c.args, cfg, hooks, session_approved, /*policy=*/nullptr);
    if (!decision.allowed)
        log_denied_with_args(log, c);
    return decision;
}

// Run the gate for one prepared call and record its outcome on the call: the
// approval, and — when it was refused — the reason the model will be given.
void apply_approval(const Config& cfg, Call& c, const AgentHooks& hooks,
                    std::set<std::string>& session_approved, PolicyStore* policy,
                    ConversationLog& log) {
    const ApprovalDecision d =
        policy ? approve_with_policy(cfg, c, hooks, session_approved, policy, log)
               : approve_without_policy(cfg, c, hooks, session_approved, log);
    c.approved = d.allowed;
    c.denied_reason = d.reason;
}

// Parse one requested call, announce it, let interceptors see it, resolve the
// tool, then run the approval gate. The result carries either `approved` or a
// `denied_reason`.
Call prepare_call(const json& raw, const DispatchRequest& request) {
    Call c;
    parse_tool_call(raw, c.id, c.fn, c.args, c.args_ok);
    if (request.hooks.on_tool_call)
        request.hooks.on_tool_call(c.fn, c.args);
    if (request.hooks.on_debug)
        request.hooks.on_debug("tool_call: " + c.fn);
    request.log.event("tool_call", {{"name", c.fn}, {"id", c.id}, {"args", c.args}});

    run_interceptors(request.events, request.log, c);

    c.tool = request.registry.find(c.fn); // shared lease: survives unregister mid-dispatch
    if (c.intercepted) {
        // Denial already recorded; the call still produces a result below.
    } else if (!c.tool) {
        c.denied_reason = "unknown tool: " + c.fn;
    } else if (request.cfg.mode == agent::AgentMode::Read && !c.tool->is_read_only()) {
        c.denied_reason = "tool \"" + c.fn + "\" is not available in read mode";
        log_denied(request.log, c, "read_mode");
    } else if (c.args_ok) {
        std::string dup = duplicate_reason(request.cfg, c, &request.context);
        if (!dup.empty()) {
            c.denied_reason = dup;
        } else {
            apply_approval(request.cfg, c, request.hooks, request.session_approved, request.policy,
                           request.log);
        }
    }
    return c;
}

constexpr std::size_t kMaxParallelToolCalls = 8;

struct BatchState {
    std::vector<ToolResult> results;
    std::vector<std::size_t> order;
    std::atomic<std::size_t> next{0};
};

struct LaunchedCalls {
    std::vector<std::future<void>> workers;
    std::shared_ptr<BatchState> state = std::make_shared<BatchState>();
    std::size_t approved_count = 0;
};

ToolResult execute_call(const Call& c, bool caller_in_subagent, const RunScopeChain& active_scope) {
    ScopedRunScope scope_guard(active_scope);
    set_subagent_inherited(caller_in_subagent);
    try {
        return c.tool->execute(c.args);
    } catch (const std::exception& e) {
        return ToolResult{false, "", std::string("tool threw: ") + e.what(), agent::json{}};
    } catch (...) {
        return ToolResult{false, "", "tool threw an unknown exception", agent::json{}};
    }
}

// Run approved calls on at most kMaxParallelToolCalls workers so a model reply
// with a large call batch cannot spawn an unbounded number of threads. Nesting
// state must survive the thread hop: the delegate tool runs inside workers on
// dispatch workers, and a nested task call would otherwise bypass the
// in_subagent guard. Each worker inherits the caller's state. The run scope
// lives on the calling (agent) thread; tools execute on workers that would
// otherwise see none, so it is installed for every call to keep cancellation,
// catalog resolution and activation recording following the CALLING agent.
LaunchedCalls launch_approved(std::vector<Call>& todo, bool caller_in_subagent,
                              const RunScopeChain& active_scope,
                              const std::shared_ptr<CompletionQueue>& done) {
    LaunchedCalls batch;
    for (std::size_t i = 0; i < todo.size(); ++i)
        if (todo[i].approved)
            batch.state->order.push_back(i);
    batch.approved_count = batch.state->order.size();
    batch.state->results.resize(todo.size());
    const std::size_t worker_count = std::min(batch.state->order.size(), kMaxParallelToolCalls);
    for (std::size_t w = 0; w < worker_count; ++w) {
        batch.workers.push_back(
            std::async(std::launch::async, [&todo, state = batch.state, caller_in_subagent,
                                            active_scope, done]() {
                for (;;) {
                    const std::size_t pos = state->next.fetch_add(1);
                    if (pos >= state->order.size())
                        break;
                    const std::size_t idx = state->order[pos];
                    CompletionNotice notice{*done, idx};
                    state->results[idx] = execute_call(todo[idx], caller_in_subagent, active_scope);
                }
            }));
    }
    return batch;
}

// The result recorded for a call that never ran: the denial reason, or the
// argument-parse failure when the model emitted malformed JSON.
ToolResult denied_result(const Call& c) {
    ToolResult res;
    res.ok = false;
    if (c.args_ok) {
        res.error = c.denied_reason;
        res.meta["denied"] = true;
        return res;
    }
    std::string raw = c.args.is_string() ? c.args.get<std::string>() : c.args.dump();
    res.error =
        "tool call arguments were not valid JSON (truncated or malformed): " + raw.substr(0, 200);
    return res;
}

// Record one finished call: publish the result, notify the host, and append the
// tool message to the context. Returns the tool's own success flag.
std::size_t tool_result_budget(const Config& cfg) {
    return cfg.max_tool_result_bytes > 0 ? static_cast<std::size_t>(cfg.max_tool_result_bytes)
                                         : std::size_t{0};
}

// Everything a finished call needs to report and record; bundled so the
// recorder stays a narrow function as more sinks appear.
struct RecordDeps {
    const AgentHooks& hooks;
    ConversationLog& log;
    EventBus* events = nullptr;
    Context* context = nullptr;
    std::size_t result_budget = 0;
};

// Bulky bash output is mostly noise (build logs, test runs) the model reads the
// ends of, not the middle. The replay harness measured 3% of all tool tokens on
// real sessions with no dropped span referenced later, so the envelope keeps a
// head and a tail and pages the rest. `read` is never projected (the model asked
// for that range) and `search` is already capped by its own `max`.
constexpr std::size_t kSourceProjectionBytes = std::size_t{8} * 1024;

// The compaction digest replaces any tool result over 200 bytes. Naming it at
// the source is what lets the agent point at it later ("drop that result"), so
// the threshold matches: anything a digest could destroy has a handle before it
// is ever destroyed. It costs a file per non-trivial result and buys a name.
constexpr std::size_t kNamedResultBytes = 200;

// A payload over the boundary budget is paged out and replaced by a handle, so
// the model can fetch the rest instead of losing it. Anything the compactor may
// digest is named for the same reason, whatever its size. Returns the budget the
// envelope should use: the configured one, or the projection limit when this
// result was projected.
std::size_t page_out_oversized(ToolResult& res, const std::string& name, std::size_t budget) {
    if (!res.ok || budget == 0)
        return budget;
    const bool over_page = res.output.size() > budget;
    const bool over_projection = name == "bash" && res.output.size() > kSourceProjectionBytes;
    const bool digestible = res.output.size() > kNamedResultBytes;
    if (!over_page && !over_projection && !digestible)
        return budget;
    const std::string id = store_digested_artifact(res.output);
    if (id.empty())
        return budget;
    json meta = (res.meta.is_null() || !res.meta.is_object()) ? json::object() : res.meta;
    meta["result_id"] = id;
    res.meta = std::move(meta);
    return over_projection ? std::min(budget, kSourceProjectionBytes) : budget;
}

bool finish_call(const Call& c, ToolResult res, const RecordDeps& deps) {
    const AgentHooks& hooks = deps.hooks;
    ConversationLog& log = deps.log;
    EventBus* events = deps.events;
    Context* context = deps.context;
    ToolCompletedEvent completed;
    completed.name = c.fn;
    completed.result = &res;
    publish_event(events, completed);
    if (hooks.on_tool_result)
        hooks.on_tool_result(c.fn, res, c.args);
    if (hooks.on_debug)
        hooks.on_debug("tool_result: " + c.fn + " (" + (res.ok ? "ok" : "error") + ")");
    log.event("tool_result", {{"name", c.fn},
                              {"id", c.id},
                              {"ok", res.ok},
                              {"output", res.ok ? res.output : res.error}});

    Message tool_msg;
    tool_msg.role = "tool";
    tool_msg.tool_call_id = c.id;
    tool_msg.name = c.fn;
    const std::size_t budget = page_out_oversized(res, c.fn, deps.result_budget);
    tool_msg.content = utf8_sanitize(format_tool_envelope(c.fn, c.args, res, budget));
    context->push(std::move(tool_msg));
    MessageAddedEvent added;
    added.message = &context->get_all().back();
    added.index = context->get_all().size() - 1;
    publish_event(events, added);
    return res.ok;
}

// Report calls that never executed (denied or malformed arguments), in order.
bool record_denials(const std::vector<Call>& todo, const RecordDeps& deps) {
    bool all_ok = true;
    for (const auto& c : todo) {
        if (c.approved)
            continue;
        if (!finish_call(c, denied_result(c), deps))
            all_ok = false;
    }
    return all_ok;
}

// Wait for every approved call to finish and record it. The wait is on the
// completion signal itself; a fixed sleep here would put its quantum on every
// tool call. Results are recorded in completion order, which is what the
// per-call duration telemetry reports.
bool record_completions(const std::vector<Call>& todo, LaunchedCalls& batch,
                        const std::shared_ptr<CompletionQueue>& completed, const RecordDeps& deps) {
    size_t waiting = batch.approved_count;
    bool all_ok = true;
    while (waiting > 0) {
        size_t idx = 0;
        {
            std::unique_lock<std::mutex> lock(completed->mtx);
            completed->cv.wait(lock, [&completed] { return !completed->ready.empty(); });
            idx = completed->ready.front();
            completed->ready.pop_front();
        }
        ToolResult res = std::move(batch.state->results[idx]);
        if (!finish_call(todo[idx], std::move(res), deps))
            all_ok = false;
        --waiting;
    }
    for (auto& worker : batch.workers)
        worker.get();
    return all_ok;
}

} // namespace

// Prepare every call (parse, interceptors, approval), run the approved ones
// concurrently, and record the results. Non-approved calls produce a result
// immediately — there is nothing to execute.
bool dispatch_tool_calls(const DispatchRequest& request) {
    std::vector<Call> todo;
    todo.reserve(request.calls.size());
    std::set<std::string> batch_ids;
    for (const auto& call : request.calls) {
        Call prepared = prepare_call(call, request);
        // A reply that repeats a call id is malformed: the first call owns the
        // execution, the repeat produces a denial instead of running the tool a
        // second time. The duplicate is a protocol error, not a policy choice,
        // so this does not depend on detection_duplicate.
        if (!prepared.id.empty() && !batch_ids.insert(prepared.id).second) {
            prepared.approved = false;
            prepared.denied_reason = "duplicate call id: " + prepared.id;
        }
        todo.push_back(std::move(prepared));
    }

    const bool caller_in_subagent = in_subagent();
    const RunScopeChain active_scope = capture_run_scope();
    auto completed = std::make_shared<CompletionQueue>();
    LaunchedCalls launched = launch_approved(todo, caller_in_subagent, active_scope, completed);

    // Non-approved calls: report the denial (or the malformed-arguments failure).
    const RecordDeps deps{request.hooks, request.log, request.events, &request.context,
                          tool_result_budget(request.cfg)};
    bool all_ok = record_denials(todo, deps);
    if (!record_completions(todo, launched, completed, deps))
        all_ok = false;
    return all_ok;
}

} // namespace agent
