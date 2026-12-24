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
