#include "plugins/research/research_sources.h"
#include "tests/research_receipt_fixture.h"
#include <functional>
#include "plugins/research/research_service.h"
#include "plugins/web/web_client.h"
#include "agent/mcp_config.h"
#include "agent/workspace.h"
#include "agent/sha256.h"
#include "tests/test_util.h"

#include "tui/research_workspace.h"
#include "tui/keys.h"
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
namespace obs = agent::plugins::research;
namespace web = agent::plugins::web;
namespace fs = std::filesystem;
using Kind = obs::SourceKind;

struct Sources {
    static fs::path directory() {
        char dir[] = "/tmp/amber-sources-XXXXXX";
        if (!::mkdtemp(dir))
            throw std::runtime_error("cannot create study");
        return fs::canonical(dir);
    }
    fs::path root = directory();
    std::string previous = agent::Workspace::project_root();
    obs::ResearchService service{root};
    obs::ObservationStudy study{"Is the route open?", "Route open", "Route closed", {}};
    Sources() { agent::Workspace::set_root(root.string()); }
    ~Sources() {
        agent::Workspace::set_root(previous);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    bool start() {
        auto charter = study.charter("roads");
        return charter && service.start(*charter).ok() &&
               service.approve("roads", {1, obs::charter_digest(*charter)}).ok() &&
               service.adopt_plan("roads", study.plan(), 0).ok() &&
               service.start_execution("roads").ok();
    }
    obs::EvidenceRecord evidence(const std::string& id) {
        obs::EvidenceRecord out;
        if (!obs::EvidenceLedger(root).get("roads", id, out).ok())
            throw std::runtime_error("missing observation");
        return out;
    }
};

struct Pages : web::WebTransport {
    int calls = 0;
    std::function<void()> hook;
    std::string url;
    web::HttpResponse reply{200, "Route open"};
    std::optional<web::HttpResponse> get(const std::string&, int, int) override {
        throw std::logic_error("unrestricted fetch");
    }
    std::optional<web::HttpResponse> get_exact(const std::string& address, int, int) override {
        ++calls;
        url = address;
        if (hook)
            hook();
        if (reply.status == 0)
            return std::nullopt;
        return reply;
    }
};
} // namespace

TEST(research_observation_local_resume_deduplicates_and_preserves_conflict) {
    Sources t;
    t.study.sources = {{Kind::Local, "a.txt", "city"},
                       {Kind::Local, "copy.txt", "mirror"},
                       {Kind::Local, "b.txt", "county"},
                       {Kind::Local, "c.txt", "county"}};
    std::ofstream(t.root / "a.txt") << "Route open\n";
    std::ofstream(t.root / "copy.txt") << "Route open\n";
    std::ofstream(t.root / "b.txt") << "Route closed\n";
    std::ofstream(t.root / "c.txt") << "Route closed\nUpdate\n";
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto first = t.evidence("source-1");
    ASSERT_EQ(first.content_sha256, agent::sha256_hex("Route open\n"));
    ASSERT_EQ(first.publisher, std::string("city"));
    ASSERT_FALSE(first.retrieved_at.empty());
    ASSERT_TRUE(t.service.pause("roads").ok());
    obs::ResearchService restarted(t.root);
    ASSERT_FALSE(restarted.advance_observation("roads", access).ok());
    ASSERT_TRUE(restarted.resume("roads").ok());
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(restarted.advance_observation("roads", access).ok());
    auto report = restarted.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_TRUE(report->conflict && report->incomplete);
    ASSERT_EQ(report->supporting.size(), 1u);
    ASSERT_EQ(report->duplicates.size(), 1u);
    auto review = restarted.review("roads");
    ASSERT_TRUE(review.has_value());
    ASSERT_FALSE(review->gaps.empty());
    ASSERT_EQ(report->independent_publishers, 2u);
    ASSERT_FALSE(t.evidence("source-2").source_independent);
    ASSERT_FALSE(t.evidence("source-4").source_independent);
    ASSERT_FALSE(restarted.advance_observation("roads", access).ok());
    auto stored = restarted.load("roads");
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(stored.session->phase() == obs::ResearchPhase::Review);
}

