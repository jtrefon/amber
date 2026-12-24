#include "plugins/research/research_host.h"

#include "plugins/research/research_store.h"

#include <algorithm>
#include <utility>

namespace agent::plugins::research {
namespace {

namespace fs = std::filesystem;

const char* const kFixtureStrategy = "fixture";
constexpr std::size_t kContextCap = std::size_t{12} * 1024;

const ResearchLeg* find_leg(const ResearchPlan& plan, std::string_view id) {
    for (const ResearchLeg& leg : plan.legs)
        if (leg.id == id)
            return &leg;
    return nullptr;
}

std::string clip(std::string text, std::size_t cap) {
    if (text.size() > cap)
        text.resize(cap);
    return text;
}

std::string prompt_context(const ResearchCharter& charter, const ResearchLeg& leg) {
    std::string out;
    out += "Research " + charter.id + " charter revision " + std::to_string(charter.revision) +
           "\nQuestion: " + charter.question + "\nObjective: " + charter.objective +
           "\nMethodology: " + charter.methodology + "\nScope: " + charter.scope +
           "\nEvidence included: " + charter.evidence_inclusion +
           "\nEvidence excluded: " + charter.evidence_exclusion +
           "\nStopping criteria: " + charter.stopping_criteria +
           "\nEvaluator: " + charter.evaluator + "\nBaseline: " + charter.baseline + "\nLeg " +
           leg.id + " strategy: " + leg.strategy +
           "\nThis is a controlled fixture leg. Use only the read-only tools provided; do not "
           "modify the evaluator or claim unobserved measurements.";
    return clip(std::move(out), kContextCap);
}

std::string correlation(const std::string& id, const std::string& leg, const std::string& attempt,
                        std::uint32_t revision) {
    return id + ":" + leg + ":" + attempt + ":" + std::to_string(revision);
}

bool matches_task(const AttemptBinding& binding, const HostWorkSnapshot& snapshot) {
    return snapshot.found && snapshot.task_id == binding.task_id &&
           snapshot.owner_id == binding.owner_id &&
           snapshot.correlation_id == correlation(binding.research_id, binding.leg_id,
                                                  binding.attempt_id, binding.charter_revision);
}

HostWorkRequest work_request(const ResearchSession& session, const ResearchLeg& leg,
                             const std::string& attempt_id, const HostLaunchContext& context) {
    HostWorkRequest request;
    request.correlation_id =
        correlation(session.charter().id, leg.id, attempt_id, session.charter().revision);
    request.owner_id = context.owner_id;
    request.project_root = context.project_root;
    request.worktree = context.worktree;
    request.label = "research " + session.charter().id + " " + leg.id;
    request.goal = "Execute the approved " + leg.id + " research leg and report the result.";
    request.context = prompt_context(session.charter(), leg);
    request.expect = "Report observed fixture results and evidence; do not invent measurements.";
    request.max_turns = context.max_turns;
    request.tools = context.tools;
    return request;
}

std::vector<std::string> completed_legs(const AttemptScan& scan, std::uint32_t revision) {
    std::vector<std::string> done;
    for (const AttemptRecord& record : scan.records) {
        if (record.charter_revision != revision || !record.settled ||
            record.outcome != AttemptOutcome::Succeeded)
            continue;
        if (std::find(done.begin(), done.end(), record.leg_id) == done.end())
            done.push_back(record.leg_id);
    }
    return done;
}

DomainResult refusal_result(agent::HostAdmissionFailure failure, const std::string& reason) {
    if (failure == agent::HostAdmissionFailure::Invalid)
        return DomainResult::invalid("host admission refused: " + reason);
    if (failure == agent::HostAdmissionFailure::UnsupportedScope ||
        failure == agent::HostAdmissionFailure::LimitReached)
        return DomainResult::refused("host admission refused: " + reason + "; nonretryable");
    if (failure == agent::HostAdmissionFailure::Unavailable)
        return DomainResult::unavailable("host admission unavailable: " + reason);
    return DomainResult::refused("host admission refused: " + reason);
}

DomainResult settle_unknown(const AttemptLedger& ledger, const std::string& research_id,
                            const std::string& attempt_id, const std::string& task_id,
                            const std::string& reason) {
    AttemptAccounting accounting;
    accounting.task_id = task_id;
    accounting.usage_known = false;
    accounting.retryable = false;
    accounting.reason = reason;
    return ledger.settle_attempt(research_id, attempt_id, AttemptOutcome::Unknown, accounting);
}

AttemptOutcome outcome_of(agent::HostWorkState state, bool& retryable) {
    if (state == agent::HostWorkState::Succeeded) {
        retryable = true;
        return AttemptOutcome::Succeeded;
    }
    if (state == agent::HostWorkState::Failed) {
        retryable = true;
        return AttemptOutcome::Failed;
    }
    if (state == agent::HostWorkState::Cancelled) {
        retryable = true;
        return AttemptOutcome::Cancelled;
    }
    if (state == agent::HostWorkState::TimedOut) {
        retryable = true;
        return AttemptOutcome::TimedOut;
    }
    if (state == agent::HostWorkState::Interrupted) {
        retryable = false;
        return AttemptOutcome::Interrupted;
    }
    retryable = false;
    return AttemptOutcome::Unknown;
}

DomainResult settle_snapshot(const AttemptLedger& ledger, const std::string& research_id,
                             const AttemptBinding& binding,
                             const agent::HostWorkSnapshot& snapshot) {
    bool retryable = false;
    const AttemptOutcome outcome = outcome_of(snapshot.state, retryable);
    AttemptAccounting accounting;
    accounting.task_id = binding.task_id;
    accounting.usage_known =
        snapshot.usage_measured && snapshot.prompt_tokens >= 0 && snapshot.completion_tokens >= 0;
    if (accounting.usage_known) {
        const long prompt = std::max(0L, snapshot.prompt_tokens);
        const long completion = std::max(0L, snapshot.completion_tokens);
        accounting.prompt_tokens = static_cast<std::uint64_t>(prompt);
        accounting.completion_tokens = static_cast<std::uint64_t>(completion);
    }
    accounting.retryable = retryable;
    accounting.artifact_path = snapshot.artifact_path;
    accounting.reason = snapshot.error;
    accounting.summary = snapshot.summary;
    return ledger.settle_attempt(research_id, binding.attempt_id, outcome, accounting);
}

bool binding_matches(const AttemptReservation& reservation, const AttemptBinding& binding) {
    const AttemptIntent& intent = reservation.intent;
    if (binding.leg_id != intent.leg_id)
        return false;
    if (binding.charter_revision != intent.charter_revision)
        return false;
    return intent.owner_id.empty() || binding.owner_id == intent.owner_id;
}

AttemptReservation reservation_of_record(const std::string& research_id,
                                         const AttemptRecord& record) {
    AttemptReservation reservation;
    reservation.intent.research_id = research_id;
    reservation.intent.attempt_id = record.attempt_id;
    reservation.intent.leg_id = record.leg_id;
    reservation.intent.charter_revision = record.charter_revision;
    reservation.intent.token_reserve = record.token_reserve;
    reservation.intent.owner_id = record.owner_id;
    return reservation;
}

DomainResult stop_one(const fs::path& root, const std::string& research_id,
                      const AttemptReservation& reservation, const std::string& reason,
                      agent::HostAdmissionPort* port);

bool spent_reservation(const HostWorkSnapshot& snapshot, std::uint64_t reserve) {
    if (!snapshot.usage_measured)
        return false;
    if (snapshot.prompt_tokens < 0 || snapshot.completion_tokens < 0)
        return true;
    const auto prompt = static_cast<std::uint64_t>(snapshot.prompt_tokens);
    return prompt >= reserve ||
           static_cast<std::uint64_t>(snapshot.completion_tokens) >= reserve - prompt;
}

DomainResult reconcile_one(const fs::path& root, const std::string& research_id,
                           std::uint32_t charter_revision, const std::string& attempt_id,
                           agent::HostAdmissionPort* port) {
    AttemptLedger ledger(root);
    const AttemptScan scan = ledger.scan(research_id);
    const auto found =
        std::find_if(scan.records.begin(), scan.records.end(),
                     [&](const AttemptRecord& record) { return record.attempt_id == attempt_id; });
    if (found == scan.records.end())
        return DomainResult::invalid("research attempt is missing");
    if (found->settled)
        return DomainResult::accepted();
    if (found->charter_revision != charter_revision)
        return DomainResult::stale("research attempt revision does not match the session");
    const std::optional<AttemptBinding> binding = ledger.binding(research_id, attempt_id);
    if (!binding)
        return settle_unknown(ledger, research_id, attempt_id, {},
                              "research task binding is missing");
    if (!binding_matches(reservation_of_record(research_id, *found), *binding))
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              "research task binding does not match its reservation");
    if (!port)
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              "host admission is unavailable");
    const agent::HostWorkSnapshot snapshot = port->snapshot(binding->task_id, binding->owner_id);
    if (!matches_task(*binding, snapshot))
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              "research task is missing or owned by another session");
    if (snapshot.terminal())
        return settle_snapshot(ledger, research_id, *binding, snapshot);
    if (spent_reservation(snapshot, found->token_reserve))
        return stop_one(root, research_id, reservation_of_record(research_id, *found),
                        "worker token reservation exhausted", port);
    return DomainResult::accepted();
}

