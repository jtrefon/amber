#include "plugins/research/research_domain.h"

#include "agent/sha256.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace agent::plugins::research {

namespace {

constexpr std::uint32_t kMaxConcurrentLegs = 8;
constexpr std::uint64_t kMaxWallSeconds = 7ull * 24 * 3600;
constexpr std::uint64_t kMaxTokenBudget = 1000000000ull;
constexpr std::uint64_t kMaxStorageBytes = 1ull << 30;

bool is_lower_alnum(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

bool is_blank(std::string_view text) noexcept {
    return std::all_of(text.begin(), text.end(),
                       [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; });
}

bool is_canonical_identifier(std::string_view id) noexcept {
    if (id.empty() || id.size() > kMaxIdentifierBytes)
        return false;
    if (!is_lower_alnum(id.front()) || !is_lower_alnum(id.back()))
        return false;
    return std::all_of(id.begin(), id.end(),
                       [](char ch) { return is_lower_alnum(ch) || ch == '-'; });
}

std::size_t charter_text_bytes(const ResearchCharter& charter) noexcept {
    std::size_t bytes = charter.question.size() + charter.objective.size() +
                        charter.methodology.size() + charter.scope.size() +
                        charter.evidence_inclusion.size() + charter.evidence_exclusion.size() +
                        charter.stopping_criteria.size() + charter.evaluator.size() +
                        charter.baseline.size();
    for (const std::string& deliverable : charter.deliverables)
        bytes += deliverable.size();
    return bytes;
}

void append_field(std::string& out, std::string_view tag, std::string_view value) {
    out.append(tag);
    out.push_back(':');
    out.append(std::to_string(value.size()));
    out.push_back(':');
    out.append(value);
    out.push_back('\n');
}

void append_number(std::string& out, std::string_view tag, std::uint64_t value) {
    append_field(out, tag, std::to_string(value));
}

std::string canonical_charter_bytes(const ResearchCharter& charter) {
    std::string out = "amber-research-charter/1\n";
    append_field(out, "id", charter.id);
    append_number(out, "revision", charter.revision);
    append_field(out, "question", charter.question);
    append_field(out, "objective", charter.objective);
    append_field(out, "methodology", charter.methodology);
    append_field(out, "scope", charter.scope);
    append_field(out, "evidence_inclusion", charter.evidence_inclusion);
    append_field(out, "evidence_exclusion", charter.evidence_exclusion);
    append_field(out, "stopping_criteria", charter.stopping_criteria);
    append_field(out, "evaluator", charter.evaluator);
    append_field(out, "baseline", charter.baseline);
    out.append("deliverables:");
    out.append(std::to_string(charter.deliverables.size()));
    out.push_back('\n');
    for (const std::string& deliverable : charter.deliverables)
        append_field(out, "deliverable", deliverable);
    append_number(out, "max_legs", charter.limits.max_legs);
    append_number(out, "max_concurrent_legs", charter.limits.max_concurrent_legs);
    append_number(out, "wall_seconds", charter.limits.wall_seconds);
    append_number(out, "token_budget", charter.limits.token_budget);
    append_number(out, "storage_bytes", charter.limits.storage_bytes);
    return out;
}

std::uint64_t fnv1a(std::string_view bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char raw : bytes) {
        hash ^= static_cast<unsigned char>(raw);
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string hex16(std::uint64_t value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (std::size_t i = 0; i < 16; ++i) {
        out[15 - i] = kHex[value & 0xf];
        value >>= 4;
    }
    return out;
}

struct PlanGraph {
    std::unordered_map<std::string, std::size_t> index;
    std::vector<std::vector<std::size_t>> dependents;
    std::vector<std::size_t> indegree;
};

bool check_plan_shape(const ResearchPlan& plan, std::string& reason) {
    if (plan.revision == 0) {
        reason = "plan revision must be at least 1";
        return false;
    }
    if (plan.legs.empty()) {
        reason = "plan has no legs";
        return false;
    }
    if (plan.legs.size() > kMaxPlanLegs) {
        reason = "plan exceeds the 128-leg ceiling";
        return false;
    }
    return true;
}

bool index_one_leg(const ResearchLeg& leg, std::size_t position, PlanGraph& graph,
                   std::string& reason) {
    if (!is_canonical_identifier(leg.id)) {
        reason = "plan leg id is not a canonical lowercase identifier";
        return false;
    }
    if (!graph.index.emplace(leg.id, position).second) {
        reason = "plan repeats the leg id " + leg.id;
        return false;
    }
    if (is_blank(leg.strategy)) {
        reason = "plan leg strategy is empty";
        return false;
    }
    if (leg.strategy.size() > kMaxLegStrategyBytes) {
        reason = "plan leg strategy exceeds 4096 bytes";
        return false;
    }
    return true;
}

bool index_legs(const ResearchPlan& plan, PlanGraph& graph, std::string& reason) {
    graph.index.reserve(plan.legs.size());
    for (std::size_t i = 0; i < plan.legs.size(); ++i) {
        if (!index_one_leg(plan.legs[i], i, graph, reason))
            return false;
    }
    return true;
}

bool link_one_dependency(const std::string& dependency, std::size_t leg, PlanGraph& graph,
                         std::vector<std::uint8_t>& seen, std::string& reason) {
    const auto found = graph.index.find(dependency);
    if (found == graph.index.end()) {
        reason = "plan leg depends on an unknown leg";
        return false;
    }
    if (found->second == leg) {
        reason = "plan leg depends on itself";
        return false;
    }
    if (seen[found->second] != 0) {
        reason = "plan leg repeats a dependency";
        return false;
    }
    seen[found->second] = 1;
    graph.dependents[found->second].push_back(leg);
    ++graph.indegree[leg];
    return true;
}

bool link_dependencies(const ResearchPlan& plan, PlanGraph& graph, std::string& reason) {
    graph.dependents.assign(plan.legs.size(), std::vector<std::size_t>{});
    graph.indegree.assign(plan.legs.size(), 0);
    for (std::size_t i = 0; i < plan.legs.size(); ++i) {
        std::vector<std::uint8_t> seen(graph.index.size(), 0);
        for (const std::string& dependency : plan.legs[i].depends_on) {
            if (!link_one_dependency(dependency, i, graph, seen, reason))
                return false;
        }
    }
    return true;
}

std::vector<std::string> collect_order(const ResearchPlan& plan, PlanGraph graph) {
    std::vector<std::string> order;
    order.reserve(plan.legs.size());
    std::vector<std::size_t> ready;
    for (std::size_t i = 0; i < graph.indegree.size(); ++i) {
        if (graph.indegree[i] == 0)
            ready.push_back(i);
    }
    for (std::size_t head = 0; head < ready.size(); ++head) {
        const std::size_t current = ready[head];
        order.push_back(plan.legs[current].id);
        for (const std::size_t dependent : graph.dependents[current]) {
            if (--graph.indegree[dependent] == 0)
                ready.push_back(dependent);
        }
    }
    return order;
}

std::optional<std::vector<std::string>> plan_order(const ResearchPlan& plan, std::string& reason) {
    if (!check_plan_shape(plan, reason))
        return std::nullopt;
    PlanGraph graph;
    if (!index_legs(plan, graph, reason))
        return std::nullopt;
    if (!link_dependencies(plan, graph, reason))
        return std::nullopt;
    std::vector<std::string> order = collect_order(plan, graph);
    if (order.size() != plan.legs.size()) {
        reason = "plan contains a dependency cycle";
        return std::nullopt;
    }
    return order;
}

} // namespace

DomainResult DomainResult::accepted() {
    return DomainResult{};
}

DomainResult DomainResult::invalid(std::string reason) {
    return DomainResult{DomainStatus::Invalid, std::move(reason)};
}

DomainResult DomainResult::refused(std::string reason) {
    return DomainResult{DomainStatus::Refused, std::move(reason)};
}

DomainResult DomainResult::stale(std::string reason) {
    return DomainResult{DomainStatus::Stale, std::move(reason)};
}

DomainResult DomainResult::unavailable(std::string reason) {
    return DomainResult{DomainStatus::Unavailable, std::move(reason)};
}

bool operator==(const ResourceLimits& lhs, const ResourceLimits& rhs) noexcept {
    return std::tie(lhs.max_legs, lhs.max_concurrent_legs, lhs.wall_seconds, lhs.token_budget,
                    lhs.storage_bytes) == std::tie(rhs.max_legs, rhs.max_concurrent_legs,
                                                   rhs.wall_seconds, rhs.token_budget,
                                                   rhs.storage_bytes);
}

bool operator==(const ResearchCharter& lhs, const ResearchCharter& rhs) {
    return std::tie(lhs.id, lhs.revision, lhs.question, lhs.objective, lhs.methodology, lhs.scope,
                    lhs.evidence_inclusion, lhs.evidence_exclusion, lhs.stopping_criteria,
                    lhs.evaluator, lhs.baseline, lhs.deliverables, lhs.limits) ==
           std::tie(rhs.id, rhs.revision, rhs.question, rhs.objective, rhs.methodology, rhs.scope,
                    rhs.evidence_inclusion, rhs.evidence_exclusion, rhs.stopping_criteria,
                    rhs.evaluator, rhs.baseline, rhs.deliverables, rhs.limits);
}

bool operator==(const ResearchLeg& lhs, const ResearchLeg& rhs) {
    return std::tie(lhs.id, lhs.depends_on, lhs.strategy) ==
           std::tie(rhs.id, rhs.depends_on, rhs.strategy);
}

bool operator==(const ResearchPlan& lhs, const ResearchPlan& rhs) {
    return std::tie(lhs.revision, lhs.base_charter_revision, lhs.legs) ==
           std::tie(rhs.revision, rhs.base_charter_revision, rhs.legs);
}

bool operator==(const CharterApproval& lhs, const CharterApproval& rhs) {
    return std::tie(lhs.revision, lhs.digest) == std::tie(rhs.revision, rhs.digest);
}

bool operator==(const ResearchProposal& lhs, const ResearchProposal& rhs) {
    return std::tie(lhs.revision, lhs.base_charter_revision, lhs.summary, lhs.charter, lhs.impact,
                    lhs.alternatives, lhs.objections) ==
           std::tie(rhs.revision, rhs.base_charter_revision, rhs.summary, rhs.charter, rhs.impact,
                    rhs.alternatives, rhs.objections);
}

bool operator==(const RecordedDecision& lhs, const RecordedDecision& rhs) {
    return std::tie(lhs.proposal_revision, lhs.accepted, lhs.base_charter_revision,
                    lhs.resulting_charter_revision, lhs.rationale) ==
           std::tie(rhs.proposal_revision, rhs.accepted, rhs.base_charter_revision,
                    rhs.resulting_charter_revision, rhs.rationale);
}

bool is_terminal(ResearchState state) noexcept {
    switch (state) {
    case ResearchState::Completed:
    case ResearchState::Failed:
    case ResearchState::Cancelled:
        return true;
    default:
        return false;
    }
}

DomainResult validate_research_id(std::string_view id) {
    if (is_canonical_identifier(id))
        return DomainResult::accepted();
    return DomainResult::invalid(
        "research id must be lowercase letters, digits or '-', start and end alphanumeric, "
        "and be at most 64 bytes");
}

DomainResult validate_resource_limits(const ResourceLimits& limits) {
    if (limits.max_legs < 1 || limits.max_legs > kMaxPlanLegs)
        return DomainResult::invalid("max_legs must be between 1 and 128");
    if (limits.max_concurrent_legs < 1 || limits.max_concurrent_legs > kMaxConcurrentLegs)
        return DomainResult::invalid("max_concurrent_legs must be between 1 and 8");
    if (limits.max_concurrent_legs > limits.max_legs)
        return DomainResult::invalid("max_concurrent_legs cannot exceed max_legs");
    if (limits.wall_seconds < 1 || limits.wall_seconds > kMaxWallSeconds)
        return DomainResult::invalid("wall_seconds must be between 1 and 604800");
    if (limits.token_budget < 1 || limits.token_budget > kMaxTokenBudget)
        return DomainResult::invalid("token_budget must be between 1 and 1000000000");
    if (limits.storage_bytes < 1 || limits.storage_bytes > kMaxStorageBytes)
        return DomainResult::invalid("storage_bytes must be between 1 and 1073741824");
    return DomainResult::accepted();
}

DomainResult validate_charter(const ResearchCharter& charter) {
    DomainResult id = validate_research_id(charter.id);
    if (!id.ok())
        return id;
    if (charter.revision == 0)
        return DomainResult::invalid("charter revision must be at least 1");
    if (is_blank(charter.question))
        return DomainResult::invalid("charter question is empty");
    if (is_blank(charter.objective))
        return DomainResult::invalid("charter objective is empty");
    if (is_blank(charter.methodology))
        return DomainResult::invalid("charter methodology is empty");
    const std::pair<const std::string*, const char*> protocol[] = {
        {&charter.scope, "charter scope is empty"},
        {&charter.evidence_inclusion, "charter evidence inclusion is empty"},
        {&charter.evidence_exclusion, "charter evidence exclusion is empty"},
        {&charter.stopping_criteria, "charter stopping criteria are empty"},
        {&charter.evaluator, "charter evaluator is empty"},
        {&charter.baseline, "charter baseline is empty"},
    };
    for (const auto& field : protocol) {
        if (is_blank(*field.first))
            return DomainResult::invalid(field.second);
    }
    if (charter.deliverables.empty())
        return DomainResult::invalid("charter has no deliverables");
    for (const std::string& deliverable : charter.deliverables) {
        if (is_blank(deliverable))
            return DomainResult::invalid("charter deliverable is empty");
    }
    if (charter_text_bytes(charter) > kMaxCharterBytes)
        return DomainResult::invalid("charter text exceeds 64 KiB");
    return validate_resource_limits(charter.limits);
}

std::string charter_digest(const ResearchCharter& charter) {
    return hex16(fnv1a(canonical_charter_bytes(charter)));
}

std::string charter_binding_sha256(const ResearchCharter& charter) {
    return agent::sha256_hex(canonical_charter_bytes(charter));
}

DomainResult validate_plan(const ResearchPlan& plan, const ResearchCharter& charter) {
    if (plan.base_charter_revision != charter.revision)
        return DomainResult::stale("plan base charter revision is stale");
    if (plan.legs.size() > charter.limits.max_legs)
        return DomainResult::invalid("plan exceeds the charter leg limit");
    std::string reason;
    if (!plan_order(plan, reason))
        return DomainResult::invalid(std::move(reason));
    return DomainResult::accepted();
}

std::optional<std::vector<std::string>> topological_order(const ResearchPlan& plan) {
    std::string reason;
    return plan_order(plan, reason);
}

std::optional<ResearchSession> ResearchSession::create(ResearchCharter charter) {
    if (!validate_charter(charter).ok())
        return std::nullopt;
    ResearchSession session;
    session.charter_ = std::move(charter);
    return session;
}

std::optional<ResearchPhase> ResearchSession::phase() const noexcept {
    if (state_ == ResearchState::Active)
        return phase_;
    return std::nullopt;
}

ResearchStatus ResearchSession::status() const {
    ResearchStatus out;
    out.id = charter_.id;
    out.state = state_;
    out.terminal = terminal();
    out.phase = phase();
    out.charter_revision = charter_.revision;
    out.charter_digest = charter_digest(charter_);
    out.limits = charter_.limits;
    if (plan_.has_value()) {
        out.plan_revision = plan_->revision;
        // adopt_plan refuses an unorderable plan, so a present plan always
        // orders; value_or keeps the empty default without a dead branch.
        out.legs = topological_order(*plan_).value_or(std::vector<std::string>{});
    }
    out.decision_count = decisions_.size();
    if (proposal_.has_value()) {
        out.proposal_revision = proposal_->revision;
        out.proposal_summary = proposal_->summary;
    }
    out.awaiting_charter_approval = state_ == ResearchState::AwaitingCharterApproval;
    if (state_ == ResearchState::Paused) {
        out.resume_phase = paused_phase_;
    } else if (state_ == ResearchState::Interrupted) {
        out.resume_phase = resume_point_.phase;
        out.resume_to_decision = resume_point_.kind == ResumeKind::AwaitingDecision;
    }
    out.outcome_reason = outcome_reason_;
    return out;
}

DomainResult ResearchSession::submit_for_approval() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Draft)
        return DomainResult::refused("a charter is submitted for approval only from draft");
    state_ = ResearchState::AwaitingCharterApproval;
    return DomainResult::accepted();
}

