#include "tui/research_workspace.h"
#include <algorithm>
#include "tests/research_receipt_fixture.h"
#include "plugins/research/research_empirical.h"
#include "plugins/research/research_service.h"
#include "test_util.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <nlohmann/json.hpp>

namespace {
namespace res = agent::plugins::research;
using json = nlohmann::json;

struct Trial {
    static std::filesystem::path scratch() {
        char dir[64] = "/tmp/amber-empirical-XXXXXX";
        if (!::mkdtemp(dir))
            throw std::runtime_error("cannot create empirical scratch directory");
        return dir;
    }
    std::filesystem::path root{scratch()};
    std::string id = "threshold-study";
    res::ResearchService service{root};
    res::ThresholdExperiment experiment{50, 105};

    ~Trial() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    bool begin(const res::ResearchCharter& charter) {
        return service.start(charter).ok() &&
               service.approve(id, {1, res::charter_digest(charter)}).ok() &&
               service.adopt_plan(id, experiment.plan(), 0).ok() &&
               service.start_execution(id).ok();
    }

    res::EvidenceRecord record(const std::string& name) const {
        res::EvidenceRecord out;
        if (!res::EvidenceLedger(root).get(id, name, out).ok())
            throw std::runtime_error("missing empirical evidence");
        return out;
    }
};
} // namespace

TEST(research_empirical_matches_arms_and_resumes_with_one_frozen_holdout) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.experiment.step(t.root, t.id, 0).ok());
    auto tuning = t.record("tuning");
    auto data = json::parse(tuning.excerpt);
    ASSERT_EQ(data["runs"].size(), 2u);
    ASSERT_TRUE(data["runs"][0]["class"] == "improvement");
    ASSERT_TRUE(data["runs"][1]["class"] == "invalid");
    ASSERT_EQ(data["runs"][0]["pairs"].size(), 3u);
    const auto& pairs = data["runs"][0]["pairs"];
    ASSERT_TRUE(pairs[0]["baseline"] == 82 && pairs[1]["baseline"] == 80 &&
                pairs[2]["baseline"] == 81);
    ASSERT_TRUE(t.service.pause(t.id).ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 1).ok());
    ASSERT_TRUE(res::ResearchService(t.root).resume(t.id).ok());
    res::ThresholdExperiment restarted(50, 105);
    ASSERT_TRUE(restarted.step(t.root, t.id, 2).ok());
    auto final = t.record("holdout");
    auto report = json::parse(final.excerpt);
    ASSERT_EQ(report["runs"].size(), 1u);
    ASSERT_TRUE(report["runs"][0]["threshold"] == 50);
    ASSERT_TRUE(report["runs"][0]["class"] == "improvement");
    const auto& held = report["runs"][0]["pairs"];
    ASSERT_TRUE(held[0]["baseline"] == 76 && held[1]["baseline"] == 81 &&
                held[2]["baseline"] == 80);
    ASSERT_TRUE(final.empirical->dataset_fingerprint != tuning.empirical->dataset_fingerprint);
    ASSERT_TRUE(final.empirical->seed != tuning.empirical->seed);
    ASSERT_FALSE(restarted.step(t.root, t.id, 3).ok());
    ASSERT_EQ(res::AttemptLedger(t.root).scan(t.id).records.size(), 2u);
}

TEST(research_empirical_keeps_negative_and_tied_results_without_holdout) {
    Trial t;
    t.experiment = res::ThresholdExperiment(0, 30);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.experiment.step(t.root, t.id, 0).ok());
    auto runs = json::parse(t.record("tuning").excerpt)["runs"];
    ASSERT_TRUE(runs[0]["class"] == "regression");
    ASSERT_TRUE(runs[1]["class"] == "inconclusive");
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 1).ok());
    ASSERT_EQ(res::EvidenceLedger(t.root).recent(t.id, 10).total, 1u);
}

TEST(research_empirical_refuses_protocol_drift_unknown_time_and_cancelled_work) {
    Trial t;
    auto charter = t.experiment.charter(t.id);
    ASSERT_TRUE(t.begin(charter));
    ASSERT_FALSE(res::ThresholdExperiment(60, 105).step(t.root, t.id, 0).ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, std::nullopt).ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, charter.limits.wall_seconds).ok());
    ASSERT_TRUE(t.service.cancel(t.id, "stop").ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 1).ok());
    ASSERT_TRUE(res::AttemptLedger(t.root).scan(t.id).records.empty());
}