TEST(research_observation_rejects_bad_scope_and_refuses_symlinks) {
    Sources t;
    for (const std::string name : {"../escape", "/absolute", ".env", "foo/../x"}) {
        t.study.sources = {{Kind::Local, name, "county"}};
        ASSERT_FALSE(t.study.charter("roads").has_value());
    }
    t.study.sources = {{Kind::Local, "alias", "county"}, {Kind::Local, "missing", "city"}};
    std::ofstream(t.root / "secret") << "Route open";
    fs::create_symlink(t.root / "secret", t.root / "alias");
    ASSERT_TRUE(t.start());
    for (int i = 0; i < 2; ++i)
        ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_EQ(report->unavailable.size(), 2u);
    ASSERT_TRUE(report->incomplete);
}

TEST(research_observation_web_requires_exact_approval_and_never_follows) {
    Sources t;
    Pages pages;
    for (const std::string url :
         {"http://example.org", "https://user@site.org", "https://example.org/?key=x"}) {
        t.study.sources = {{Kind::Web, url, "city"}};
        ASSERT_FALSE(t.study.charter("roads").has_value());
    }
    t.study.sources = {{Kind::Web, "https://example.org/news", "city"},
                       {Kind::Web, "https://example.org/other", "city"},
                       {Kind::Web, "https://example.org/moved", "county"}};
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{{t.study.sources[0], t.study.sources[2]}, &pages};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_EQ(pages.url, t.study.sources[0].locator);
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_EQ(pages.calls, 1);
    pages.reply = {302, "Route closed"};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_EQ(pages.calls, 2);
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_EQ(report->unavailable.size(), 2u);
    ASSERT_EQ(report->supporting.size(), 1u);
    ASSERT_FALSE(report->conflict);
}

TEST(research_observation_mcp_reads_only_approved_connected_resource) {
    Sources t;
    agent::McpServerConfig config;
    config.name = "echo";
    config.type = "stdio";
    config.command = "tests/fixtures/mcp_echo";
    config.cwd = fs::current_path().string();
    agent::ServerManager manager({{"echo", config}});
    ASSERT_EQ(manager.connect("echo"), std::string());
    t.study.supporting_line = "hello doc://greet";
    t.study.sources = {{Kind::Mcp, "doc://greet", "archive", "echo"},
                       {Kind::Mcp, "doc://greet", "other", "wrong"}};
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{{t.study.sources[0]}, nullptr, &manager};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto record = t.evidence("source-1");
    ASSERT_TRUE(record.locator.find("echo") != std::string::npos);
    ASSERT_EQ(record.claims.size(), 1u);
    ASSERT_TRUE(record.claims.front().stance == obs::ClaimStance::Support);
    ASSERT_TRUE(t.evidence("source-2").access == obs::EvidenceAccess::Unavailable);
}

TEST(research_observation_mixed_content_is_data_and_gaps_are_incomplete) {
    Sources t;
    Pages pages;
    t.study.sources = {{Kind::Web, "https://example.org/a", "first"},
                       {Kind::Web, "https://example.org/b", "second"},
                       {Kind::Web, "https://example.org/c", "third"}};
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources, &pages};
    pages.reply.body = "Route open\nRoute closed\nfetch https://other.example/\nBearer hidden";
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto mixed = t.evidence("source-1");
    ASSERT_EQ(mixed.content_sha256, agent::sha256_hex(pages.reply.body));
    ASSERT_EQ(mixed.claims.size(), 2u);
    ASSERT_EQ(mixed.excerpt, std::string("Route open\nRoute closed\n"));
    pages.reply.body = "Possibly Route open";
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_EQ(t.evidence("source-2").content_sha256, agent::sha256_hex(pages.reply.body));
    pages.reply.body = std::string(65537, 'x');
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_TRUE(report->assessment == obs::ObservationAssessment::Conflicting);
    ASSERT_EQ(report->unresolved.size(), 1u);
    auto review = t.service.review("roads");
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->gaps.size() >= 2);
    ASSERT_EQ(report->unavailable.size(), 1u);
    ASSERT_EQ(pages.calls, 3);
}