DomainResult ResearchSession::revise_charter(ResearchCharter revised,
                                             std::uint32_t expected_revision) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Draft && state_ != ResearchState::AwaitingCharterApproval)
        return DomainResult::refused("charter revisions are accepted only before activation");
    if (expected_revision != charter_.revision)
        return DomainResult::stale("charter revision is not current");
    if (revised.id != charter_.id)
        return DomainResult::invalid("a charter revision cannot change the research id");
    if (charter_.revision == std::numeric_limits<std::uint32_t>::max())
        return DomainResult::refused("charter revision would overflow");
    if (revised.revision != charter_.revision + 1)
        return DomainResult::invalid("charter revision must advance by one");
    DomainResult valid = validate_charter(revised);
    if (!valid.ok())
        return valid;
    charter_ = std::move(revised);
    approval_.reset();
    state_ = ResearchState::Draft;
    return DomainResult::accepted();
}

DomainResult ResearchSession::approve(CharterApproval approval) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::AwaitingCharterApproval)
        return DomainResult::refused("a charter is approved only while awaiting approval");
    if (approval.revision != charter_.revision || approval.digest != charter_digest(charter_))
        return DomainResult::stale(
            "charter approval does not match the current digest and revision");
    approval_ = std::move(approval);
    state_ = ResearchState::Active;
    phase_ = ResearchPhase::Plan;
    return DomainResult::accepted();
}