TEST(research_empirical_rejects_changed_evaluator_and_damaged_evidence) {
    Trial t;
    auto charter = t.experiment.charter(t.id);
    charter.evaluator = "candidate supplied score";
    ASSERT_TRUE(t.begin(charter));
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
    Trial clean;
    ASSERT_TRUE(clean.begin(clean.experiment.charter(clean.id)));
    ASSERT_TRUE(clean.experiment.step(clean.root, clean.id, 0).ok());
    std::ofstream(clean.root / clean.id / "tuning.json") << "{}";
    ASSERT_FALSE(clean.experiment.step(clean.root, clean.id, 1).ok());
    ASSERT_EQ(res::AttemptLedger(clean.root).scan(clean.id).records.size(), 1u);
}

TEST(research_empirical_reservation_survives_crash_without_replay) {
    Trial t;
    auto c = t.experiment.charter(t.id);
    ASSERT_TRUE(t.service.start(c).ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
    ASSERT_TRUE(t.service.approve(t.id, {1, res::charter_digest(c)}).ok());
    ASSERT_TRUE(t.service.adopt_plan(t.id, t.experiment.plan(), 0).ok());
    ASSERT_TRUE(t.service.start_execution(t.id).ok());
    auto stored = t.service.load(t.id);
    ASSERT_TRUE(stored.session.has_value());
    res::AttemptLedger attempts(t.root);
    ASSERT_TRUE(
        attempts.reserve(*stored.session, {t.id, "tuning", "tuning", 1, 0, "fixture"}, {}, 0).ok());
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 1).ok());
    ASSERT_EQ(attempts.scan(t.id).records.size(), 1u);
    ASSERT_EQ(res::EvidenceLedger(t.root).recent(t.id, 1).total, 0u);
}

TEST(research_empirical_reproduces_selection_across_independent_stores) {
    Trial a, b;
    for (auto* trial : {&a, &b}) {
        trial->experiment = res::ThresholdExperiment(40, 50);
        ASSERT_TRUE(trial->begin(trial->experiment.charter(trial->id)));
        ASSERT_TRUE(trial->experiment.step(trial->root, trial->id, 0).ok());
        ASSERT_TRUE(trial->experiment.step(trial->root, trial->id, 1).ok());
    }
    ASSERT_EQ(a.record("tuning").excerpt, b.record("tuning").excerpt);
    ASSERT_EQ(a.record("holdout").excerpt, b.record("holdout").excerpt);
    auto report = json::parse(a.record("tuning").excerpt);
    ASSERT_TRUE(report["selected"] == 50);
    ASSERT_TRUE(report["runs"][0]["class"] == "improvement");
    for (const auto& pair : report["runs"][1]["pairs"])
        ASSERT_TRUE(pair["candidate"] == 100);
}

TEST(research_service_empirical_resumes_by_id_and_enters_review) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    ASSERT_TRUE(t.service.pause(t.id).ok());
    res::ResearchService restarted(t.root);
    ASSERT_FALSE(restarted.advance_empirical(t.id).ok());
    ASSERT_TRUE(restarted.resume(t.id).ok());
    ASSERT_TRUE(restarted.advance_empirical(t.id).ok());
    auto stored = restarted.load(t.id);
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(stored.session->phase() == res::ResearchPhase::Review);
    ASSERT_FALSE(restarted.advance_empirical(t.id).ok());
    ASSERT_EQ(res::AttemptLedger(t.root).scan(t.id).records.size(), 2u);
    ASSERT_TRUE(json::parse(t.record("holdout").excerpt)["runs"][0]["threshold"] == 50);
}

TEST(research_service_empirical_reviews_negative_without_using_holdout) {
    Trial t;
    t.experiment = res::ThresholdExperiment(0, 30);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto stored = t.service.load(t.id);
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(stored.session->phase() == res::ResearchPhase::Review);
    ASSERT_FALSE(std::filesystem::exists(t.root / t.id / "holdout.json"));
}