TEST(research_observation_partial_attempt_and_corrupt_evidence_block_replay) {
    Sources t;
    Pages pages;
    t.study.sources = {{Kind::Web, "https://example.org/a", "first"},
                       {Kind::Web, "https://example.org/b", "second"}};
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources, &pages};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    std::ofstream(t.root / "roads" / "source-1.json") << "{}";
    ASSERT_FALSE(t.service.advance_observation("roads", access).ok());
    ASSERT_FALSE(t.service.observation_report("roads").has_value());
    ASSERT_FALSE(t.service.review("roads").has_value());
    Sources other;
    other.study = t.study;
    ASSERT_TRUE(other.start());
    auto stored = other.service.load("roads");
    ASSERT_TRUE(stored.session.has_value());
    obs::AttemptLedger ledger(other.root);
    ASSERT_TRUE(
        ledger
            .reserve(*stored.session, {"roads", "source-1", "source-1", 1, 0, "observation"}, {}, 0)
            .ok());
    ASSERT_FALSE(other.service.advance_observation("roads", access).ok());
    ASSERT_EQ(pages.calls, 1);
}

TEST(research_observation_corroboration_requires_distinct_publishers_and_content) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "first"}, {Kind::Local, "two", "second"}};
    std::ofstream(t.root / "one") << "Route open\nFirst bulletin";
    std::ofstream(t.root / "two") << "Route open\nSecond bulletin";
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto partial = t.service.observation_report("roads");
    ASSERT_TRUE(partial.has_value());
    ASSERT_TRUE(partial->assessment == obs::ObservationAssessment::Insufficient);
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_TRUE(report->assessment == obs::ObservationAssessment::Supported);
    ASSERT_FALSE(report->incomplete);
    ASSERT_EQ(report->independent_publishers, 2u);
}

TEST(research_observation_explicit_grants_do_not_replace_study_approval) {
    Sources t;
    Pages pages;
    t.study.sources = {{Kind::Web, "https://example.org/a", "first"}};
    auto charter = t.study.charter("roads");
    ASSERT_TRUE(charter.has_value());
    ASSERT_TRUE(t.service.start(*charter).ok());
    obs::ObservationAccess access{t.study.sources, &pages};
    ASSERT_FALSE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.approve("roads", {1, obs::charter_digest(*charter)}).ok());
    ASSERT_TRUE(t.service.adopt_plan("roads", t.study.plan(), 0).ok());
    ASSERT_TRUE(t.service.start_execution("roads").ok());
    std::ofstream(t.root / "roads" / "source-1.json") << "orphan";
    ASSERT_FALSE(t.service.advance_observation("roads", access).ok());
    ASSERT_EQ(pages.calls, 0);
}

TEST(research_observation_remote_and_local_copies_do_not_corroborate) {
    Sources t;
    Pages pages;
    t.study.sources = {{Kind::Local, "one", "first"},
                       {Kind::Web, "https://example.org/a", "second"}};
    std::ofstream(t.root / "one") << pages.reply.body;
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources, &pages};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_EQ(report->supporting.size(), 1u);
    ASSERT_EQ(report->duplicates.size(), 1u);
    ASSERT_EQ(report->independent_publishers, 1u);
    ASSERT_TRUE(report->assessment == obs::ObservationAssessment::Insufficient);
}

TEST(research_observation_two_independent_counterexamples_are_reported) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "first"}, {Kind::Local, "two", "second"}};
    std::ofstream(t.root / "one") << "Route closed\r\nFirst bulletin";
    std::ofstream(t.root / "two") << "Route closed\nSecond bulletin";
    ASSERT_TRUE(t.start());
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_TRUE(report->assessment == obs::ObservationAssessment::Contradicted);
    ASSERT_EQ(report->contradicting.size(), 2u);
}