DomainResult ResearchSession::adopt_plan(ResearchPlan plan, std::uint32_t expected_revision) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active || phase_ != ResearchPhase::Plan)
        return DomainResult::refused("a plan is adopted only in the plan phase");
    const std::uint32_t current = plan_.has_value() ? plan_->revision : 0;
    if (expected_revision != current)
        return DomainResult::stale("plan revision is not current");
    if (plan.revision != expected_revision + 1)
        return DomainResult::invalid("plan revision must advance by one");
    DomainResult valid = validate_plan(plan, charter_);
    if (!valid.ok())
        return valid;
    plan_ = std::move(plan);
    return DomainResult::accepted();
}

DomainResult ResearchSession::start_execution() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active || phase_ != ResearchPhase::Plan)
        return DomainResult::refused("execution starts only from the plan phase");
    if (!plan_.has_value())
        return DomainResult::refused("execution requires an adopted plan");
    phase_ = ResearchPhase::Execute;
    return DomainResult::accepted();
}

DomainResult ResearchSession::begin_review() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active || phase_ != ResearchPhase::Execute)
        return DomainResult::refused("review starts only from the execute phase");
    phase_ = ResearchPhase::Review;
    return DomainResult::accepted();
}

namespace {

// The advisory payload is bounded separately from the charter so a proposal
// stays a proposal, not a transcript. Kept out of propose() to keep that
// decision table readable and under the complexity cap.
DomainResult validate_advisory(const ResearchProposal& proposal) {
    if (proposal.impact.size() > kMaxReasonBytes)
        return DomainResult::invalid("proposal impact exceeds 4096 bytes");
    if (proposal.alternatives.size() > kMaxAdvisoryItems ||
        proposal.objections.size() > kMaxAdvisoryItems)
        return DomainResult::invalid("proposal carries more than 16 alternatives or objections");
    for (const std::vector<std::string>* items : {&proposal.alternatives, &proposal.objections})
        for (const std::string& item : *items)
            if (is_blank(item) || item.size() > kMaxReasonBytes)
                return DomainResult::invalid("proposal alternatives and objections must be "
                                             "non-empty and at most 4096 bytes");
    return DomainResult::accepted();
}

} // namespace

