// R5 research service: the host-neutral facade over one session's durable
// files. Every command loads, applies one domain operation and saves; nothing
// here runs a model, spawns a process or touches the UI.

#include "plugins/research/research_service.h"
#include "test_util.h"

#include <filesystem>
#include <fstream>

using namespace agent::plugins::research;
namespace fs = std::filesystem;

namespace {

ResearchCharter valid_charter() {
    ResearchCharter charter;
    charter.id = "res-cache-prefill";
    charter.revision = 1;
    charter.question = "Does prefix caching reduce prefill cost?";
    charter.objective = "Compare cached and uncached prefill.";
    charter.methodology = "Run a deterministic fake endpoint against both configurations.";
    charter.scope = "Read the fixture project. No shell.";
    charter.evidence_inclusion = "Measured token counters from the fake endpoint.";
    charter.evidence_exclusion = "Unobserved provider usage.";
    charter.stopping_criteria = "Stop after one matched comparison.";
    charter.evaluator = "fixture-evaluator";
    charter.baseline = "fixture-baseline";
    charter.deliverables = {"A comparison report with measured token counters."};
    return charter;
}

ResearchPlan two_leg_plan(std::uint32_t revision, std::uint32_t base) {
    ResearchPlan plan;
    plan.revision = revision;
    plan.base_charter_revision = base;
    ResearchLeg first;
    first.id = "leg-baseline";
    first.strategy = "fixture";
    ResearchLeg second;
    second.id = "leg-candidate";
    second.strategy = "fixture";
    second.depends_on = {"leg-baseline"};
    plan.legs = {first, second};
    return plan;
}

class TempRoot {
public:
    TempRoot() : root(fs::temp_directory_path() / "amber-research-service-test") {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempRoot() { fs::remove_all(root); }

    fs::path root;
};

} // namespace

TEST(research_service_start_persists_an_awaiting_approval_session) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    StoredResearch stored = service.load("res-cache-prefill");
    ASSERT_TRUE(stored.result.ok());
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(stored.session->state() == ResearchState::AwaitingCharterApproval);
    ResearchService second(temp.root);
    ASSERT_TRUE(second.load("res-cache-prefill").result.ok());
}

TEST(research_service_start_refuses_an_invalid_charter) {
    TempRoot temp;
    ResearchService service(temp.root);
    ResearchCharter charter = valid_charter();
    charter.id = "Bad Id";
    ASSERT_TRUE(service.start(charter).status == DomainStatus::Invalid);
    ASSERT_TRUE(service.load("Bad Id").result.status == DomainStatus::Invalid);
}

TEST(research_service_approve_uses_the_stored_digest) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    StoredResearch stored = service.load("res-cache-prefill");
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, "stale"}).status == DomainStatus::Stale);
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, stored.session->digest()}).ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() == ResearchState::Active);
}

TEST(research_service_runs_the_plan_and_controls_execution) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, digest}).ok());
    ASSERT_TRUE(service.adopt_plan("res-cache-prefill", two_leg_plan(1, 1), 0).ok());
    ASSERT_TRUE(service.start_execution("res-cache-prefill").ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->phase() == ResearchPhase::Execute);
    ASSERT_TRUE(service.pause("res-cache-prefill").ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() == ResearchState::Paused);
    ASSERT_TRUE(service.resume("res-cache-prefill").ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() == ResearchState::Active);
    ASSERT_TRUE(service.cancel("res-cache-prefill", "stopped by the user").ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() == ResearchState::Cancelled);
}

TEST(research_service_propose_and_decide_advance_the_charter) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, digest}).ok());
    ResearchCharter revised = valid_charter();
    revised.revision = 2;
    revised.scope = "Read the fixture only.";
    ResearchProposal proposal;
    proposal.revision = 1;
    proposal.base_charter_revision = 1;
    proposal.summary = "Narrow the scope";
    proposal.charter = revised;
    ASSERT_TRUE(service.propose("res-cache-prefill", proposal).ok());
    ASSERT_TRUE(service.load("res-cache-prefill").session->state() ==
                ResearchState::AwaitingDecision);
    ASSERT_TRUE(service.decide("res-cache-prefill", {1, true, "approved"}).ok());
    ASSERT_EQ(service.load("res-cache-prefill").session->charter().revision, 2u);
}

TEST(research_service_export_writes_once) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    const fs::path dir = temp.root / "export";
    fs::create_directories(dir);
    ASSERT_TRUE(service.export_session("res-cache-prefill", dir).ok());
    ASSERT_TRUE(fs::exists(dir / "res-cache-prefill-status.txt"));
    ASSERT_TRUE(fs::exists(dir / "res-cache-prefill-bibliography.md"));
    ASSERT_TRUE(service.export_session("res-cache-prefill", dir).status == DomainStatus::Refused);
    ASSERT_TRUE(service.export_session("res-cache-prefill", temp.root / "missing").status ==
                DomainStatus::Invalid);
}

TEST(research_service_reports_missing_sessions_stale_plans_and_bad_proposals) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.load("missing-session").result.status == DomainStatus::Invalid);

    ASSERT_TRUE(service.start(valid_charter()).ok());
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, digest}).ok());
    ASSERT_TRUE(service.adopt_plan("res-cache-prefill", two_leg_plan(1, 1), 99).status ==
                DomainStatus::Stale);
    ASSERT_TRUE(service.decide("res-cache-prefill", {1, true, "x"}).status ==
                DomainStatus::Refused);

    ResearchCharter changed = valid_charter();
    changed.id = "other-id";
    changed.revision = 2;
    ResearchProposal proposal;
    proposal.revision = 1;
    proposal.base_charter_revision = 1;
    proposal.summary = "x";
    proposal.charter = changed;
    ASSERT_TRUE(service.propose("res-cache-prefill", proposal).status == DomainStatus::Invalid);

    const StoredResearch stored = service.load("res-cache-prefill");
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(service.view(*stored.session).legs.empty());
    ASSERT_TRUE(service.status_text(*stored.session).find("res-cache-prefill") !=
                std::string::npos);
}

TEST(research_service_reports_a_pending_proposal_and_refuses_a_status_export) {
    TempRoot temp;
    ResearchService service(temp.root);
    ASSERT_TRUE(service.start(valid_charter()).ok());
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(service.approve("res-cache-prefill", {1, digest}).ok());
    ResearchCharter revised = valid_charter();
    revised.revision = 2;
    revised.scope = "Read the fixture only.";
    ResearchProposal proposal;
    proposal.revision = 1;
    proposal.base_charter_revision = 1;
    proposal.summary = "Narrow the scope";
    proposal.charter = revised;
    ASSERT_TRUE(service.propose("res-cache-prefill", proposal).ok());

    const StoredResearch stored = service.load("res-cache-prefill");
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(service.status_text(*stored.session).find("proposal rev") != std::string::npos);

    const fs::path dir = temp.root / "export-status";
    fs::create_directories(dir);
    std::ofstream existing(dir / "res-cache-prefill-status.txt");
    existing << "existing";
    existing.close();
    ASSERT_TRUE(service.export_session("res-cache-prefill", dir).status == DomainStatus::Refused);

    ASSERT_TRUE(service.start_execution("missing").status == DomainStatus::Invalid);
    ASSERT_TRUE(service.pause("missing").status == DomainStatus::Invalid);
    ASSERT_TRUE(service.resume("missing").status == DomainStatus::Invalid);
    ASSERT_TRUE(service.cancel("missing", "x").status == DomainStatus::Invalid);
}