TEST(research_service_empirical_recovers_settled_holdout_without_rerunning) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.experiment.step(t.root, t.id, 0).ok());
    ASSERT_TRUE(t.experiment.step(t.root, t.id, 1).ok());
    auto before = t.record("holdout");
    ASSERT_TRUE(res::ResearchService(t.root).advance_empirical(t.id).ok());
    ASSERT_EQ(t.record("holdout").content_sha256, before.content_sha256);
    ASSERT_EQ(res::AttemptLedger(t.root).scan(t.id).records.size(), 2u);
}

TEST(research_service_empirical_refuses_missing_or_corrupt_clock_and_full_study) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    auto file = t.root / t.id / ".wall";
    std::ofstream(file) << "bad";
    ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
    std::filesystem::remove(file);
    ASSERT_FALSE(res::ResearchService(t.root).advance_empirical(t.id).ok());
    ASSERT_TRUE(res::AttemptLedger(t.root).scan(t.id).records.empty());
    Trial full;
    ASSERT_TRUE(full.begin(full.experiment.charter(full.id)));
    std::ofstream(full.root / full.id / "source.bin") << std::string(65536, 'x');
    ASSERT_FALSE(full.service.advance_empirical(full.id).ok());
    ASSERT_FALSE(std::filesystem::exists(full.root / full.id / "tuning.json"));
}

TEST(research_review_empirical_requires_holdout_and_fresh_confirmation) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    auto first = t.service.review(t.id);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(first->action == res::ReviewAction::Continue);
    ASSERT_TRUE(t.service.act(t.id, first->token, {}).ok());
    res::ResearchService restarted(t.root);
    ASSERT_FALSE(restarted.act(t.id, first->token, {}).ok());
    auto tuning = restarted.review(t.id);
    ASSERT_TRUE(tuning.has_value());
    ASSERT_TRUE(tuning->action == res::ReviewAction::Continue);
    ASSERT_EQ(tuning->evidence.size(), 1u);
    ASSERT_TRUE(restarted.act(t.id, tuning->token, {}).ok());
    auto final = restarted.review(t.id);
    ASSERT_TRUE(final.has_value());
    ASSERT_TRUE(final->action == res::ReviewAction::Conclude);
    ASSERT_EQ(final->evidence.size(), 2u);
    ASSERT_FALSE(final->uncertainty.empty());
    ASSERT_TRUE(restarted.act(t.id, final->token, {}).ok());
    ASSERT_FALSE(restarted.act(t.id, final->token, {}).ok());
    auto saved = t.service.load(t.id);
    ASSERT_TRUE(saved.session.has_value());
    ASSERT_TRUE(saved.session->state() == res::ResearchState::Completed);
    ASSERT_TRUE(saved.session->outcome_reason().find("holdout") != std::string::npos);
}

TEST(research_review_empirical_negative_and_invalid_have_different_outcomes) {
    Trial t;
    t.experiment = res::ThresholdExperiment(0, 30);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto result = t.service.review(t.id);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->action == res::ReviewAction::Conclude);
    ASSERT_FALSE(result->counterevidence.empty());
    Trial invalid;
    invalid.experiment = res::ThresholdExperiment(-1, 101);
    ASSERT_TRUE(invalid.begin(invalid.experiment.charter(invalid.id)));
    ASSERT_TRUE(invalid.service.advance_empirical(invalid.id).ok());
    auto review = invalid.service.review(invalid.id);
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->action == res::ReviewAction::Pivot);
    ASSERT_FALSE(review->gaps.empty());
    ASSERT_FALSE(invalid.service.act(invalid.id, review->token, {}).ok());
}