TEST(research_review_conflict_proposes_pivot_and_rejection_preserves_evidence) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}, {Kind::Local, "two", "county"}};
    std::ofstream(t.root / "one") << "Route open";
    std::ofstream(t.root / "two") << "Route closed";
    ASSERT_TRUE(t.start());
    for (int i = 0; i < 2; ++i) {
        auto step = t.service.review("roads");
        ASSERT_TRUE(step.has_value());
        ASSERT_TRUE(step->action == obs::ReviewAction::Continue);
        ASSERT_TRUE(t.service.act("roads", step->token, {t.study.sources}).ok());
    }
    auto review = t.service.review("roads");
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->action == obs::ReviewAction::Pivot);
    ASSERT_FALSE(review->alternatives.empty());
    ASSERT_FALSE(review->counterevidence.empty());
    ASSERT_FALSE(t.service.act("roads", review->token, {}).ok());
    auto revised = t.study;
    revised.question = "Is the route open today?";
    ASSERT_TRUE(t.service.propose_followup("roads", review->token, revised).ok());
    ASSERT_FALSE(t.service.review("roads").has_value());
    ASSERT_TRUE(t.service.decide("roads", {1, false, "retain scope"}).ok());
    ASSERT_FALSE(t.service.propose_followup("roads", review->token, revised).ok());
    auto again = t.service.review("roads");
    ASSERT_TRUE(again.has_value());
    ASSERT_TRUE(again->action == obs::ReviewAction::Pivot);
    ASSERT_EQ(again->evidence.size(), 2u);
}

TEST(research_review_replan_requires_reapproval_and_keeps_revisions_separate) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}};
    std::ofstream(t.root / "one") << "Route open";
    ASSERT_TRUE(t.start());
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    auto review = t.service.review("roads");
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->action == obs::ReviewAction::Replan);
    ASSERT_FALSE(review->gaps.empty());
    auto next = t.study;
    ASSERT_FALSE(t.service.act("roads", review->token, {}).ok());
    ASSERT_FALSE(t.service.propose_followup("roads", review->token, next).ok());
    next.question = "Another question?";
    ASSERT_FALSE(t.service.propose_followup("roads", review->token, next).ok());
    next = t.study;
    next.sources.push_back({Kind::Local, "two", "county"});
    std::ofstream(t.root / "two") << "Notice\nRoute open";
    ASSERT_TRUE(t.service.propose_followup("roads", review->token, next).ok());
    ASSERT_TRUE(t.service.decide("roads", {1, true, "add independent source"}).ok());
    auto stored = t.service.load("roads");
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_FALSE(t.service.advance_observation("roads", {next.sources}).ok());
    ASSERT_TRUE(t.service.approve("roads", {2, stored.session->digest()}).ok());
    auto plan = next.plan(stored.session->charter().revision);
    ASSERT_TRUE(t.service.adopt_plan("roads", plan, 0).ok());
    ASSERT_TRUE(t.service.start_execution("roads").ok());
    for (int i = 0; i < 2; ++i)
        ASSERT_TRUE(t.service.advance_observation("roads", {next.sources}).ok());
    auto final = t.service.review("roads");
    ASSERT_TRUE(final.has_value());
    ASSERT_TRUE(final->action == obs::ReviewAction::Conclude);
    ASSERT_EQ(final->evidence.size(), 2u);
    ASSERT_EQ(t.evidence("source-1").charter_revision, 1u);
    ASSERT_TRUE(t.service.act("roads", final->token, {}).ok());
}

TEST(research_review_rejects_missing_studies_and_premature_followups) {
    Sources t;
    ASSERT_FALSE(t.service.review("roads").has_value());
    ASSERT_FALSE(t.service.act("roads", "missing", {}).ok());
    ASSERT_FALSE(t.service.propose_followup("roads", "missing", t.study).ok());
    t.study.sources = {{Kind::Local, "one", "city"}};
    ASSERT_TRUE(t.start());
    auto step = t.service.review("roads");
    ASSERT_TRUE(step.has_value());
    ASSERT_FALSE(t.service.propose_followup("roads", step->token, t.study).ok());
    ASSERT_TRUE(t.service.act("roads", step->token, {t.study.sources}).ok());
    ASSERT_FALSE(t.service.propose_followup("roads", step->token, t.study).ok());
}

