#include "plugins/research/research_commands.h"

#include <nlohmann/json.hpp>

#include <fstream>
#include <optional>
#include <sstream>
#include <vector>

namespace agent::plugins::research {
namespace {

std::vector<std::string> split(const std::string& text) {
    std::vector<std::string> parts;
    std::istringstream stream(text);
    std::string part;
    while (stream >> part)
        parts.push_back(part);
    return parts;
}

} // namespace

std::optional<std::string> read_bounded_file(const std::string& path, std::size_t cap) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (bytes.size() > cap)
        return std::nullopt;
    return bytes;
}

namespace {

void fill_charter(const nlohmann::json& document, ResearchCharter& charter) {
    charter.id = document.value("id", std::string());
    charter.revision = document.value("revision", 1u);
    charter.question = document.value("question", std::string());
    charter.objective = document.value("objective", std::string());
    charter.methodology = document.value("methodology", std::string());
    charter.scope = document.value("scope", std::string());
    charter.evidence_inclusion = document.value("evidence_inclusion", std::string());
    charter.evidence_exclusion = document.value("evidence_exclusion", std::string());
    charter.stopping_criteria = document.value("stopping_criteria", std::string());
    charter.evaluator = document.value("evaluator", std::string());
    charter.baseline = document.value("baseline", std::string());
    charter.deliverables = document.value("deliverables", std::vector<std::string>());
    if (document.contains("limits")) {
        const nlohmann::json& limits = document.at("limits");
        charter.limits.max_legs = limits.value("max_legs", 16u);
        charter.limits.max_concurrent_legs = limits.value("max_concurrent_legs", 1u);
        charter.limits.wall_seconds = limits.value("wall_seconds", std::uint64_t{3600});
        charter.limits.token_budget = limits.value("token_budget", std::uint64_t{100000});
        charter.limits.storage_bytes =
            limits.value("storage_bytes", std::uint64_t{64} * 1024 * 1024);
    }
}

} // namespace

DomainResult parse_charter_json(std::string_view bytes, ResearchCharter& charter) {
    try {
        fill_charter(nlohmann::json::parse(bytes), charter);
    } catch (const std::exception&) {
        return DomainResult::invalid("the charter document is not valid JSON");
    }
    return validate_charter(charter);
}

DomainResult parse_plan_json(std::string_view bytes, ResearchPlan& plan) {
    try {
        const nlohmann::json document = nlohmann::json::parse(bytes);
        plan.revision = document.value("revision", 1u);
        plan.base_charter_revision = document.value("base_charter_revision", 1u);
        plan.legs.clear();
        if (document.contains("legs") && document.at("legs").is_array()) {
            for (const nlohmann::json& item : document.at("legs")) {
                ResearchLeg leg;
                leg.id = item.value("id", std::string());
                leg.depends_on = item.value("depends_on", std::vector<std::string>());
                leg.strategy = item.value("strategy", std::string());
                plan.legs.push_back(std::move(leg));
            }
        }
    } catch (const std::exception&) {
        return DomainResult::invalid("the plan document is not valid JSON");
    }
    return DomainResult::accepted();
}

DomainResult parse_proposal_json(std::string_view bytes, ResearchProposal& proposal) {
    try {
        const nlohmann::json document = nlohmann::json::parse(bytes);
        proposal.revision = document.value("revision", 0u);
        proposal.base_charter_revision = document.value("base_charter_revision", 0u);
        proposal.summary = document.value("summary", std::string());
        if (!document.contains("charter"))
            return DomainResult::invalid("a proposal needs a charter");
        fill_charter(document.at("charter"), proposal.charter);
        proposal.impact = document.value("impact", std::string());
        proposal.alternatives = document.value("alternatives", std::vector<std::string>());
        proposal.objections = document.value("objections", std::vector<std::string>());
    } catch (const std::exception&) {
        return DomainResult::invalid("the proposal document is not valid JSON");
    }
    return validate_charter(proposal.charter);
}

ResearchCommands::ResearchCommands(ResearchService& service, ResearchHostEngine* host)
    : service_(service), host_(host) {}

std::string ResearchCommands::resolve_id(const std::string& arg) const {
    return arg.empty() ? current_ : arg;
}