TEST(research_review_stops_on_lost_budget_and_blocks_tampered_conclusions) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    auto before = t.service.review(t.id);
    ASSERT_TRUE(before.has_value());
    std::filesystem::remove(t.root / t.id / ".wall");
    ASSERT_FALSE(t.service.act(t.id, before->token, {}).ok());
    auto stopped = t.service.review(t.id);
    ASSERT_TRUE(stopped.has_value());
    ASSERT_TRUE(stopped->action == res::ReviewAction::Stop);
    ASSERT_TRUE(t.service.act(t.id, stopped->token, {}).ok());
    Trial changed;
    ASSERT_TRUE(changed.begin(changed.experiment.charter(changed.id)));
    ASSERT_TRUE(changed.service.advance_empirical(changed.id).ok());
    ASSERT_TRUE(changed.service.advance_empirical(changed.id).ok());
    auto ready = changed.service.review(changed.id);
    ASSERT_TRUE(ready.has_value());
    std::ofstream(changed.root / changed.id / "holdout.json") << "{}";
    ASSERT_FALSE(changed.service.act(changed.id, ready->token, {}).ok());
}

TEST(research_review_empirical_pivot_can_be_approved_without_reusing_holdout) {
    Trial t;
    t.experiment = res::ThresholdExperiment(30, 30);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto review = t.service.review(t.id);
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->action == res::ReviewAction::Pivot);
    res::ObservationStudy study{"Is there independent validation?",
                                "Validated",
                                "Rejected",
                                {{res::SourceKind::Local, "report", "reviewer"}}};
    ASSERT_TRUE(t.service.propose_followup(t.id, review->token, study).ok());
    ASSERT_TRUE(t.service.decide(t.id, {1, true, "check external evidence"}).ok());
    auto stored = t.service.load(t.id);
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(t.service.approve(t.id, {2, stored.session->digest()}).ok());
    ASSERT_TRUE(t.service.adopt_plan(t.id, study.plan(2), 0).ok());
    ASSERT_TRUE(t.service.start_execution(t.id).ok());
    ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
    ASSERT_TRUE(t.service.advance_observation(t.id, {}).ok());
    auto updated = t.service.review(t.id);
    ASSERT_TRUE(updated.has_value());
    ASSERT_TRUE(updated->action == res::ReviewAction::Replan);
    ASSERT_EQ(updated->evidence.size(), 1u);
    ASSERT_EQ(updated->evidence.front(), std::string("r2-source-1"));
    ASSERT_FALSE(std::filesystem::exists(t.root / t.id / "holdout.json"));
}

TEST(research_empirical_refuses_missing_studies_and_malformed_protocols) {
    Trial empty;
    ASSERT_FALSE(empty.service.advance_empirical(empty.id).ok());
    ASSERT_FALSE(empty.experiment.step(empty.root, empty.id, 0).ok());
    for (const auto* values : {"false", "[]", "[null,1]", "[1,null]", "[50,105]"}) {
        Trial t;
        auto c = t.experiment.charter(t.id);
        c.scope = std::string("{\"thresholds\":") + values + "}";
        ASSERT_TRUE(t.begin(c));
        ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
        ASSERT_FALSE(t.service.review(t.id));
    }
}

TEST(research_empirical_refuses_unreadable_reservation_and_missing_stage) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    auto stored = t.service.load(t.id);
    ASSERT_TRUE(stored.session.has_value());
    ASSERT_TRUE(stored.session->begin_review().ok());
    ASSERT_FALSE(t.experiment.assess(t.root, *stored.session));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    ASSERT_FALSE(t.experiment.assess(t.root, *stored.session));
    auto dir = t.root / t.id / "attempts";
    std::ofstream(dir / "extra.json") << "{}";
    ASSERT_FALSE(t.service.review(t.id));
    ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
    std::filesystem::copy_file(dir / "tuning.json", dir / "extra.json",
                               std::filesystem::copy_options::overwrite_existing);
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
}

TEST(research_empirical_stale_tuning_and_malformed_holdout_are_not_reviewable) {
    Trial t;
    t.experiment = res::ThresholdExperiment(50, 40);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    const auto tuning = t.record("tuning");
    auto body = json::parse(tuning.excerpt);
    const auto original = body;
    body["selected"] = 40;
    ASSERT_TRUE(research_fixture::replace_report(t.root, tuning, body));
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
    ASSERT_TRUE(research_fixture::replace_report(t.root, tuning, original));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto held = t.record("holdout");
    auto report = json::parse(held.excerpt);
    for (const auto& changes : std::vector<json>{{{"protocol", "wrong"}},
                                                 {{"runs", json::array()}},
                                                 {{"runs", json::array({json::object()})}},
                                                 {{"runs", json::array({{{"threshold", 40}}})}}}) {
        auto bad = report;
        bad.update(changes);
        ASSERT_TRUE(research_fixture::replace_report(t.root, held, bad));
        ASSERT_FALSE(t.service.review(t.id));
    }
    for (const auto* key : {"runs", "protocol"}) {
        auto bad = report;
        bad.erase(key);
        ASSERT_TRUE(research_fixture::replace_report(t.root, held, bad));
        ASSERT_FALSE(t.service.review(t.id));
    }
    ASSERT_TRUE(research_fixture::replace_report(t.root, held, report));
    body.erase("selected");
    ASSERT_TRUE(research_fixture::replace_report(t.root, tuning, body));
    ASSERT_FALSE(t.service.review(t.id));
}

