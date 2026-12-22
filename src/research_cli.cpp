#include "plugins/research/research_cli.h"

#include "agent/workspace.h"
#include "plugins/research/research_commands.h"
#include "plugins/research/research_service.h"
#include "plugins/research/research_view.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

namespace agent {
namespace {

using namespace plugins::research;

constexpr int kOk = 0;
constexpr int kInvalid = 2;
constexpr int kRefused = 3;
constexpr int kStale = 4;
constexpr int kNotFound = 5;
constexpr int kUnavailable = 6;

struct Options {
    std::string verb;
    std::string id;
    std::string charter;
    std::string plan;
    std::string proposal;
    std::string digest;
    std::string reason;
    std::string to;
    std::string json_out;
    std::uint32_t revision = 0;
    bool have_revision = false;
    bool accept = false;
    bool reject = false;
};

int exit_code(const DomainResult& result) {
    if (result.ok())
        return kOk;
    switch (result.status) {
    case DomainStatus::Invalid:
        return result.reason.find("missing") != std::string::npos ? kNotFound : kInvalid;
    case DomainStatus::Refused:
        return kRefused;
    case DomainStatus::Stale:
        return kStale;
    case DomainStatus::Unavailable:
        return kUnavailable;
    case DomainStatus::Ok:
        break;
    }
    return kUnavailable;
}

std::optional<std::string> take_value(const std::vector<std::string>& args, std::size_t& i,
                                      std::ostream& err) {
    if (i + 1 >= args.size()) {
        err << "error: " << args[i] << " needs a value\n";
        return std::nullopt;
    }
    return args[++i];
}

bool apply_text_option(Options& options, const std::string& flag, const std::string& value) {
    if (flag == "--research-id")
        options.id = value;
    else if (flag == "--charter")
        options.charter = value;
    else if (flag == "--plan")
        options.plan = value;
    else if (flag == "--proposal")
        options.proposal = value;
    else if (flag == "--digest")
        options.digest = value;
    else if (flag == "--reason")
        options.reason = value;
    else if (flag == "--to")
        options.to = value;
    else if (flag == "--json-out")
        options.json_out = value;
    else
        return false;
    return true;
}

bool apply_revision(Options& options, const std::string& value, std::ostream& err) {
    try {
        options.revision = static_cast<std::uint32_t>(std::stoul(value));
    } catch (const std::exception&) {
        err << "error: --revision is not a number\n";
        return false;
    }
    options.have_revision = true;
    return true;
}

std::optional<Options> parse_options(const std::vector<std::string>& args, std::ostream& err) {
    if (args.empty()) {
        err << "error: --research needs a verb\n";
        return std::nullopt;
    }
    Options options;
    options.verb = args[0];
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--accept") {
            options.accept = true;
            continue;
        }
        if (flag == "--reject") {
            options.reject = true;
            continue;
        }
        const std::optional<std::string> value = take_value(args, i, err);
        if (!value)
            return std::nullopt;
        if (flag == "--revision") {
            if (!apply_revision(options, *value, err))
                return std::nullopt;
            continue;
        }
        if (!apply_text_option(options, flag, *value)) {
            err << "error: unknown option " << flag << "\n";
            return std::nullopt;
        }
    }
    return options;
}