DomainResult ResearchSession::propose(ResearchProposal proposal) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active)
        return DomainResult::refused("proposals are accepted only while active");
    if (decisions_.size() >= kMaxDecisionHistory)
        return DomainResult::refused("decision history is full");
    if (proposal.revision != proposal_revision_ + 1)
        return DomainResult::stale("proposal revision is not the next revision");
    if (proposal.base_charter_revision != charter_.revision)
        return DomainResult::stale("proposal base charter revision is stale");
    if (is_blank(proposal.summary) || proposal.summary.size() > kMaxProposalBytes)
        return DomainResult::invalid("proposal summary is empty or exceeds 4096 bytes");
    if (DomainResult advisory = validate_advisory(proposal); !advisory.ok())
        return advisory;
    if (proposal.charter.id != charter_.id)
        return DomainResult::invalid("a proposal cannot change the research id");
    if (proposal.charter.revision != charter_.revision + 1)
        return DomainResult::invalid("a proposal must advance the charter revision by one");
    DomainResult valid = validate_charter(proposal.charter);
    if (!valid.ok())
        return valid;
    proposal_revision_ = proposal.revision;
    proposal_return_phase_ = phase_;
    proposal_ = std::move(proposal);
    state_ = ResearchState::AwaitingDecision;
    return DomainResult::accepted();
}

