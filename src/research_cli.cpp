#include "research_access.h"
#include "plugins/web/web_client.h"
#include "plugins/research/research_cli.h"
#include "agent/private_file.h"
#include "agent/workspace.h"
#include "plugins/research/research_commands.h"
#include "plugins/research/research_empirical.h"
#include "plugins/research/research_service.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace agent {
namespace {
using namespace plugins::research;
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr const char* kHelp = R"(amber-cli --research VERB --research-id ID [--json-out -]
  start --study FILE         Submit an empirical or observational study
  inspect | status | legs    Read the current charter, budget and progress
  evidence --evidence-id ID  Read a cited record and measurement details
  approve --revision N --digest DIGEST
  plan --study FILE          Adopt the matching study plan
  run                        Start the wall clock and enter execution
  review                     Show evidence, next action and token
  step --token TOKEN         Run one stage. For a source, grant exactly one free read
    --allow-local PATH | --allow-web HTTPS_URL | --allow-mcp SERVER --resource URI
  conclude --token TOKEN | stop --token TOKEN             Confirm the recommended outcome
  followup --study FILE --token TOKEN      Propose a revised observation
  decide --revision N --accept|--reject --reason TEXT
  pause | resume
  cancel --reason TEXT
  export --to DIR            Write bibliography and status
  Advanced input: start --charter FILE, plan --plan FILE, propose --proposal FILE
)";

struct Options {
    std::string verb;
    std::string id;
    std::map<std::string, std::string> flags;
    std::string get(const std::string& flag) const {
        auto it = flags.find(flag);
        return it == flags.end() ? std::string{} : it->second;
    }
    std::string require(const std::string& flag) const {
        if (!flags.count(flag))
            throw std::invalid_argument(flag + " is required");
        return flags.at(flag);
    }
    std::uint32_t revision() const {
        const auto text = require("--revision");
        std::uint32_t n = 0;
        const auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, n);
        if (result.ec != std::errc{} || result.ptr != end || !n)
            throw std::invalid_argument("expected a positive revision");
        return n;
    }
};

const std::map<std::string, std::set<std::string>>& verb_options() {
    static const std::map<std::string, std::set<std::string>> verbs{
        {"evidence", {"--evidence-id"}},
        {"status", {}},
        {"legs", {}},
        {"inspect", {}},
        {"review", {}},
        {"pause", {}},
        {"resume", {}},
        {"run", {}},
        {"start", {"--charter", "--study"}},
        {"plan", {"--plan", "--study"}},
        {"approve", {"--revision", "--digest"}},
        {"cancel", {"--reason"}},
        {"export", {"--to"}},
        {"decide", {"--revision", "--accept", "--reject", "--reason"}},
        {"propose", {"--proposal"}},
        {"step", {"--token", "--allow-local", "--allow-web", "--allow-mcp", "--resource"}},
        {"followup", {"--study", "--token"}},
        {"conclude", {"--token"}},
        {"stop", {"--token"}}};
    return verbs;
}

Options parse(const std::vector<std::string>& args) {
    const auto& verbs = verb_options();
    Options o;
    if (args.empty() || !verbs.count(args.front()))
        throw std::invalid_argument("expected a research verb (see --research help)");
    o.verb = args.front();
    auto allowed = verbs.at(o.verb);
    allowed.insert({"--research-id", "--json-out"});
    for (std::size_t i = 1; i < args.size(); ++i) {
        auto flag = args[i];
        if (!allowed.erase(flag))
            throw std::invalid_argument("unknown or repeated option " + flag);
        if (flag == "--accept" || flag == "--reject")
            o.flags[flag] = "yes";
        else {
            ++i;
            if (i == args.size() || args[i].empty() || args[i].find("--") == 0)
                throw std::invalid_argument(flag + " needs a value");
            o.flags[flag] = args[i];
        }
    }
    o.id = o.get("--research-id");
    if (o.verb != "start" || !o.flags.count("--charter"))
        o.require("--research-id");
    return o;
}

std::string input(const std::string& file) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec))
        throw std::invalid_argument("expected a regular input file");
    std::ifstream in(file, std::ios::binary);
    std::string text(kMaxCharterBytes + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!in.eof() || in.bad())
        throw std::invalid_argument("unreadable or oversized input file");
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}