AttemptAccounting cancelled_accounting(const AttemptBinding& binding,
                                       const agent::HostWorkSnapshot& after,
                                       const std::string& reason) {
    AttemptAccounting accounting;
    accounting.task_id = binding.task_id;
    accounting.retryable = true;
    accounting.reason = reason;
    if (!matches_task(binding, after))
        return accounting;
    accounting.usage_known =
        after.usage_measured && after.prompt_tokens >= 0 && after.completion_tokens >= 0;
    if (accounting.usage_known) {
        accounting.prompt_tokens = static_cast<std::uint64_t>(std::max(0L, after.prompt_tokens));
        accounting.completion_tokens =
            static_cast<std::uint64_t>(std::max(0L, after.completion_tokens));
    }
    accounting.artifact_path = after.artifact_path;
    return accounting;
}

DomainResult stop_one(const fs::path& root, const std::string& research_id,
                      const AttemptReservation& reservation, const std::string& reason,
                      agent::HostAdmissionPort* port) {
    AttemptLedger ledger(root);
    const std::string& attempt_id = reservation.intent.attempt_id;
    const std::optional<AttemptBinding> binding = ledger.binding(research_id, attempt_id);
    if (!binding)
        return settle_unknown(ledger, research_id, attempt_id, {}, reason + ": binding is missing");
    if (!binding_matches(reservation, *binding))
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              reason + ": binding does not match its reservation");
    if (!port)
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              reason + ": host admission is unavailable");
    const agent::HostWorkSnapshot snapshot = port->snapshot(binding->task_id, binding->owner_id);
    if (!matches_task(*binding, snapshot))
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              reason + ": task is missing or owned by another session");
    if (snapshot.terminal())
        return settle_snapshot(ledger, research_id, *binding, snapshot);
    const agent::HostCancelOutcome cancelled = port->cancel(binding->task_id, binding->owner_id);
    if (cancelled != agent::HostCancelOutcome::Cancelled)
        return settle_unknown(ledger, research_id, attempt_id, binding->task_id,
                              reason + ": cancel outcome is unknown");
    const agent::HostWorkSnapshot after = port->snapshot(binding->task_id, binding->owner_id);
    return ledger.settle_attempt(research_id, attempt_id, AttemptOutcome::Cancelled,
                                 cancelled_accounting(*binding, after, reason));
}

