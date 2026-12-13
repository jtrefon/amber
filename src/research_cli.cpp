#include "agent/research_cli.h"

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
    std::string digest;
    std::string reason;
    std::string to;
    std::string json_out;
    std::uint32_t revision = 0;
    bool have_revision = false;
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

std::optional<Options> parse_options(const std::vector<std::string>& args, std::ostream& err) {
    if (args.empty()) {
        err << "error: --research needs a verb\n";
        return std::nullopt;
    }
    Options options;
    options.verb = args[0];
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--revision") {
            const std::optional<std::string> value = take_value(args, i, err);
            if (!value.has_value())
                return std::nullopt;
            try {
                options.revision = static_cast<std::uint32_t>(std::stoul(*value));
            } catch (const std::exception&) {
                err << "error: --revision is not a number\n";
                return std::nullopt;
            }
            options.have_revision = true;
            continue;
        }
        const std::optional<std::string> value = take_value(args, i, err);
        if (!value.has_value())
            return std::nullopt;
        if (flag == "--research-id")
            options.id = *value;
        else if (flag == "--charter")
            options.charter = *value;
        else if (flag == "--plan")
            options.plan = *value;
        else if (flag == "--digest")
            options.digest = *value;
        else if (flag == "--reason")
            options.reason = *value;
        else if (flag == "--to")
            options.to = *value;
        else if (flag == "--json-out")
            options.json_out = *value;
        else {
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
    if (session.proposal().has_value())
        out += "proposal rev " + std::to_string(session.proposal()->revision) + ": " +
               session.proposal()->summary + "\n";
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

} // namespace

int run_research_cli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err,
                     std::string root) {
    const std::optional<Options> parsed = parse_options(args, err);
    if (!parsed.has_value())
        return kInvalid;
    const Options& options = *parsed;
    const std::filesystem::path research_root = resolve_root(root);
    std::error_code ignored;
    std::filesystem::create_directories(research_root, ignored);
    ResearchService service(research_root);
    const std::string& verb = options.verb;

    if (verb == "status" || verb == "legs") {
        if (options.id.empty()) {
            err << "error: --research-id is required\n";
            return kInvalid;
        }
        StoredResearch stored = service.load(options.id);
        if (!stored.result.ok()) {
            err << "error: " << stored.result.reason << "\n";
            return exit_code(stored.result);
        }
        const ResearchView view = service.view(*stored.session);
        if (verb == "status" && options.json_out.empty()) {
            out << service.status_text(*stored.session);
            return kOk;
        }
        if (!options.json_out.empty()) {
            return emit_json(options.json_out, view_json(view), out, err) ? kOk : kInvalid;
        }
        out << legs_text(view);
        return kOk;
    }

    if (verb == "inspect") {
        if (options.id.empty()) {
            err << "error: --research-id is required\n";
            return kInvalid;
        }
        StoredResearch stored = service.load(options.id);
        if (!stored.result.ok()) {
            err << "error: " << stored.result.reason << "\n";
            return exit_code(stored.result);
        }
        out << inspect_text(*stored.session);
        return kOk;
    }

    if (verb == "start") {
        if (options.charter.empty()) {
            err << "error: --charter is required\n";
            return kInvalid;
        }
        const std::optional<std::string> bytes =
            read_bounded_file(options.charter, kMaxCharterBytes);
        if (!bytes.has_value()) {
            err << "error: the charter file is missing or too large\n";
            return kInvalid;
        }
        ResearchCharter charter;
        const DomainResult parsed_charter = parse_charter_json(*bytes, charter);
        if (!parsed_charter.ok()) {
            err << "error: " << parsed_charter.reason << "\n";
            return exit_code(parsed_charter);
        }
        const DomainResult started = service.start(charter);
        if (!started.ok()) {
            err << "error: " << started.reason << "\n";
            return exit_code(started);
        }
        out << "research " << charter.id << ": awaiting approval\n";
        return kOk;
    }

    if (verb == "approve") {
        if (options.id.empty() || !options.have_revision || options.digest.empty()) {
            err << "error: --research-id, --revision and --digest are required\n";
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

    if (verb == "plan") {
        if (options.id.empty() || options.plan.empty()) {
            err << "error: --research-id and --plan are required\n";
            return kInvalid;
        }
        const std::optional<std::string> bytes = read_bounded_file(options.plan, kMaxCharterBytes);
        if (!bytes.has_value()) {
            err << "error: the plan file is missing or too large\n";
            return kInvalid;
        }
        ResearchPlan plan;
        const DomainResult parsed_plan = parse_plan_json(*bytes, plan);
        if (!parsed_plan.ok()) {
            err << "error: " << parsed_plan.reason << "\n";
            return exit_code(parsed_plan);
        }
        StoredResearch stored = service.load(options.id);
        if (!stored.result.ok()) {
            err << "error: " << stored.result.reason << "\n";
            return exit_code(stored.result);
        }
        const std::uint32_t expected =
            stored.session->plan().has_value() ? stored.session->plan()->revision : 0;
        const DomainResult adopted = service.adopt_plan(options.id, plan, expected);
        if (!adopted.ok()) {
            err << "error: " << adopted.reason << "\n";
            return exit_code(adopted);
        }
        out << "adopted plan revision " << plan.revision << "\n";
        return kOk;
    }

    if (verb == "export") {
        if (options.id.empty() || options.to.empty()) {
            err << "error: --research-id and --to are required\n";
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

    DomainResult result = DomainResult::invalid("unknown research verb: " + verb);
    if (verb == "run" || verb == "pause" || verb == "resume" || verb == "cancel") {
        if (options.id.empty()) {
            err << "error: --research-id is required\n";
            return kInvalid;
        }
        if (verb == "run")
            result = service.start_execution(options.id);
        else if (verb == "pause")
            result = service.pause(options.id);
        else if (verb == "resume")
            result = service.resume(options.id);
        else
            result = service.cancel(options.id, options.reason);
        if (!result.ok()) {
            err << "error: " << result.reason << "\n";
            return exit_code(result);
        }
        out << "research " << options.id << " " << verb << "\n";
        return kOk;
    }
    err << "error: unknown research verb: " << verb << "\n";
    return kInvalid;
}

} // namespace agent