struct Study {
    ResearchCharter charter;
    ResearchPlan plan;
    ObservationStudy observation;
};

int threshold(const Json& value) {
    if (!value.is_number_integer() || value.get<double>() < INT_MIN ||
        value.get<double>() > INT_MAX)
        throw std::invalid_argument("expected integer thresholds");
    return value.get<int>();
}

ObservationSource source_spec(const Json& item) {
    const auto publisher = item.at("publisher").get<std::string>();
    if (item.size() == 2 && item.contains("path"))
        return {SourceKind::Local, item.at("path").get<std::string>(), publisher};
    if (item.size() == 2 && item.contains("url"))
        return {SourceKind::Web, item.at("url").get<std::string>(), publisher};
    if (item.size() == 3 && item.contains("server") && item.contains("uri"))
        return {SourceKind::Mcp, item.at("uri").get<std::string>(), publisher,
                item.at("server").get<std::string>()};
    throw std::invalid_argument("expected publisher and path, url, or server and uri");
}

Study study_file(const Options& o, std::uint32_t revision) {
    auto doc = Json::parse(input(o.require("--study")));
    if (doc.at("strategy") == "empirical") {
        const auto& values = doc.at("thresholds");
        if (doc.size() != 2 || !values.is_array() || values.size() != 2)
            throw std::invalid_argument("expected exactly two thresholds");
        ThresholdExperiment trial(threshold(values.at(0)), threshold(values.at(1)));
        return {trial.charter(o.id), ThresholdExperiment::plan(), {}};
    }
    if (doc.at("strategy") != "observational" || doc.size() != 5 || !doc.at("sources").is_array())
        throw std::invalid_argument("expected an observational study");
    ObservationStudy study{doc.at("question").get<std::string>(),
                           doc.at("support").get<std::string>(),
                           doc.at("contradict").get<std::string>(),
                           {}};
    for (const auto& item : doc.at("sources"))
        study.sources.push_back(source_spec(item));
    auto charter = study.charter(o.id);
    if (!charter)
        throw std::invalid_argument("invalid observation charter or source");
    charter->revision = revision;
    return {*charter, study.plan(revision), study};
}

DomainResult start(ResearchService& service, Options& o, const fs::path& root) {
    ResearchCharter charter;
    if (o.flags.count("--study") == o.flags.count("--charter"))
        return DomainResult::invalid("supply exactly one study or charter");
    if (o.flags.count("--study"))
        charter = study_file(o, 1).charter;
    else {
        auto parsed = parse_charter_json(input(o.require("--charter")), charter);
        if (!parsed.ok())
            return parsed;
        if (!o.id.empty() && o.id != charter.id)
            return DomainResult::invalid("charter id mismatch");
        o.id = charter.id;
    }
    auto valid = validate_research_id(o.id);
    if (!valid.ok())
        return valid;
    std::error_code ec;
    if (fs::symlink_status(root / o.id, ec).type() != fs::file_type::not_found)
        return DomainResult::refused("study directory already exists or is inaccessible");
    return service.start(charter);
}

DomainResult plan(ResearchService& service, const Options& o, const ResearchSession& session) {
    ResearchPlan next;
    if (o.flags.count("--study") == o.flags.count("--plan"))
        return DomainResult::invalid("supply exactly one study or plan");
    if (o.flags.count("--study")) {
        auto study = study_file(o, session.charter().revision);
        if (!(study.charter == session.charter()))
            return DomainResult::stale("study differs from charter");
        next = study.plan;
    } else {
        auto parsed = parse_plan_json(input(o.require("--plan")), next);
        if (!parsed.ok())
            return parsed;
    }
    return service.adopt_plan(o.id, next, session.plan() ? session.plan()->revision : 0);
}

std::string action_name(ReviewAction action) {
    switch (action) {
    case ReviewAction::Continue:
        return "step";
    case ReviewAction::Pivot:
        return "pivot";
    case ReviewAction::Replan:
        return "replan";
    case ReviewAction::Stop:
        return "stop";
    case ReviewAction::Conclude:
        return "conclude";
    }
    return "unknown";
}

