// R5 research commands: the text surface behind /research. Each test drives
// the same handlers the plugin binds to its CommandSpec leaves; no runtime,
// model or UI is involved.

#include "plugins/research/research_commands.h"
#include "test_util.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>

using namespace agent::plugins::research;
namespace fs = std::filesystem;

namespace {

class TempRoot {
public:
    TempRoot() : root(fs::temp_directory_path() / "amber-research-commands-test") {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempRoot() { fs::remove_all(root); }

    fs::path write(const std::string& name, const nlohmann::json& document) {
        const fs::path path = root / name;
        std::ofstream file(path);
        file << document.dump(2);
        return path;
    }

    fs::path root;
};

nlohmann::json charter_document() {
    return {{"id", "res-cache-prefill"},
            {"revision", 1},
            {"question", "Does prefix caching reduce prefill cost?"},
            {"objective", "Compare cached and uncached prefill."},
            {"methodology", "Run a deterministic fake endpoint against both configurations."},
            {"scope", "Read the fixture project. No shell."},
            {"evidence_inclusion", "Measured token counters."},
            {"evidence_exclusion", "Unobserved provider usage."},
            {"stopping_criteria", "Stop after one matched comparison."},
            {"evaluator", "fixture-evaluator"},
            {"baseline", "fixture-baseline"},
            {"deliverables", {"A comparison report."}}};
}

nlohmann::json plan_document() {
    nlohmann::json legs = nlohmann::json::array();
    legs.push_back({{"id", "leg-baseline"}, {"strategy", "fixture"}});
    legs.push_back(
        {{"id", "leg-candidate"}, {"strategy", "fixture"}, {"depends_on", {"leg-baseline"}}});
    return {{"revision", 1}, {"base_charter_revision", 1}, {"legs", legs}};
}

nlohmann::json proposal_document() {
    nlohmann::json charter = charter_document();
    charter["revision"] = 2;
    charter["scope"] = "Read the fixture only.";
    return {{"revision", 1},
            {"base_charter_revision", 1},
            {"summary", "Narrow the scope"},
            {"charter", charter},
            {"impact", "Fewer runs to compare."},
            {"alternatives", {"Keep the current scope"}},
            {"objections", {"None observed"}}};
}

} // namespace

TEST(research_commands_start_reports_the_digest) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    const std::string out = commands.start(temp.write("charter.json", charter_document()).string());
    ASSERT_TRUE(out.find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(out.find("res-cache-prefill") != std::string::npos);
    ASSERT_TRUE(service.load("res-cache-prefill").result.ok());
}

TEST(research_commands_reject_a_missing_or_malformed_charter) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start((temp.root / "missing.json").string()).rfind("error:", 0) == 0);
    std::ofstream broken(temp.root / "broken.json");
    broken << "{ not json";
    broken.close();
    ASSERT_TRUE(commands.start((temp.root / "broken.json").string()).rfind("error:", 0) == 0);
}

TEST(research_commands_approve_plan_run_and_control) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(commands.approve("1 " + digest) == "approved charter revision 1");
    ASSERT_TRUE(commands.plan(temp.write("plan.json", plan_document()).string()) ==
                "adopted plan revision 1");
    ASSERT_TRUE(commands.run("").find("is executing") != std::string::npos);
    const std::string legs = commands.legs("");
    ASSERT_TRUE(legs.find("leg leg-baseline") != std::string::npos);
    ASSERT_TRUE(commands.status("").find("active") != std::string::npos);
    ASSERT_TRUE(commands.pause("").find("is paused") != std::string::npos);
    ASSERT_TRUE(commands.resume("").find("resumed") != std::string::npos);
    ASSERT_TRUE(commands.cancel("stopped by the user").find("cancelled") != std::string::npos);
}

TEST(research_commands_inspect_and_export) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    const std::string inspect = commands.inspect("");
    ASSERT_TRUE(inspect.find("question: Does prefix caching") != std::string::npos);
    const fs::path dir = temp.root / "export";
    fs::create_directories(dir);
    ASSERT_TRUE(commands.export_session(dir.string()).find("exported") != std::string::npos);
    ASSERT_TRUE(fs::exists(dir / "res-cache-prefill-status.txt"));
    ASSERT_TRUE(commands.export_session(dir.string()).rfind("error:", 0) == 0);
}