TEST(research_observation_rejects_ambiguous_and_unsafe_sources) {
    Sources t;
    for (const std::string bad : {"", " ", "a\n", "a\x7f", "\xff", "Bearer a", "sk-a", "api_key",
                                  "a/", "a//b", "/a", "a?b", ".git/config"}) {
        t.study.sources = {{Kind::Local, bad, "city"}};
        ASSERT_FALSE(t.study.charter("roads"));
    }
    const std::vector<obs::ObservationSource> invalid{
        {Kind::Local, std::string("a\0b", 3), "city"}, {Kind::Local, "a", ""},
        {Kind::Local, "a", "city", "server"},          {Kind::Web, "https:///missing-host", "city"},
        {Kind::Web, "http://example.org", "city"},     {Kind::Mcp, "file://a", "city", ""},
        {Kind::Mcp, "missing", "city", "server"},      {static_cast<Kind>(99), "a", "city"}};
    for (const auto& source : invalid) {
        t.study.sources = {source};
        ASSERT_FALSE(t.study.charter("roads"));
    }
    t.study.sources = {{Kind::Local, "one", "city"}};
    ASSERT_FALSE(t.study.charter("../roads"));
    t.study.sources.resize(17, t.study.sources.front());
    ASSERT_FALSE(t.study.charter("roads"));
    t.study.sources.resize(2);
    ASSERT_FALSE(t.study.charter("roads"));
    t.study.sources.resize(1);
    auto copy = t.study;
    copy.question.assign(513, 'a');
    ASSERT_FALSE(copy.charter("roads"));
    copy = t.study;
    copy.supporting_line.clear();
    ASSERT_FALSE(copy.charter("roads"));
    copy = t.study;
    copy.contrary_line.clear();
    ASSERT_FALSE(copy.charter("roads"));
    copy.contrary_line = copy.supporting_line;
    ASSERT_FALSE(copy.charter("roads"));
}

TEST(research_observation_local_text_boundaries_and_duplicate_lines) {
    Sources t;
    ASSERT_FALSE(t.service.observation_report("roads"));
    ASSERT_FALSE(t.service.advance_observation("roads", {}).ok());
    for (const auto* name : {"mixed", "huge", "binary", "empty", "folder"})
        t.study.sources.push_back({Kind::Local, name, "city"});
    std::ofstream(t.root / "mixed") << "\nRoute open\r\nRoute open\nRoute closed\nRoute closed";
    std::ofstream(t.root / "huge") << std::string(65537, 'x');
    std::ofstream(t.root / "binary") << "\xff";
    std::ofstream(t.root / "empty") << "";
    fs::create_directory(t.root / "folder");
    ASSERT_TRUE(t.start());
    for (size_t i = 0; i < t.study.sources.size(); ++i)
        ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_EQ(report->unavailable.size(), 4u);
    ASSERT_EQ(report->supporting.size(), 1u);
    ASSERT_EQ(report->contradicting.size(), 1u);
}

TEST(research_observation_unavailable_transports_and_unresolved_text) {
    Sources t;
    Pages pages;
    t.study.sources = {{Kind::Mcp, "file://a", "one", "server"}};
    for (int i = 1; i <= 5; ++i)
        t.study.sources.push_back({Kind::Web, "https://example.org/" + std::to_string(i), "two"});
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    access.web = &pages;
    for (int status : {0, 500, 200}) {
        pages.reply = {status, "unknown"};
        ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    }
    pages.hook = []() { throw std::runtime_error("offline"); };
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    auto report = t.service.observation_report("roads");
    ASSERT_TRUE(report.has_value());
    ASSERT_EQ(report->unavailable.size(), 5u);
}

TEST(research_observation_expiry_during_read_and_failed_writes) {
    for (int failure : {0, 1, 2, 3}) {
        Sources t;
        Pages pages;
        t.study.sources = {{Kind::Web, "https://example.org/a", "first"}};
        ASSERT_TRUE(t.start());
        auto dir = t.root / "roads";
        pages.hook = [&] {
            if (failure == 0)
                fs::remove(dir / ".wall");
            if (failure == 1)
                std::ofstream(dir / "source-1.json") << "busy";
            if (failure == 2)
                std::ofstream(dir / "filler") << std::string(1100000, 'x');
            if (failure == 3)
                t.service.cancel("roads", "withdrawn");
        };
        auto result = t.service.advance_observation("roads", {t.study.sources, &pages});
        ASSERT_EQ(result.ok(), failure == 0);
        ASSERT_EQ(pages.calls, 1);
        if (failure == 0)
            ASSERT_TRUE(t.evidence("source-1").access == obs::EvidenceAccess::Unavailable);
    }
}