DomainResult ResearchSession::decide(ResearchDecision decision) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::AwaitingDecision || !proposal_.has_value())
        return DomainResult::refused("no proposal is awaiting a decision");
    if (decision.proposal_revision != proposal_->revision)
        return DomainResult::stale("the decision refers to a superseded proposal");
    if (is_blank(decision.rationale) || decision.rationale.size() > kMaxReasonBytes)
        return DomainResult::invalid("decision rationale is empty or exceeds 4096 bytes");

    const bool accepted = decision.accepted;
    RecordedDecision record;
    record.proposal_revision = proposal_->revision;
    record.accepted = accepted;
    record.base_charter_revision = proposal_->base_charter_revision;
    record.rationale = std::move(decision.rationale);
    if (accepted) {
        charter_ = std::move(proposal_->charter);
        approval_.reset();
        plan_.reset();
        state_ = ResearchState::AwaitingCharterApproval;
    } else {
        phase_ = proposal_return_phase_;
        state_ = ResearchState::Active;
    }
    record.resulting_charter_revision = charter_.revision;
    decisions_.push_back(std::move(record));
    proposal_.reset();
    return DomainResult::accepted();
}

DomainResult ResearchSession::pause() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active)
        return DomainResult::refused("only active research can be paused");
    paused_phase_ = phase_;
    state_ = ResearchState::Paused;
    return DomainResult::accepted();
}