DomainResult stop_owner_in(const fs::path& root, const std::string& research_id,
                           const std::string& owner, agent::HostAdmissionPort* port,
                           const std::string& reason) {
    AttemptLedger ledger(root);
    for (const AttemptReservation& reservation : ledger.open(research_id)) {
        if (!owner.empty() && reservation.intent.owner_id != owner)
            continue;
        const DomainResult stopped = stop_one(root, research_id, reservation, reason, port);
        if (!stopped.ok())
            return stopped;
    }
    return DomainResult::accepted();
}

const ResearchLeg* validate_launch(const ResearchSession& session, const std::string& leg_id,
                                   const HostLaunchContext& context,
                                   const agent::HostAdmissionPort* port, DomainResult& error) {
    if (!port) {
        error = DomainResult::unavailable("host admission is unavailable");
        return nullptr;
    }
    if (!context.token_reserve) {
        error = DomainResult::refused("host work requires a token reservation");
        return nullptr;
    }
    if (context.owner_closed) {
        error = DomainResult::refused("research owner is closed");
        return nullptr;
    }
    if (context.owner_id.empty() || context.project_root.empty()) {
        error = DomainResult::invalid("research launch needs an owner and project root");
        return nullptr;
    }
    if (!context.worktree.empty() && context.worktree != context.project_root) {
        error = DomainResult::refused("research worktree isolation is unsupported");
        return nullptr;
    }
    const std::optional<ResearchPlan>& plan = session.plan();
    if (!plan) {
        error = DomainResult::refused("research is not executing");
        return nullptr;
    }
    const ResearchLeg* leg = find_leg(*plan, leg_id);
    if (!leg) {
        error = DomainResult::invalid("research leg is not in the plan");
        return nullptr;
    }
    if (leg->strategy != kFixtureStrategy) {
        error = DomainResult::refused("research strategy is unsupported for host launch");
        return nullptr;
    }
    error = DomainResult::accepted();
    return leg;
}