DomainResult act(ResearchService& service, const Options& o, const ResearchSession& s) {
    auto token = o.require("--token");
    auto review = service.review(o.id);
    if (!review || review->token != token)
        return DomainResult::stale("review no longer matches study");
    if (o.verb == "followup") {
        auto study = study_file(o, s.charter().revision);
        return service.propose_followup(o.id, token, study.observation);
    }
    if (action_name(review->action) != o.verb)
        return DomainResult::refused("action differs from review");
    if (o.verb != "step")
        return service.act(o.id, token, {});
    research_host::Grant grant{o.get("--allow-local"), o.get("--allow-web"), o.get("--allow-mcp"),
                               o.get("--resource")};
    plugins::web::CurlWebTransport web;
    return research_host::step(service, o.id, token, grant, web);
}

DomainResult steering(ResearchService& service, const Options& o) {
    if (o.verb == "propose") {
        ResearchProposal proposal;
        auto parsed = parse_proposal_json(input(o.require("--proposal")), proposal);
        return parsed.ok() ? service.propose(o.id, proposal) : parsed;
    }
    if (o.flags.count("--accept") == o.flags.count("--reject"))
        return DomainResult::invalid("choose accept or reject");
    return service.decide(o.id,
                          {o.revision(), o.flags.count("--accept") != 0, o.require("--reason")});
}

DomainResult dispatch(ResearchService& service, const Options& o, const ResearchSession& s) {
    if (o.verb == "approve")
        return service.approve(o.id, {o.revision(), o.require("--digest")});
    if (o.verb == "plan")
        return plan(service, o, s);
    if (o.verb == "run")
        return service.start_execution(o.id);
    if (o.verb == "pause")
        return service.pause(o.id);
    if (o.verb == "resume")
        return service.resume(o.id);
    if (o.verb == "cancel")
        return service.cancel(o.id, o.require("--reason"));
    if (o.verb == "export")
        return service.export_session(o.id, o.require("--to"));
    if (o.verb == "propose" || o.verb == "decide")
        return steering(service, o);
    return act(service, o, s);
}

Json charter_json(const ResearchCharter& c) {
    return {{"id", c.id},
            {"revision", c.revision},
            {"question", c.question},
            {"objective", c.objective},
            {"scope", c.scope},
            {"methodology", c.methodology},
            {"baseline", c.baseline},
            {"evaluator", c.evaluator},
            {"stopping_criteria", c.stopping_criteria},
            {"deliverables", c.deliverables},
            {"evidence_inclusion", c.evidence_inclusion},
            {"evidence_exclusion", c.evidence_exclusion},
            {"limits",
             {{"wall_seconds", c.limits.wall_seconds},
              {"token_budget", c.limits.token_budget},
              {"storage_bytes", c.limits.storage_bytes},
              {"max_legs", c.limits.max_legs},
              {"max_concurrent_legs", c.limits.max_concurrent_legs}}}};
}

Json review_json(const ResearchReview& r, const ResearchSession& s) {
    Json doc = {{"action", action_name(r.action)},
                {"reason", r.reason},
                {"token", r.token},
                {"evidence", r.evidence},
                {"counterevidence", r.counterevidence},
                {"alternatives", r.alternatives},
                {"gaps", r.gaps},
                {"uncertainty", r.uncertainty},
                {"evidence_complete", r.evidence_complete}};
    auto next = research_host::next_source(s, r);
    if (next && next->kind == SourceKind::Local)
        doc["next_local"] = next->locator;
    if (next && next->kind == SourceKind::Web)
        doc["next_web"] = next->locator;
    if (next && next->kind == SourceKind::Mcp)
        doc["next_mcp"] = {{"server", next->server}, {"uri", next->locator}};
    return doc;
}