TEST(research_commands_propose_and_decide) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(commands.approve("1 " + digest) == "approved charter revision 1");
    ASSERT_TRUE(commands.propose(temp.write("proposal.json", proposal_document()).string()) ==
                "proposed revision 1");
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() ==
                ResearchState::AwaitingDecision);
    ASSERT_TRUE(commands.decide("1 accept narrowed").find("accepted") != std::string::npos);
    ASSERT_EQ(service.load("res-cache-prefill").session->charter().revision, 2u);
}

TEST(research_commands_reject_bad_arguments_and_files) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);

    ASSERT_TRUE(commands.status("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.legs("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.inspect("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.run("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.pause("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.resume("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.cancel("stop").rfind("error:", 0) == 0);

    ASSERT_TRUE(commands.start("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.start("one two").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.start((temp.root / "missing.json").string()).rfind("error:", 0) == 0);
    std::ofstream broken(temp.root / "broken.json");
    broken << "{ not json";
    broken.close();
    ASSERT_TRUE(commands.start((temp.root / "broken.json").string()).rfind("error:", 0) == 0);

    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);

    ASSERT_TRUE(commands.approve("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.approve("x digest").rfind("error:", 0) == 0);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(commands.approve("1 stale").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.approve("1 " + digest).find("approved") != std::string::npos);

    ASSERT_TRUE(commands.plan("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.plan((temp.root / "missing-plan.json").string()).rfind("error:", 0) == 0);
    std::ofstream bad_plan(temp.root / "bad-plan.json");
    bad_plan << "{";
    bad_plan.close();
    ASSERT_TRUE(commands.plan((temp.root / "bad-plan.json").string()).rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.plan(temp.write("plan.json", plan_document()).string()).find("adopted") !=
                std::string::npos);

    ASSERT_TRUE(commands.propose("").rfind("error:", 0) == 0);
    ASSERT_TRUE(
        commands.propose((temp.root / "missing-proposal.json").string()).rfind("error:", 0) == 0);
    std::ofstream bad_proposal(temp.root / "bad-proposal.json");
    bad_proposal << "{";
    bad_proposal.close();
    ASSERT_TRUE(commands.propose((temp.root / "bad-proposal.json").string()).rfind("error:", 0) ==
                0);
    const std::string proposal = temp.write("proposal.json", proposal_document()).string();
    ASSERT_TRUE(commands.propose(proposal).find("proposed") != std::string::npos);
    ASSERT_TRUE(commands.decide("2 accept x").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.decide("1 open x").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.decide("1 accept narrowed").find("accepted") != std::string::npos);

    ASSERT_TRUE(commands.export_session("").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.export_session((temp.root / "missing-dir").string()).rfind("error:", 0) ==
                0);
}

TEST(research_commands_parsers_cover_defaults_and_edges) {
    ResearchCharter charter;
    ASSERT_TRUE(parse_charter_json("{}", charter).status == DomainStatus::Invalid);
    ASSERT_TRUE(parse_charter_json(charter_document().dump(), charter).ok());
    nlohmann::json partial = charter_document();
    partial["limits"] = {{"max_legs", 4}};
    ResearchCharter limited;
    ASSERT_TRUE(parse_charter_json(partial.dump(), limited).ok());
    ASSERT_EQ(limited.limits.max_legs, 4u);
    ASSERT_EQ(limited.limits.max_concurrent_legs, 1u);
    ASSERT_TRUE(parse_charter_json("{", charter).status == DomainStatus::Invalid);

    ResearchPlan plan;
    ASSERT_TRUE(parse_plan_json("{}", plan).ok());
    ASSERT_TRUE(plan.legs.empty());
    ASSERT_TRUE(parse_plan_json(R"({"legs": 5})", plan).ok());
    ASSERT_TRUE(plan.legs.empty());
    ASSERT_TRUE(parse_plan_json(R"({"legs": []})", plan).ok());
    ASSERT_TRUE(plan.legs.empty());
    ASSERT_TRUE(parse_plan_json(R"({"legs": [{}]})", plan).ok());
    ASSERT_EQ(plan.legs.size(), 1u);
    ASSERT_TRUE(plan.legs[0].id.empty());
    ASSERT_TRUE(parse_plan_json(R"({"legs": [5]})", plan).status == DomainStatus::Invalid);
    ASSERT_TRUE(parse_plan_json("{", plan).status == DomainStatus::Invalid);

    ResearchProposal proposal;
    ASSERT_TRUE(parse_proposal_json("{}", proposal).status == DomainStatus::Invalid);
    ASSERT_TRUE(parse_proposal_json(R"({"charter": {}})", proposal).status ==
                DomainStatus::Invalid);
    ASSERT_TRUE(parse_proposal_json(proposal_document().dump(), proposal).ok());
    nlohmann::json minimal = proposal_document();
    minimal.erase("alternatives");
    minimal.erase("objections");
    ASSERT_TRUE(parse_proposal_json(minimal.dump(), proposal).ok());
    ASSERT_TRUE(parse_proposal_json("{", proposal).status == DomainStatus::Invalid);
}

TEST(research_commands_read_bounded_file_refuses_missing_and_oversized) {
    TempRoot temp;
    ASSERT_FALSE(read_bounded_file((temp.root / "missing.json").string(), 16).has_value());
    const fs::path big = temp.root / "big.json";
    std::ofstream file(big);
    file << std::string(32, 'x');
    file.close();
    ASSERT_FALSE(read_bounded_file(big.string(), 16).has_value());
    ASSERT_TRUE(read_bounded_file(big.string(), 64).has_value());
}

TEST(research_commands_report_load_failures_for_each_verb) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(commands.status("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.legs("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.inspect("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.run("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.pause("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.resume("missing").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.status("").find("awaiting approval") != std::string::npos);
}

TEST(research_commands_launch_and_reconcile_need_a_host) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.reconcile("", nullptr).rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(commands.launch("", nullptr, HostLaunchContext{}).rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.launch("leg-baseline attempt-1", nullptr, HostLaunchContext{})
                    .find("unavailable") != std::string::npos);
    ASSERT_TRUE(commands.reconcile("a b", nullptr).rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.reconcile("", nullptr).find("unavailable") != std::string::npos);
}

TEST(research_commands_export_refuses_an_existing_status_file) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);
    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    const fs::path dir = temp.root / "export-status";
    fs::create_directories(dir);
    std::ofstream existing(dir / "res-cache-prefill-status.txt");
    existing << "existing";
    existing.close();
    ASSERT_TRUE(commands.export_session(dir.string()).rfind("error:", 0) == 0);
}

TEST(research_commands_cover_missing_current_and_service_failures) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCommands commands(service);

    // No current session: approve/plan/propose refuse on the short-circuit.
    ASSERT_TRUE(commands.approve("1 digest").rfind("error:", 0) == 0);
    ASSERT_TRUE(
        commands.plan(temp.write("plan.json", plan_document()).string()).rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.propose(temp.write("proposal.json", proposal_document()).string())
                    .rfind("error:", 0) == 0);

    ASSERT_TRUE(commands.start(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(commands.approve("1 " + digest).find("approved") != std::string::npos);

    // Plan twice: the second adoption computes the expected revision from the
    // plan the session already carries.
    ASSERT_TRUE(commands.plan(temp.write("plan.json", plan_document()).string()).find("adopted") !=
                std::string::npos);
    nlohmann::json second = plan_document();
    second["revision"] = 2;
    ASSERT_TRUE(commands.plan(temp.write("plan2.json", second).string()).find("adopted") !=
                std::string::npos);

    // A stale plan revision is refused by the compare-and-swap.
    nlohmann::json stale = plan_document();
    stale["revision"] = 1;
    ASSERT_TRUE(commands.plan(temp.write("stale-plan.json", stale).string()).rfind("error:", 0) ==
                0);

    // Propose once, then a stale proposal at the same revision is refused.
    const std::string proposal = temp.write("proposal.json", proposal_document()).string();
    ASSERT_TRUE(commands.propose(proposal).find("proposed") != std::string::npos);
    ASSERT_TRUE(commands.propose(proposal).rfind("error:", 0) == 0);

    // Inspect renders the pending proposal.
    ASSERT_TRUE(commands.inspect("").find("proposal rev") != std::string::npos);

    // Decide validates the revision and the verb before accepting.
    ASSERT_TRUE(commands.decide("x accept why").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.decide("1 open why").rfind("error:", 0) == 0);
    ASSERT_TRUE(commands.decide("1 accept narrowed").find("accepted") != std::string::npos);
}
