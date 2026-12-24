#include "plugins/research/research_empirical.h"
#include "plugins/research/research_service.h"
#include "test_util.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace {
namespace res = agent::plugins::research;
using json = nlohmann::json;

struct Trial {
    char dir[64] = "/tmp/amber-empirical-XXXXXX";
    std::filesystem::path root{::mkdtemp(dir)};
    std::string id = "threshold-study";
    res::ResearchService service{root};
    res::ThresholdExperiment experiment{50, 105};

    ~Trial() { std::filesystem::remove_all(root); }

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