TEST(research_observation_rejects_unrestorable_and_changed_protocols) {
    for (const auto* raw :
         {"{}", "{\"sources\":1}", "{\"sources\":[]}",
          "{\"support\":\"a\",\"contradict\":\"b\",\"sources\":[]}", "changed", "plan"}) {
        Sources t;
        t.study.sources = {{Kind::Local, "one", "city"}, {Kind::Local, "two", "state"}};
        auto c = t.study.charter("roads");
        ASSERT_TRUE(c.has_value());
        auto plan = t.study.plan();
        if (std::string(raw) == "changed")
            c->baseline = "changed";
        else if (std::string(raw) == "plan")
            plan.legs.pop_back();
        else
            c->scope = raw;
        ASSERT_TRUE(t.service.start(*c).ok());
        ASSERT_TRUE(t.service.approve("roads", {1, obs::charter_digest(*c)}).ok());
        ASSERT_TRUE(t.service.adopt_plan("roads", plan, 0).ok());
        ASSERT_TRUE(t.service.start_execution("roads").ok());
        ASSERT_FALSE(t.service.observation_report("roads"));
    }
}

TEST(research_observation_checks_receipts_and_recovers_before_review) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}};
    std::ofstream(t.root / "one") << "unknown";
    ASSERT_TRUE(t.start());
    auto stored = t.service.load("roads");
    ASSERT_TRUE(stored.session.has_value());
    auto dir = t.root / "roads";
    auto snapshot = dir / "snapshot.json";
    fs::copy_file(snapshot, t.root / "before");
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    fs::copy_file(t.root / "before", snapshot, fs::copy_options::overwrite_existing);
    ASSERT_TRUE(t.service.advance_observation("roads", {}).ok());
    auto attempts = dir / "attempts";
    auto path = attempts / "source-1.json";
    auto bad = attempts / "bad.json";
    std::ofstream(bad) << "{}";
    ASSERT_FALSE(t.service.observation_report("roads"));
    fs::copy_file(path, bad, fs::copy_options::overwrite_existing);
    ASSERT_FALSE(t.service.observation_report("roads"));
    fs::remove(path);
    ASSERT_FALSE(t.service.observation_report("roads"));
    fs::rename(bad, path);
    research_fixture::replace_payload(path, {{"charter_revision", 2}});
    ASSERT_FALSE(t.service.observation_report("roads"));
    research_fixture::replace_payload(path, {{"charter_revision", 1}, {"owner_id", "other"}});
    ASSERT_FALSE(t.service.observation_report("roads"));
    auto record = t.evidence("source-1");
    record.locator = "other";
    fs::remove(dir / "source-1.json");
    ASSERT_TRUE(obs::EvidenceLedger(t.root).put(record).ok());
    ASSERT_FALSE(t.service.observation_report("roads"));
}

TEST(research_observation_refuses_lost_clock_and_unconnected_mcp) {
    Sources t;
    t.study.sources = {{Kind::Mcp, "doc://a", "library", "server"}};
    agent::ServerManager manager({});
    ASSERT_TRUE(t.start());
    auto clock = t.root / "roads" / ".wall";
    fs::rename(clock, t.root / "clock");
    ASSERT_FALSE(t.service.advance_observation("roads", {}).ok());
    fs::rename(t.root / "clock", clock);
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources, nullptr, &manager}).ok());
    ASSERT_TRUE(t.evidence("source-1").access == obs::EvidenceAccess::Unavailable);
}

TEST(research_observation_rejects_source_resolving_outside_workspace) {
    Sources t;
    fs::create_directory_symlink(t.root.parent_path(), t.root / "escape");
    t.study.sources = {{Kind::Local, "escape", "city"}};
    ASSERT_TRUE(t.start());
    ASSERT_TRUE(t.service.advance_observation("roads", {t.study.sources}).ok());
    ASSERT_TRUE(t.evidence("source-1").access == obs::EvidenceAccess::Unavailable);
}