TEST(research_empirical_inconclusive_holdout_requires_pivot) {
    Trial t;
    t.experiment = res::ThresholdExperiment(33, 105);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto review = t.service.review(t.id);
    ASSERT_TRUE(review.has_value());
    ASSERT_TRUE(review->action == res::ReviewAction::Pivot);
}

TEST(research_empirical_failed_publication_never_replays) {
    for (auto name : {"tuning.json.tmp", "attempts/tuning.result.json.tmp"}) {
        Trial t;
        ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
        std::filesystem::create_directories(t.root / t.id / name);
        ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
        ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
        ASSERT_FALSE(t.service.review(t.id));
    }
}

TEST(research_empirical_wrong_plan_and_missing_approval_cannot_run) {
    Trial t;
    auto c = t.experiment.charter(t.id);
    ASSERT_TRUE(t.service.start(c).ok());
    auto draft = t.service.load(t.id);
    ASSERT_TRUE(draft.session.has_value());
    ASSERT_FALSE(t.experiment.assess(t.root, *draft.session));
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
    ASSERT_TRUE(t.service.approve(t.id, {1, res::charter_digest(c)}).ok());
    auto plan = t.experiment.plan();
    plan.legs.pop_back();
    ASSERT_TRUE(t.service.adopt_plan(t.id, plan, 0).ok());
    ASSERT_TRUE(t.service.start_execution(t.id).ok());
    ASSERT_FALSE(t.service.review(t.id));
    ASSERT_FALSE(t.service.advance_empirical(t.id).ok());
}

TEST(research_empirical_rejects_unknown_stages_and_non_measurements) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto record = t.record("tuning");
    auto dir = t.root / t.id;
    auto attempts = dir / "attempts";
    namespace fs = std::filesystem;
    fs::copy_file(attempts / "tuning.json", attempts / "extra.json");
    fs::copy_file(attempts / "tuning.result.json", attempts / "extra.result.json");
    research_fixture::replace_payload(attempts / "extra.json", {{"leg_id", "extra"}});
    auto extra = record;
    extra.id = extra.attempt_id = extra.leg_id = "extra";
    ASSERT_TRUE(research_fixture::replace_report(t.root, extra, json::parse(extra.excerpt)));
    ASSERT_FALSE(t.service.review(t.id));
    fs::remove(attempts / "extra.json");
    record.kind = res::EvidenceKind::Source;
    record.empirical.reset();
    record.publisher = "local";
    record.retrieved_at = "2026-01-01";
    ASSERT_TRUE(research_fixture::replace_report(t.root, record, json::parse(record.excerpt)));
    ASSERT_FALSE(t.experiment.step(t.root, t.id, 0).ok());
}

TEST(research_workspace_reads_a_restarted_experiment_without_retrying_an_open_attempt) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto studies = tui::research_studies(t.root);
    ASSERT_EQ(studies.size(), 1u);
    ASSERT_EQ(studies.front().first, t.id);
    auto screen = tui::research_detail(t.root, t.id);
    auto contains = [&](const std::string& text) {
        return std::any_of(screen.rows.begin(), screen.rows.end(), [&](const auto& row) {
            return row.text.find(text) != std::string::npos;
        });
    };
    ASSERT_TRUE(contains("Tokens"));
    ASSERT_TRUE(contains("Wall"));
    ASSERT_TRUE(contains("Storage"));
    ASSERT_TRUE(contains("tuning"));
    ASSERT_TRUE(contains("Evidence (1)"));
    ASSERT_TRUE(contains("succeeded"));
    const auto attempts = t.root / t.id / "attempts";
    ASSERT_TRUE(std::filesystem::remove(attempts / "tuning.result.json"));
    screen = tui::research_detail(t.root, t.id);
    ASSERT_TRUE(contains("Unsettled attempt"));
    ASSERT_FALSE(std::filesystem::exists(attempts / "tuning.result.json"));
    ASSERT_FALSE(std::filesystem::exists(t.root / t.id / "holdout.json"));
}