std::string legs_text(const ResearchView& view) {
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

std::string inspect_text(const ResearchSession& session) {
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

nlohmann::json view_json(const ResearchView& view) {
    nlohmann::json legs = nlohmann::json::array();
    for (const LegView& leg : view.legs) {
        legs.push_back({{"id", leg.id},
                        {"state", leg_state_name(leg.state)},
                        {"attempts", leg.attempts},
                        {"depends_on", leg.depends_on},
                        {"open_attempt", leg.open_attempt_id}});
    }
    return {{"id", view.status.id},
            {"state", state_name(view.status.state)},
            {"terminal", view.status.terminal},
            {"charter_revision", view.status.charter_revision},
            {"charter_digest", view.status.charter_digest},
            {"decisions", view.status.decision_count},
            {"evidence_count", view.evidence_count},
            {"budget",
             {{"token_budget", view.budget.token_budget},
              {"reserved_tokens", view.budget.reserved_tokens},
              {"storage_budget", view.budget.storage_budget}}},
            {"legs", legs}};
}

bool emit_json(const std::string& target, const nlohmann::json& document, std::ostream& out,
               std::ostream& err) {
    if (target == "-") {
        out << document.dump(2) << "\n";
        return true;
    }
    std::ofstream file(target);
    if (!file) {
        err << "error: cannot write " << target << "\n";
        return false;
    }
    file << document.dump(2) << "\n";
    return true;
}

std::filesystem::path resolve_root(const std::string& root) {
    if (!root.empty())
        return root;
    return std::filesystem::path(Workspace::state_dir()) / kServiceRootName;
}

bool require_id(const Options& options, std::ostream& err) {
    if (!options.id.empty())
        return true;
    err << "error: --research-id is required\n";
    return false;
}

int status_or_legs(ResearchService& service, const Options& options, bool legs, std::ostream& out,
                   std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    StoredResearch stored = service.load(options.id);
    if (!stored.result.ok()) {
        err << "error: " << stored.result.reason << "\n";
        return exit_code(stored.result);
    }
    if (!stored.session) {
        err << "error: the session snapshot is missing\n";
        return kInvalid;
    }
    const ResearchView view = service.view(*stored.session);
    if (!legs && options.json_out.empty()) {
        out << service.status_text(*stored.session);
        return kOk;
    }
    if (!options.json_out.empty())
        return emit_json(options.json_out, view_json(view), out, err) ? kOk : kInvalid;
    out << legs_text(view);
    return kOk;
}

int inspect(ResearchService& service, const Options& options, std::ostream& out,
            std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    StoredResearch stored = service.load(options.id);
    if (!stored.result.ok()) {
        err << "error: " << stored.result.reason << "\n";
        return exit_code(stored.result);
    }
    if (!stored.session) {
        err << "error: the session snapshot is missing\n";
        return kInvalid;
    }
    out << inspect_text(*stored.session);
    return kOk;
}

int start(ResearchService& service, const Options& options, std::ostream& out, std::ostream& err) {
    if (options.charter.empty()) {
        err << "error: --charter is required\n";
        return kInvalid;
    }
    const std::optional<std::string> bytes = read_bounded_file(options.charter, kMaxCharterBytes);
    if (!bytes) {
        err << "error: the charter file is missing or too large\n";
        return kInvalid;
    }
    ResearchCharter charter;
    const DomainResult parsed = parse_charter_json(*bytes, charter);
    if (!parsed.ok()) {
        err << "error: " << parsed.reason << "\n";
        return exit_code(parsed);
    }
    const DomainResult started = service.start(charter);
    if (!started.ok()) {
        err << "error: " << started.reason << "\n";
        return exit_code(started);
    }
    out << "research " << charter.id << ": awaiting approval\n";
    return kOk;
}

int approve(ResearchService& service, const Options& options, std::ostream& out,
            std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    if (!options.have_revision || options.digest.empty()) {
        err << "error: --revision and --digest are required\n";
        return kInvalid;
    }
    const DomainResult approved = service.approve(options.id, {options.revision, options.digest});
    if (!approved.ok()) {
        err << "error: " << approved.reason << "\n";
        return exit_code(approved);
    }
    out << "approved charter revision " << options.revision << "\n";
    return kOk;
}

int adopt_plan(ResearchService& service, const Options& options, std::ostream& out,
               std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    if (options.plan.empty()) {
        err << "error: --plan is required\n";
        return kInvalid;
    }
    const std::optional<std::string> bytes = read_bounded_file(options.plan, kMaxCharterBytes);
    if (!bytes) {
        err << "error: the plan file is missing or too large\n";
        return kInvalid;
    }
    ResearchPlan plan;
    const DomainResult parsed = parse_plan_json(*bytes, plan);
    if (!parsed.ok()) {
        err << "error: " << parsed.reason << "\n";
        return exit_code(parsed);
    }
    StoredResearch stored = service.load(options.id);
    if (!stored.result.ok()) {
        err << "error: " << stored.result.reason << "\n";
        return exit_code(stored.result);
    }
    if (!stored.session) {
        err << "error: the session snapshot is missing\n";
        return kInvalid;
    }
    const std::optional<ResearchPlan>& current_plan = stored.session->plan();
    const std::uint32_t expected = current_plan.has_value() ? current_plan->revision : 0;
    const DomainResult adopted = service.adopt_plan(options.id, plan, expected);
    if (!adopted.ok()) {
        err << "error: " << adopted.reason << "\n";
        return exit_code(adopted);
    }
    out << "adopted plan revision " << plan.revision << "\n";
    return kOk;
}

int propose(ResearchService& service, const Options& options, std::ostream& out,
            std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    if (options.proposal.empty()) {
        err << "error: --proposal is required\n";
        return kInvalid;
    }
    const std::optional<std::string> bytes = read_bounded_file(options.proposal, kMaxCharterBytes);
    if (!bytes) {
        err << "error: the proposal file is missing or too large\n";
        return kInvalid;
    }
    ResearchProposal proposal;
    const DomainResult parsed = parse_proposal_json(*bytes, proposal);
    if (!parsed.ok()) {
        err << "error: " << parsed.reason << "\n";
        return exit_code(parsed);
    }
    const DomainResult submitted = service.propose(options.id, proposal);
    if (!submitted.ok()) {
        err << "error: " << submitted.reason << "\n";
        return exit_code(submitted);
    }
    out << "proposed revision " << proposal.revision << "\n";
    return kOk;
}

int decide(ResearchService& service, const Options& options, std::ostream& out, std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    if (!options.have_revision || options.accept == options.reject || options.reason.empty()) {
        err << "error: --revision, --reason and exactly one of --accept/--reject are required\n";
        return kInvalid;
    }
    const DomainResult recorded =
        service.decide(options.id, {options.revision, options.accept, options.reason});
    if (!recorded.ok()) {
        err << "error: " << recorded.reason << "\n";
        return exit_code(recorded);
    }
    out << "decision recorded: " << (options.accept ? "accepted" : "rejected") << " revision "
        << options.revision << "\n";
    return kOk;
}

int export_session(ResearchService& service, const Options& options, std::ostream& out,
                   std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    if (options.to.empty()) {
        err << "error: --to is required\n";
        return kInvalid;
    }
    const DomainResult exported = service.export_session(options.id, options.to);
    if (!exported.ok()) {
        err << "error: " << exported.reason << "\n";
        return exit_code(exported);
    }
    out << "exported " << options.id << " to " << options.to << "\n";
    return kOk;
}

int control(ResearchService& service, const Options& options, std::ostream& out,
            std::ostream& err) {
    if (!require_id(options, err))
        return kInvalid;
    DomainResult result;
    if (options.verb == "run")
        result = service.start_execution(options.id);
    else if (options.verb == "pause")
        result = service.pause(options.id);
    else if (options.verb == "resume")
        result = service.resume(options.id);
    else
        result = service.cancel(options.id, options.reason);
    if (!result.ok()) {
        err << "error: " << result.reason << "\n";
        return exit_code(result);
    }
    out << "research " << options.id << " " << options.verb << "\n";
    return kOk;
}

int dispatch(ResearchService& service, const Options& options, std::ostream& out,
             std::ostream& err) {
    if (options.verb == "status" || options.verb == "legs")
        return status_or_legs(service, options, options.verb == "legs", out, err);
    if (options.verb == "inspect")
        return inspect(service, options, out, err);
    if (options.verb == "start")
        return start(service, options, out, err);
    if (options.verb == "approve")
        return approve(service, options, out, err);
    if (options.verb == "plan")
        return adopt_plan(service, options, out, err);
    if (options.verb == "propose")
        return propose(service, options, out, err);
    if (options.verb == "decide")
        return decide(service, options, out, err);
    if (options.verb == "export")
        return export_session(service, options, out, err);
    if (options.verb == "run" || options.verb == "pause" || options.verb == "resume" ||
        options.verb == "cancel")
        return control(service, options, out, err);
    err << "error: unknown research verb: " << options.verb << "\n";
    return kInvalid;
}

} // namespace

int run_research_cli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err,
                     const std::string& root) {
    const std::optional<Options> parsed = parse_options(args, err);
    if (!parsed)
        return kInvalid;
    const std::filesystem::path research_root = resolve_root(root);
    std::error_code ignored;
    std::filesystem::create_directories(research_root, ignored);
    ResearchService service(research_root);
    return dispatch(service, *parsed, out, err);
}

} // namespace agent