DomainResult ResearchSession::resume() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ == ResearchState::Paused) {
        phase_ = paused_phase_;
        state_ = ResearchState::Active;
        return DomainResult::accepted();
    }
    if (state_ != ResearchState::Interrupted)
        return DomainResult::refused("research is not paused or interrupted");
    const ResumePoint point = resume_point_;
    if (point.kind == ResumeKind::ActivePhase) {
        phase_ = point.phase;
        state_ = ResearchState::Active;
    } else if (point.kind == ResumeKind::AwaitingDecision) {
        state_ = ResearchState::AwaitingDecision;
    } else {
        paused_phase_ = point.phase;
        state_ = ResearchState::Paused;
    }
    return DomainResult::accepted();
}

DomainResult ResearchSession::interrupt(const std::string& reason) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (is_blank(reason) || reason.size() > kMaxReasonBytes)
        return DomainResult::invalid("interrupt reason is empty or exceeds 4096 bytes");
    if (state_ == ResearchState::Active) {
        resume_point_ = ResumePoint{ResumeKind::ActivePhase, phase_};
        outcome_reason_ = reason;
        state_ = ResearchState::Interrupted;
        return DomainResult::accepted();
    }
    if (state_ == ResearchState::AwaitingDecision) {
        resume_point_ = ResumePoint{ResumeKind::AwaitingDecision, ResearchPhase::Plan};
        outcome_reason_ = reason;
        state_ = ResearchState::Interrupted;
        return DomainResult::accepted();
    }
    if (state_ == ResearchState::Paused) {
        resume_point_ = ResumePoint{ResumeKind::Paused, paused_phase_};
        outcome_reason_ = reason;
        state_ = ResearchState::Interrupted;
        return DomainResult::accepted();
    }
    return DomainResult::refused("research in this state has no interruption point");
}

DomainResult ResearchSession::complete(const std::string& conclusion) {
    if (is_blank(conclusion) || conclusion.size() > kMaxReasonBytes)
        return DomainResult::invalid("conclusion is empty or too long");
    auto result = complete();
    if (result.ok())
        outcome_reason_ = conclusion;
    return result;
}

DomainResult ResearchSession::complete() {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (state_ != ResearchState::Active || phase_ != ResearchPhase::Review)
        return DomainResult::refused("completion requires the review phase");
    state_ = ResearchState::Completed;
    return DomainResult::accepted();
}

DomainResult ResearchSession::fail(const std::string& reason) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (is_blank(reason) || reason.size() > kMaxReasonBytes)
        return DomainResult::invalid("failure reason is empty or exceeds 4096 bytes");
    outcome_reason_ = reason;
    state_ = ResearchState::Failed;
    return DomainResult::accepted();
}

DomainResult ResearchSession::cancel(const std::string& reason) {
    if (terminal())
        return DomainResult::refused("research is in a terminal state");
    if (is_blank(reason) || reason.size() > kMaxReasonBytes)
        return DomainResult::invalid("cancellation reason is empty or exceeds 4096 bytes");
    outcome_reason_ = reason;
    state_ = ResearchState::Cancelled;
    return DomainResult::accepted();
}

bool ResearchSession::operator==(const ResearchSession& other) const {
    return std::tie(charter_, approval_, plan_, proposal_, decisions_, state_, phase_,
                    paused_phase_, proposal_return_phase_, resume_point_.kind, resume_point_.phase,
                    proposal_revision_, outcome_reason_) ==
           std::tie(other.charter_, other.approval_, other.plan_, other.proposal_, other.decisions_,
                    other.state_, other.phase_, other.paused_phase_, other.proposal_return_phase_,
                    other.resume_point_.kind, other.resume_point_.phase, other.proposal_revision_,
                    other.outcome_reason_);
}

} // namespace agent::plugins::research