AttemptIntent launch_intent(const ResearchSession& session, const std::string& leg_id,
                            const std::string& attempt_id, const HostLaunchContext& context) {
    AttemptIntent intent;
    intent.research_id = session.charter().id;
    intent.leg_id = leg_id;
    intent.attempt_id = attempt_id;
    intent.charter_revision = session.charter().revision;
    intent.token_reserve = context.token_reserve;
    intent.owner_id = context.owner_id;
    return intent;
}

HostLaunchReport record_refusal(AttemptLedger& ledger, const std::string& research_id,
                                const std::string& attempt_id,
                                const agent::HostAdmissionResult& admitted) {
    HostLaunchReport report;
    report.attempt_id = attempt_id;
    report.nonretryable = !admitted.retryable;
    AttemptAccounting accounting;
    accounting.usage_known = true;
    accounting.retryable = admitted.retryable;
    accounting.reason = admitted.error;
    const DomainResult settled =
        ledger.settle_attempt(research_id, attempt_id, AttemptOutcome::Refused, accounting);
    report.result = settled.ok() ? refusal_result(admitted.failure, admitted.error) : settled;
    return report;
}

HostLaunchReport record_admitted(AttemptLedger& ledger, const std::string& research_id,
                                 const std::string& attempt_id, const std::string& owner_id,
                                 const agent::HostAdmissionResult& admitted,
                                 agent::HostAdmissionPort* port) {
    HostLaunchReport report;
    report.attempt_id = attempt_id;
    report.task_id = admitted.task_id;
    if (admitted.task_id.empty()) {
        report.nonretryable = true;
        const DomainResult settled =
            settle_unknown(ledger, research_id, attempt_id, {}, "host returned no task id");
        if (settled.ok())
            report.result = DomainResult::unavailable("host returned no task id");
        else
            report.result = settled;
        return report;
    }
    const DomainResult bound = ledger.bind(research_id, attempt_id, admitted.task_id, owner_id);
    if (!bound.ok()) {
        (void)port->cancel(admitted.task_id, owner_id);
        report.nonretryable = true;
        const DomainResult settled =
            settle_unknown(ledger, research_id, attempt_id, admitted.task_id,
                           "research task binding could not be stored");
        report.result = settled.ok() ? bound : settled;
        return report;
    }
    report.result = DomainResult::accepted();
    return report;
}

} // namespace

ResearchHostEngine::ResearchHostEngine(std::filesystem::path root) : root_(std::move(root)) {}