TEST(research_observation_missing_workspace_cannot_fall_back_to_process_directory) {
    Sources t;
    agent::ScopedProjectRoot missing((t.root / "deleted").string());
    obs::ObservationSource source{Kind::Local, "Makefile.in", "project"};
    std::string reason;
    ASSERT_FALSE(obs::read_source(source, {{source}}, reason));
    ASSERT_FALSE(reason.empty());
}

TEST(research_workspace_keeps_observations_and_counterevidence_after_sources_disappear) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"},
                       {Kind::Local, "two", "county"},
                       {Kind::Local, "gone", "state"}};
    std::ofstream(t.root / "one") << "Route open\n";
    std::ofstream(t.root / "two") << "Route closed\n";
    ASSERT_TRUE(t.start());
    obs::ObservationAccess access{t.study.sources};
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.pause("roads").ok());
    auto paused = tui::research_detail(t.root, "roads");
    ASSERT_TRUE(paused.header.find("paused") != std::string::npos);
    ASSERT_TRUE(t.service.resume("roads").ok());
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    ASSERT_TRUE(t.service.advance_observation("roads", access).ok());
    fs::remove(t.root / "one");
    fs::remove(t.root / "two");
    const auto screen = tui::research_detail(t.root, "roads");
    ASSERT_TRUE(screen.header.find("review") != std::string::npos);
    std::string text;
    for (const auto& row : screen.rows)
        text += row.text + "\n";
    ASSERT_TRUE(text.find("contradicts") != std::string::npos);
    ASSERT_TRUE(text.find("unavailable") != std::string::npos);
    ASSERT_TRUE(text.find("Route closed") != std::string::npos);
    ASSERT_TRUE(text.find("county") != std::string::npos);
    ASSERT_TRUE(text.find("Evidence (3)") != std::string::npos);
}

TEST(research_workspace_refuses_busy_and_unsafe_paths_without_creating_state) {
    Sources t;
    ASSERT_TRUE(tui::research_studies(t.root / "absent").empty());
    ASSERT_FALSE(fs::exists(t.root / "absent"));
    t.study.sources = {{Kind::Local, "one", "city"}};
    ASSERT_TRUE(t.start());
    fs::create_directory_symlink(t.root / "roads", t.root / "alias");
    ASSERT_EQ(tui::research_studies(t.root).size(), 1u);
    ASSERT_TRUE(tui::research_detail(t.root, "alias").rows.empty());
    const int fd = ::open(t.root.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(::flock(fd, LOCK_EX | LOCK_NB) == 0);
    const auto locked = tui::research_detail(t.root, "roads");
    const auto list = tui::research_studies(t.root);
    ::close(fd);
    ASSERT_TRUE(locked.header.find("busy") != std::string::npos);
    ASSERT_TRUE(list.front().second.find("busy") != std::string::npos);
    auto lock = t.root / "roads" / "writer.lock";
    ASSERT_TRUE(fs::remove(lock));
    ASSERT_TRUE(tui::research_detail(t.root, "roads").rows.empty());
    ASSERT_FALSE(fs::exists(lock));
    std::ofstream(lock) << "";
    std::ofstream(t.root / "roads" / "snapshot.json") << "corrupt";
    ASSERT_TRUE(tui::research_detail(t.root, "roads").header.find("Unavailable") !=
                std::string::npos);
    ASSERT_TRUE(tui::research_studies(t.root).front().second.find("unavailable") !=
                std::string::npos);
}

TEST(research_workspace_scrolls_and_refreshes_in_place) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}};
    ASSERT_TRUE(t.start());
    tui::ResearchWorkspace workspace(t.root);
    ASSERT_FALSE(workspace.key('x'));
    workspace.open("roads");
    ASSERT_TRUE(workspace.opened());
    ASSERT_TRUE(workspace.key(tui::keys::kEnd));
    auto bottom = workspace.paint({38, 8});
    ASSERT_TRUE(bottom.surface.row_text(5).find("Evidence") != std::string::npos);
    for (int key : {int(tui::keys::kUp), int(tui::keys::kDown), int(tui::keys::kPPage),
                    int(tui::keys::kNPage), int(tui::keys::kHome)}) {
        ASSERT_TRUE(workspace.key(key));
        workspace.paint({38, 8});
    }
    ASSERT_TRUE(t.service.pause("roads").ok());
    ASSERT_TRUE(workspace.key('r'));
    ASSERT_TRUE(workspace.paint({80, 16}).surface.row_text(1).find("paused") != std::string::npos);
    ASSERT_TRUE(workspace.key('x'));
    ASSERT_TRUE(workspace.key(27));
    ASSERT_FALSE(workspace.opened());
    ASSERT_TRUE(workspace.studies().front().second.find("paused") != std::string::npos);
    tui::ScreenView board;
    board.header = "Work";
    board.rows.resize(20);
    tui::paint_work(board, {50, 10}, 19);
    ASSERT_EQ(board.first_row, 14);
    ASSERT_TRUE(board.scroll_up);
    ASSERT_FALSE(board.scroll_down);
}