DomainResult ResearchCommands::remember(const std::string& id) {
    current_ = id;
    return DomainResult::accepted();
}

std::string ResearchCommands::status(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    StoredResearch stored = service_.load(id);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    remember(id);
    return service_.status_text(*stored.session);
}

std::string ResearchCommands::legs(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    StoredResearch stored = service_.load(id);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    remember(id);
    const ResearchView view = service_.view(*stored.session);
    std::string out;
    for (const LegView& leg : view.legs) {
        out += "leg " + leg.id + ": " + leg_state_name(leg.state) + ", attempts " +
               std::to_string(leg.attempts);
        if (!leg.open_attempt_id.empty())
            out += ", open " + leg.open_attempt_id;
        out += "\n";
    }
    if (view.legs.empty())
        out = "no plan adopted\n";
    return out;
}

std::string ResearchCommands::inspect(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    StoredResearch stored = service_.load(id);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    remember(id);
    const ResearchSession& session = *stored.session;
    std::string out = "question: " + session.charter().question + "\n";
    out += "objective: " + session.charter().objective + "\n";
    out += "scope: " + session.charter().scope + "\n";
    out += "stopping: " + session.charter().stopping_criteria + "\n";
    out += "decisions: " + std::to_string(session.decisions().size()) + "\n";
    const std::optional<ResearchProposal>& proposal = session.proposal();
    if (proposal.has_value())
        out +=
            "proposal rev " + std::to_string(proposal->revision) + ": " + proposal->summary + "\n";
    return out;
}

std::string ResearchCommands::start(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 1)
        return "error: usage: /research start <charter.json>";
    const std::optional<std::string> bytes = read_bounded_file(tokens[0], kMaxCharterBytes);
    if (!bytes)
        return "error: the charter file is missing or too large";
    ResearchCharter charter;
    DomainResult parsed = parse_charter_json(*bytes, charter);
    if (!parsed.ok())
        return "error: " + parsed.reason;
    DomainResult started = service_.start(charter);
    if (!started.ok())
        return "error: " + started.reason;
    remember(charter.id);
    StoredResearch stored = service_.load(charter.id);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    return "research " + charter.id + ": awaiting approval, digest " + stored.session->digest();
}

std::string ResearchCommands::approve(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 2 || current_.empty())
        return "error: usage: /research approve <revision> <digest>";
    std::uint32_t revision = 0;
    try {
        revision = static_cast<std::uint32_t>(std::stoul(tokens[0]));
    } catch (const std::exception&) {
        return "error: the revision is not a number";
    }
    DomainResult approved = service_.approve(current_, {revision, tokens[1]});
    if (!approved.ok())
        return "error: " + approved.reason;
    return "approved charter revision " + std::to_string(revision);
}

std::string ResearchCommands::plan(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 1 || current_.empty())
        return "error: usage: /research plan <plan.json>";
    const std::optional<std::string> bytes = read_bounded_file(tokens[0], kMaxCharterBytes);
    if (!bytes)
        return "error: the plan file is missing or too large";
    ResearchPlan adopted;
    DomainResult parsed = parse_plan_json(*bytes, adopted);
    if (!parsed.ok())
        return "error: " + parsed.reason;
    StoredResearch stored = service_.load(current_);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    const std::optional<ResearchPlan>& plan = stored.session->plan();
    const std::uint32_t expected = plan.has_value() ? plan->revision : 0;
    DomainResult applied = service_.adopt_plan(current_, adopted, expected);
    if (!applied.ok())
        return "error: " + applied.reason;
    return "adopted plan revision " + std::to_string(adopted.revision);
}

std::string ResearchCommands::propose(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 1 || current_.empty())
        return "error: usage: /research propose <proposal.json>";
    const std::optional<std::string> bytes = read_bounded_file(tokens[0], kMaxCharterBytes);
    if (!bytes)
        return "error: the proposal file is missing or too large";
    ResearchProposal proposal;
    DomainResult parsed = parse_proposal_json(*bytes, proposal);
    if (!parsed.ok())
        return "error: " + parsed.reason;
    DomainResult submitted = service_.propose(current_, proposal);
    if (!submitted.ok())
        return "error: " + submitted.reason;
    return "proposed revision " + std::to_string(proposal.revision);
}