HostLaunchReport ResearchHostEngine::launch(const ResearchSession& session,
                                            const std::string& leg_id,
                                            const std::string& attempt_id,
                                            const HostLaunchContext& context,
                                            agent::HostAdmissionPort* port) const {
    HostLaunchReport report;
    report.attempt_id = attempt_id;
    DomainResult validation;
    const ResearchLeg* leg = validate_launch(session, leg_id, context, port, validation);
    if (!leg) {
        report.result = validation;
        return report;
    }
    AttemptLedger ledger(root_);
    const AttemptScan scan = ledger.scan(session.charter().id);
    if (scan.unreadable) {
        report.result = DomainResult::refused("research attempt history is damaged");
        return report;
    }
    const DomainResult reserved =
        ledger.reserve(session, launch_intent(session, leg_id, attempt_id, context),
                       completed_legs(scan, session.charter().revision), context.elapsed_seconds);
    if (!reserved.ok()) {
        report.result = reserved;
        return report;
    }
    const agent::HostAdmissionResult admitted =
        port->submit(work_request(session, *leg, attempt_id, context));
    if (!admitted.accepted)
        return record_refusal(ledger, session.charter().id, attempt_id, admitted);
    return record_admitted(ledger, session.charter().id, attempt_id, context.owner_id, admitted,
                           port);
}

DomainResult ResearchHostEngine::reconcile_attempt(const ResearchSession& session,
                                                   std::string_view attempt_id,
                                                   agent::HostAdmissionPort* port) const {
    AttemptLedger ledger(root_);
    if (!ledger.time_available(session)) {
        const auto row = ledger.reservation(session.charter().id, attempt_id);
        if (row && !row->settled && row->intent.charter_revision == session.charter().revision)
            return stop_one(root_, session.charter().id, *row, "wall budget unavailable or expired",
                            port);
    }
    return reconcile_one(root_, session.charter().id, session.charter().revision,
                         std::string(attempt_id), port);
}

DomainResult ResearchHostEngine::reconcile_all(agent::HostAdmissionPort* port) const {
    ResearchStore store(root_);
    for (const std::string& research_id : open_research_ids()) {
        AttemptLedger ledger(root_);
        const StoredResearch stored = store.load(research_id);
        if (stored.session.has_value()) {
            for (const AttemptReservation& reservation : ledger.open(research_id)) {
                const DomainResult result =
                    reconcile_attempt(*stored.session, reservation.intent.attempt_id, port);
                if (!result.ok())
                    return result;
            }
            continue;
        }
        for (const AttemptReservation& reservation : ledger.open(research_id)) {
            const DomainResult result =
                settle_unknown(ledger, research_id, reservation.intent.attempt_id, {},
                               "research session snapshot is unavailable");
            if (!result.ok())
                return result;
        }
    }
    return DomainResult::accepted();
}

DomainResult ResearchHostEngine::close_owner(const std::string& owner_id,
                                             agent::HostAdmissionPort* port) const {
    if (owner_id.empty())
        return DomainResult::invalid("research owner id is empty");
    return stop_owned(owner_id, port);
}

DomainResult ResearchHostEngine::shutdown(agent::HostAdmissionPort* port) const {
    return stop_owned({}, port);
}

DomainResult ResearchHostEngine::stop_owned(const std::string& only_owner,
                                            agent::HostAdmissionPort* port) const {
    const std::string reason = only_owner.empty() ? "plugin shutdown" : "owner closed";
    for (const std::string& research_id : open_research_ids()) {
        const DomainResult stopped = stop_owner_in(root_, research_id, only_owner, port, reason);
        if (!stopped.ok())
            return stopped;
    }
    return DomainResult::accepted();
}

std::vector<std::string> ResearchHostEngine::open_research_ids() const {
    std::vector<std::string> ids;
    if (!fs::is_directory(root_))
        return ids;
    for (const fs::directory_entry& entry : fs::directory_iterator(root_)) {
        if (!entry.is_directory())
            continue;
        const std::string name = entry.path().filename().string();
        if (!validate_research_id(name).ok())
            continue;
        ids.push_back(name);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::size_t ResearchHostEngine::open_attempts() const {
    std::size_t count = 0;
    const AttemptLedger ledger(root_);
    for (const std::string& research_id : open_research_ids())
        count += ledger.open(research_id).size();
    return count;
}

} // namespace agent::plugins::research