void add_progress(Json& doc, const ResearchView& view, const ResearchSession& s) {
    const auto& status = view.status;
    if (status.plan_revision)
        doc["plan_revision"] = *status.plan_revision;
    doc["findings"] = Json::array();
    for (const auto& item : view.findings)
        doc["findings"].push_back({{"id", item.id},
                                   {"leg", item.leg_id},
                                   {"available", item.access == EvidenceAccess::Available},
                                   {"contradicting", item.contradicting}});
    doc["legs"] = Json::array();
    for (const auto& leg : view.legs)
        doc["legs"].push_back({{"id", leg.id},
                               {"state", leg_state_name(leg.state)},
                               {"attempts", leg.attempts},
                               {"depends_on", leg.depends_on},
                               {"open_attempt", leg.open_attempt_id}});
    doc["phase"] = nullptr;
    if (status.phase) {
        static const char* const names[] = {"plan", "execute", "review"};
        doc["phase"] = names[static_cast<unsigned>(*status.phase)];
    }
    if (const auto& proposal = s.proposal()) {
        const auto& p = *proposal;
        doc["proposal"] = {{"revision", p.revision},
                           {"summary", p.summary},
                           {"charter", charter_json(p.charter)},
                           {"impact", p.impact},
                           {"alternatives", p.alternatives},
                           {"objections", p.objections}};
    }
}

Json snapshot(ResearchService& service, const ResearchSession& s) {
    const auto view = service.view(s);
    const auto& status = view.status;
    Json doc = {{"id", status.id},
                {"state", state_name(status.state)},
                {"terminal", status.terminal},
                {"charter_revision", status.charter_revision},
                {"charter_digest", status.charter_digest},
                {"decisions", status.decision_count},
                {"evidence_count", view.evidence_count},
                {"unreadable_evidence", view.unreadable_evidence},
                {"unreadable_attempts", view.unreadable_attempts},
                {"outcome", s.outcome_reason()},
                {"charter", charter_json(s.charter())},
                {"approved", s.approval().has_value()}};
    doc["budget"] = doc["charter"]["limits"];
    doc["budget"]["reserved_tokens"] = view.budget.reserved_tokens;
    doc["budget"]["storage_budget"] = view.budget.storage_budget;
    add_progress(doc, view, s);
    auto review = service.review(status.id);
    if (review)
        doc["review"] = review_json(*review, s);
    return doc;
}

int exit_code(const DomainResult& result) {
    switch (result.status) {
    case DomainStatus::Ok:
        return 0;
    case DomainStatus::Invalid:
        return (result.reason == "research snapshot is missing" ||
                result.reason == "research evidence is not stored")
                   ? 5
                   : 2;
    case DomainStatus::Refused:
        return 3;
    case DomainStatus::Stale:
        return 4;
    case DomainStatus::Unavailable:
        return 6;
    }
    return 6;
}