TEST(research_workspace_requires_explicit_confirmation_for_each_exact_read) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}, {Kind::Local, "two", "county"}};
    std::ofstream(t.root / "one") << "Route open\n";
    std::ofstream(t.root / "two") << "Route open\nUpdate\n";
    ASSERT_TRUE(t.start());
    tui::ResearchWorkspace board(t.root);
    board.open("roads");
    ASSERT_TRUE(board.key('v'));
    ASSERT_TRUE(board.paint({100, 40}).surface.row_text(0).find("Authorize source") !=
                std::string::npos);
    ASSERT_TRUE(board.key('a'));
    ASSERT_TRUE(board.key(27));
    ASSERT_EQ(obs::AttemptLedger(t.root).scan("roads").records.size(), 0u);
}

TEST(research_workspace_revalidates_source_grants_and_proposal_revisions) {
    Sources t;
    t.study.sources = {{Kind::Local, "one", "city"}};
    std::ofstream(t.root / "one") << "Route open\n";
    ASSERT_TRUE(t.start());
    Pages web;
    auto inspect = [&] { return tui::inspect_review(t.root, "roads"); };
    auto confirm = [&](const auto& shown, bool yes, const std::string& reason) {
        return tui::confirm_review(t.root, "roads", shown, yes, reason, web);
    };
    auto read = inspect();
    ASSERT_EQ(confirm(read, false, ""), "No change");
    ASSERT_TRUE(t.service.pause("roads").ok());
    ASSERT_TRUE(confirm(read, true, "").find("changed") != std::string::npos);
    ASSERT_EQ(obs::AttemptLedger(t.root).scan("roads").records.size(), 0u);
    ASSERT_TRUE(t.service.resume("roads").ok());
    ASSERT_TRUE(confirm(inspect(), true, "").find("Read attempted") != std::string::npos);
    ASSERT_TRUE(inspect().action == tui::StudyAction::None);
    t.study.sources.push_back({Kind::Local, "two", "county"});
    auto propose = [&] {
        return t.service.propose_followup("roads", t.service.review("roads").value().token, t.study)
            .ok();
    };
    ASSERT_TRUE(propose());
    const auto first = inspect();
    ASSERT_TRUE(first.action == tui::StudyAction::Proposal);
    ASSERT_TRUE(confirm(first, false, " ").find("Refused") != std::string::npos);
    ASSERT_EQ(confirm(first, false, "Need more sources"), "Proposal rejected");
    ASSERT_TRUE(propose());
    ASSERT_TRUE(confirm(first, true, "Stale").find("changed") != std::string::npos);
    ASSERT_TRUE(confirm(inspect(), true, "Widen scope").find("accepted") != std::string::npos);
    auto stored = t.service.load("roads").session.value();
    ASSERT_FALSE(stored.approval().has_value());
    ASSERT_EQ(stored.decisions().back().rationale, "Widen scope");
    ASSERT_TRUE(inspect().action == tui::StudyAction::Charter);
    ASSERT_EQ(confirm(inspect(), true, ""), "Charter approved");
    ASSERT_FALSE(t.service.start_execution("roads").ok());
}