TEST(research_workspace_reports_pending_review_recovery_without_rewriting_snapshot) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    auto file = t.root / t.id / "snapshot.json";
    const auto saved = t.root / "executing";
    std::filesystem::copy_file(file, saved);
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    std::filesystem::copy_file(saved, file, std::filesystem::copy_options::overwrite_existing);
    const auto view = tui::research_detail(t.root, t.id);
    ASSERT_TRUE(std::any_of(view.rows.begin(), view.rows.end(), [](const auto& row) {
        return row.text.find("pending recovery") != std::string::npos;
    }));
    ASSERT_TRUE(t.service.load(t.id).session->phase() == res::ResearchPhase::Execute);
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    ASSERT_TRUE(t.service.load(t.id).session->phase() == res::ResearchPhase::Review);
}

TEST(research_workspace_empirical_pivot_demands_reason_and_separate_approval) {
    Trial t;
    t.experiment = res::ThresholdExperiment(30, 30);
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    ASSERT_TRUE(t.service.advance_empirical(t.id).ok());
    res::ObservationStudy study{
        "Is it open?", "Open", "Closed", {{res::SourceKind::Local, "one", "city"}}};
    auto propose = [&] {
        return t.service.propose_followup(t.id, t.service.review(t.id).value().token, study).ok();
    };
    tui::ResearchWorkspace board(t.root);
    board.open(t.id);
    for (const char choice : std::string("da")) {
        ASSERT_TRUE(propose());
        board.key('v');
        board.key('G');
        auto view = board.paint({100, 18});
        ASSERT_TRUE(view.surface.row_text(0).find("Review proposal") != std::string::npos);
        board.key(choice);
        board.key('\r');
        ASSERT_TRUE(board.paint({100, 18}).surface.row_text(17).find("Reason") !=
                    std::string::npos);
        for (char key : std::string("scopex\b\r"))
            board.key(key);
        ASSERT_TRUE(board.paint({100, 18}).surface.row_text(17).find("y confirm") !=
                    std::string::npos);
        board.key('y');
        ASSERT_TRUE(agent::test::wait_until([&] {
            return board.paint({100, 18}).surface.row_text(2).find("Proposal") != std::string::npos;
        }));
        auto session = t.service.load(t.id).session.value();
        ASSERT_EQ(session.decisions().back().rationale, "scope");
        ASSERT_EQ(session.decisions().back().accepted, choice == 'a');
    }
    ASSERT_TRUE(tui::inspect_review(t.root, t.id).action == tui::StudyAction::Charter);
}

TEST(research_workspace_offers_stop_only_after_empirical_clock_loss) {
    Trial t;
    ASSERT_TRUE(t.begin(t.experiment.charter(t.id)));
    auto initial = tui::inspect_review(t.root, t.id);
    ASSERT_TRUE(initial.action == tui::StudyAction::None);
    std::filesystem::remove(t.root / t.id / ".wall");
    auto stop = tui::inspect_review(t.root, t.id);
    ASSERT_TRUE(stop.action == tui::StudyAction::Stop);
    tui::ResearchWorkspace board(t.root);
    board.open(t.id);
    board.key('v');
    board.paint({100, 40});
    board.key('a');
    ASSERT_TRUE(board.paint({100, 40}).surface.row_text(39).find("Cancel study") !=
                std::string::npos);
    board.key('y');
    ASSERT_TRUE(agent::test::wait_until([&] {
        return board.paint({100, 40}).surface.row_text(2).find("Study stopped") !=
               std::string::npos;
    }));
    ASSERT_TRUE(t.service.load(t.id).session->state() == res::ResearchState::Cancelled);
}