struct Lock {
    explicit Lock(const fs::path& root)
        : fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {}
    ~Lock() {
        if (fd >= 0)
            ::close(fd);
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    int fd;
};

DomainResult evidence(const fs::path& root, const Options& o, Json& doc) {
    EvidenceRecord r;
    auto loaded = EvidenceLedger(root).get(o.id, o.require("--evidence-id"), r);
    if (!loaded.ok())
        return loaded;
    Json item = {{"id", r.id},
                 {"charter_revision", r.charter_revision},
                 {"leg", r.leg_id},
                 {"sha256", r.content_sha256},
                 {"locator", r.locator},
                 {"provenance", r.provenance},
                 {"publisher", r.publisher},
                 {"retrieved_at", r.retrieved_at},
                 {"excerpt", r.excerpt},
                 {"quality", r.quality},
                 {"independent", r.source_independent},
                 {"available", r.access == EvidenceAccess::Available},
                 {"uncertainty", r.uncertainty}};
    if (r.empirical) {
        const auto& e = *r.empirical;
        item["measurement"] = Json::parse(r.excerpt);
        item["environment"] = e.environment;
        item["seed"] = e.seed;
        item["baseline_revision"] = e.baseline_revision;
        item["candidate_revision"] = e.candidate_revision;
        item["evaluator"] = e.evaluator_id;
        item["config_digest"] = e.config_digest;
        item["dataset_fingerprint"] = e.dataset_fingerprint;
    }
    doc["evidence"] = std::move(item);
    doc["id"] = o.id;
    return {};
}

DomainResult execute(Options& o, const fs::path& root, Json& doc) {
    if (!ensure_private_dir(root.string()))
        return DomainResult::unavailable("cannot open research root");
    Lock lock(root);
    if (lock.fd < 0 || ::flock(lock.fd, LOCK_EX | LOCK_NB) != 0)
        return DomainResult::unavailable("research store busy or unavailable");
    ResearchService service(root);
    DomainResult result;
    if (o.verb == "start")
        result = start(service, o, root);
    else {
        auto stored = service.load(o.id);
        if (!stored.session)
            return stored.result;
        if (o.verb == "evidence")
            return evidence(root, o, doc);
        static const std::set<std::string> reads{"status", "legs", "inspect", "review"};
        if (reads.count(o.verb)) {
            doc = snapshot(service, *stored.session);
            if (o.verb == "review" && !doc.contains("review"))
                return DomainResult::refused("no verified review available");
            return {};
        }
        result = dispatch(service, o, *stored.session);
    }
    if (!result.ok())
        return result;
    auto after = service.load(o.id);
    if (!after.session)
        return after.result;
    doc = snapshot(service, *after.session);
    return {};
}

void print_text(const Options& o, const Json& doc, std::ostream& out) {
    if (o.verb == "inspect" || o.verb == "review" || o.verb == "evidence") {
        out << doc.dump(2) << '\n';
        return;
    }
    out << "research " << o.id << ": " << doc.at("state").get<std::string>()
        << "\ncharter revision " << doc.at("charter_revision") << " digest "
        << doc.at("charter_digest").get<std::string>() << "\n";
    for (const auto& leg : doc.at("legs"))
        out << "leg " << leg.at("id").get<std::string>() << ": "
            << leg.at("state").get<std::string>() << ", attempts " << leg.at("attempts") << "\n";
    if (doc.contains("review"))
        out << "next action: " << doc.at("review").at("action").get<std::string>()
            << " (see review)\n";
    if (doc.at("terminal").get<bool>())
        out << doc.at("outcome").dump() << "\n";
}

struct ResponseFile {
    ResponseFile() = default;
    ResponseFile(const ResponseFile&) = delete;
    ResponseFile& operator=(const ResponseFile&) = delete;
    ~ResponseFile() {
        if (fd >= 0)
            ::close(fd);
    }
    bool reserve(const std::string& path) {
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        return fd >= 0;
    }
    bool write(const Json& doc) {
        if (fd < 0)
            return false;
        const auto bytes = doc.dump(2, ' ', false, Json::error_handler_t::replace) + "\n";
        const bool ok = write_all(fd, bytes);
        const int result = ::close(fd);
        fd = -1;
        return result == 0 && ok;
    }
    int fd = -1;
};

DomainResult invoke(const std::vector<std::string>& args, Options& o, const std::string& root,
                    Json& doc, ResponseFile& response) {
    try {
        o = parse(args);
        const auto target = o.get("--json-out");
        if (!target.empty() && target != "-" && !response.reserve(target))
            return DomainResult::unavailable("cannot create output file");
        const auto path =
            root.empty() ? fs::path(Workspace::state_dir()) / kServiceRootName : fs::path(root);
        return execute(o, path, doc);
    } catch (const std::invalid_argument& e) {
        return DomainResult::invalid(e.what());
    } catch (const Json::exception&) {
        return DomainResult::invalid("malformed research document");
    } catch (const std::exception&) {
        return DomainResult::unavailable("research store unavailable");
    }
}
} // namespace

int run_research_cli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err,
                     const std::string& root) {
    if (args.size() == 1 && (args.front() == "help" || args.front() == "--help")) {
        out << kHelp;
        return 0;
    }
    Options o;
    Json doc = Json::object();
    ResponseFile response;
    const auto result = invoke(args, o, root, doc, response);
    const auto code = exit_code(result);
    doc["ok"] = result.ok();
    doc["exit_code"] = code;
    doc["verb"] = args.empty() ? std::string{} : args.front();
    if (!result.ok())
        doc["error"] = result.reason;
    auto target = o.get("--json-out");
    if (target.empty() && std::find(args.begin(), args.end(), "--json-out") != args.end())
        target = "-";
    if (target == "-")
        out << doc.dump(2, ' ', false, Json::error_handler_t::replace) << "\n";
    else if (!target.empty()) {
        if (!response.write(doc)) {
            err << "error: cannot write JSON response, check status before retrying\n";
            return 6;
        }
    } else if (result.ok())
        print_text(o, doc, out);
    else
        err << "error: " << result.reason << "\n";
    return code;
}
} // namespace agent