std::string ResearchCommands::decide(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() < 3 || current_.empty())
        return "error: usage: /research decide <revision> accept|reject <reason>";
    std::uint32_t revision = 0;
    try {
        revision = static_cast<std::uint32_t>(std::stoul(tokens[0]));
    } catch (const std::exception&) {
        return "error: the revision is not a number";
    }
    bool accepted = false;
    if (tokens[1] == "reject")
        accepted = false;
    else if (tokens[1] == "accept")
        accepted = true;
    else
        return "error: the decision must be accept or reject";
    std::string rationale;
    for (std::size_t i = 2; i < tokens.size(); ++i) {
        if (!rationale.empty())
            rationale += " ";
        rationale += tokens[i];
    }
    DomainResult recorded = service_.decide(current_, {revision, accepted, rationale});
    if (!recorded.ok())
        return "error: " + recorded.reason;
    return std::string("decision recorded: ") + (accepted ? "accepted" : "rejected") +
           " revision " + std::to_string(revision);
}

std::string ResearchCommands::run(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    DomainResult started = service_.start_execution(id);
    if (!started.ok())
        return "error: " + started.reason;
    remember(id);
    return "research " + id + " is executing";
}

std::string ResearchCommands::pause(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    DomainResult paused = service_.pause(id);
    if (!paused.ok())
        return "error: " + paused.reason;
    remember(id);
    return "research " + id + " is paused";
}

std::string ResearchCommands::resume(const std::string& arg) {
    const std::string id = resolve_id(arg);
    if (id.empty())
        return "error: no research session; pass an id";
    DomainResult resumed = service_.resume(id);
    if (!resumed.ok())
        return "error: " + resumed.reason;
    remember(id);
    return "research " + id + " resumed";
}

std::string ResearchCommands::cancel(const std::string& arg) {
    if (current_.empty())
        return "error: no research session; pass an id";
    DomainResult cancelled = service_.cancel(current_, arg);
    if (!cancelled.ok())
        return "error: " + cancelled.reason;
    return "research " + current_ + " cancelled";
}

std::string ResearchCommands::export_session(const std::string& arg) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 1 || current_.empty())
        return "error: usage: /research export <dir>";
    DomainResult exported = service_.export_session(current_, tokens[0]);
    if (!exported.ok())
        return "error: " + exported.reason;
    return "exported " + current_ + " to " + tokens[0];
}

std::string ResearchCommands::launch(const std::string& arg, agent::HostAdmissionPort* port,
                                     const HostLaunchContext& context) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() != 2 || current_.empty())
        return "error: usage: /research launch <leg> <attempt>";
    if (!host_ || !port)
        return "error: host admission is unavailable";
    const StoredResearch stored = service_.load(current_);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    const HostLaunchReport report =
        host_->launch(*stored.session, tokens[0], tokens[1], context, port);
    if (!report.result.ok())
        return "error: " + report.result.reason;
    return "launched " + tokens[0] + " " + tokens[1] + " as task " + report.task_id;
}

std::string ResearchCommands::reconcile(const std::string& arg, agent::HostAdmissionPort* port) {
    const std::vector<std::string> tokens = split(arg);
    if (tokens.size() > 1)
        return "error: usage: /research reconcile [id]";
    const std::string id = tokens.empty() ? current_ : tokens[0];
    if (id.empty())
        return "error: no research session; pass an id";
    if (!host_ || !port)
        return "error: host admission is unavailable";
    const StoredResearch stored = service_.load(id);
    if (!stored.result.ok())
        return "error: " + stored.result.reason;
    if (!stored.session)
        return "error: the session snapshot is missing";
    const DomainResult reconciled = host_->reconcile_all(port);
    if (!reconciled.ok())
        return "error: " + reconciled.reason;
    remember(id);
    return "reconciled " + id + " open attempts";
}

ResearchView ResearchCommands::current_view(std::size_t finding_limit) const {
    if (current_.empty())
        return ResearchView{};
    StoredResearch stored = service_.load(current_);
    if (!stored.result.ok())
        return ResearchView{};
    if (!stored.session)
        return ResearchView{};
    return service_.view(*stored.session, finding_limit);
}

} // namespace agent::plugins::research
