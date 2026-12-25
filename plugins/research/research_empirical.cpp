#include "plugins/research/research_empirical.h"
#include "agent/sha256.h"
#include "plugins/research/research_service.h"

#include <sys/utsname.h>

#include <algorithm>
#include <vector>
#include <nlohmann/json.hpp>

namespace agent::plugins::research {
namespace {
using Json = nlohmann::json;
using Seeds = std::array<std::uint32_t, 3>;
constexpr Seeds kTune{17, 29, 43};
constexpr Seeds kFinal{101, 127, 149};
constexpr int kBaseline = 30;
constexpr char kEvaluator[] = "threshold-accuracy-v1";

// This scratch target is data only. There is no candidate callback or path.
// Labels, scores and the split are computed exclusively by the evaluator.
struct Classifier {
    int threshold;
    bool predict(int input) const { return input >= threshold; }
};

struct Split {
    Seeds seeds;
    std::array<std::array<int, 100>, 3> samples{};
    std::string fingerprint;
};

Split dataset(const Seeds& seeds) {
    Split data{seeds, {}, {}};
    for (size_t i = 0; i < seeds.size(); ++i) {
        auto state = seeds[i];
        for (auto& sample : data.samples[i]) {
            state = state * 1664525u + 1013904223u;
            sample = static_cast<int>((state >> 8) % 100);
        }
    }
    data.fingerprint = agent::sha256_hex(Json{seeds, data.samples, "label=x>=50"}.dump());
    return data;
}

int accuracy(Classifier target, const std::array<int, 100>& samples) {
    return static_cast<int>(std::count_if(samples.begin(), samples.end(), [target](int x) {
        return target.predict(x) == (x >= 50);
    }));
}

struct Run {
    Json record;
    int gain = 0;
    int low = 101;
    int high = -101;
};

Run measure(const Split& data, int threshold) {
    Run run;
    run.record = {{"threshold", threshold},
                  {"diff", "-threshold=30\n+threshold=" + std::to_string(threshold)},
                  {"class", "invalid"},
                  {"pairs", Json::array()}};
    if (threshold < 0 || threshold > 99) {
        run.record["reason"] = "threshold outside 0..99";
        return run;
    }
    for (size_t i = 0; i < data.seeds.size(); ++i) {
        const int baseline = accuracy({kBaseline}, data.samples[i]);
        const int score = accuracy({threshold}, data.samples[i]);
        const int delta = score - baseline;
        run.record["pairs"].push_back(
            {{"seed", data.seeds[i]}, {"baseline", baseline}, {"candidate", score}});
        run.low = std::min(run.low, delta);
        run.high = std::max(run.high, delta);
        run.gain += delta;
    }
    run.record["delta_range"] = {run.low, run.high};
    run.record["class"] = "inconclusive";
    if (classify_measurement(0, run.low, 1, true) == MeasurementClass::Improvement)
        run.record["class"] = "improvement";
    if (classify_measurement(0, run.high, 1, true) == MeasurementClass::Regression)
        run.record["class"] = "regression";
    return run;
}

struct Report {
    Json runs = Json::array();
    std::optional<int> selected;
    int best_gain = 0;
};

Report compare(const Split& data, const std::vector<int>& candidates) {
    Report report;
    for (int threshold : candidates) {
        Run run = measure(data, threshold);
        if (run.record["class"] == "improvement" && run.gain > report.best_gain) {
            report.selected = threshold;
            report.best_gain = run.gain;
        }
        report.runs.push_back(std::move(run.record));
    }
    return report;
}

std::string environment() {
    struct utsname host {};
    if (::uname(&host) != 0)
        return "unknown hardware; integer fixture";
    return std::string(host.sysname) + " " + host.release + " " + host.machine;
}

EvidenceRecord evidence(const ResearchCharter& charter, const Split& split, const Report& report,
                        const std::string& stage) {
    EvidenceRecord out;
    out.id = out.attempt_id = out.leg_id = stage;
    out.research_id = charter.id;
    out.charter_revision = charter.revision;
    out.kind = EvidenceKind::Measurement;
    out.provenance = stage + ".json";
    out.locator = "runs";
    out.quality = "Synthetic paired accuracy per 100. Human review required.";
    out.uncertainty = "Observed min/max paired gain over three seeds, no population claim.";
    out.source_independent = false;
    EmpiricalRecord protocol;
    protocol.evaluator_id = kEvaluator;
    protocol.baseline_revision = agent::sha256_hex(charter.baseline);
    protocol.config_digest = charter_binding_sha256(charter);
    Json revisions = Json::array();
    for (const auto& run : report.runs)
        revisions.push_back(run.at("diff"));
    protocol.candidate_revision = agent::sha256_hex(revisions.dump());
    protocol.dataset_split = stage;
    protocol.dataset_fingerprint = split.fingerprint;
    protocol.seed = Json(split.seeds).dump();
    protocol.environment = environment();
    protocol.token_count = 0;
    out.empirical = protocol;
    Json body = {{"protocol", protocol.config_digest},
                 {"dataset", split.fingerprint},
                 {"split", stage},
                 {"runs", report.runs},
                 {"metric", "correct per 100"},
                 {"acceptance", "gain >1 on every seed"},
                 {"review", "human"}};
    if (report.selected)
        body["selected"] = *report.selected;
    out.excerpt = body.dump();
    out.content_sha256 = agent::sha256_hex(out.excerpt);
    return out;
}

bool completed_tuning(const AttemptScan& scan) {
    if (scan.records.size() != 1 || scan.unreadable)
        return false;
    const AttemptRecord& row = scan.records.front();
    return row.attempt_id == "tuning" && row.leg_id == "tuning" && row.settled &&
           row.outcome == AttemptOutcome::Succeeded && row.charter_revision == 1;
}

DomainResult admit(const ResearchSession& session, const ResearchCharter& expected,
                   std::optional<std::uint64_t> elapsed_seconds) {
    if (!(session.charter() == expected) || !(session.plan() == ThresholdExperiment::plan()))
        return DomainResult::stale("empirical protocol changed");
    if (session.phase() != ResearchPhase::Execute || !session.approval())
        return DomainResult::refused("experiment requires approved execution");
    if (!elapsed_seconds || *elapsed_seconds >= session.charter().limits.wall_seconds)
        return DomainResult::refused("experiment has no remaining time");
    return {};
}

bool matches_protocol(const EmpiricalRecord& actual, const EmpiricalRecord& expected) {
    return actual.baseline_revision == expected.baseline_revision &&
           actual.candidate_revision == expected.candidate_revision &&
           actual.dataset_split == "tuning" && actual.seed == expected.seed &&
           actual.token_count == expected.token_count &&
           actual.config_digest == expected.config_digest &&
           actual.dataset_fingerprint == expected.dataset_fingerprint &&
           actual.evaluator_id == kEvaluator;
}

// Recompute selection solely from frozen tuning inputs. Never accept a score
// or a winner supplied by a caller, even in a structurally valid evidence file.
std::optional<int> frozen_winner(const EvidenceLedger& ledger, const ResearchCharter& charter,
                                 const std::array<int, 2>& candidates) {
    EvidenceRecord saved;
    if (!ledger.get(charter.id, "tuning", saved).ok() || !saved.empirical)
        return std::nullopt;
    const Split data = dataset(kTune);
    const Report report = compare(data, {candidates[0], candidates[1]});
    const auto expected = evidence(charter, data, report, "tuning");
    if (!expected.empirical || saved.kind != expected.kind || saved.access != expected.access ||
        saved.charter_revision != charter.revision || saved.leg_id != expected.leg_id ||
        saved.attempt_id != expected.attempt_id || saved.provenance != expected.provenance ||
        saved.excerpt != expected.excerpt || saved.content_sha256 != expected.content_sha256 ||
        !matches_protocol(*saved.empirical, *expected.empirical))
        return std::nullopt;
    return report.selected;
}

DomainResult finish(const AttemptLedger& attempts, const EvidenceLedger& ledger,
                    const EvidenceRecord& record, std::uint64_t budget) {
    const auto saved = ledger.put(record, budget);
    AttemptAccounting accounting;
    accounting.usage_known = true;
    accounting.retryable = false;
    accounting.reason = saved.reason;
    accounting.summary = evidence_digest(record);
    if (saved.ok())
        accounting.artifact_path = record.provenance;
    auto outcome = saved.ok() ? AttemptOutcome::Succeeded : AttemptOutcome::Failed;
    auto settled =
        attempts.settle_attempt(record.research_id, record.attempt_id, outcome, accounting);
    return settled.ok() ? saved : settled;
}
} // namespace

ResearchCharter ThresholdExperiment::charter(const std::string& id) const {
    ResearchCharter c;
    c.id = id;
    c.question = "Can either approved threshold improve accuracy?";
    c.objective = "Maximize correct classifications per 100.";
    c.scope = Json{{"thresholds", thresholds_}, {"target", "in-memory classifier (0..99)"}}.dump();
    c.methodology =
        "Paired seeds 17,29,43 then 101,127,149. All deltas >1 or all <-1, else inconclusive.";
    c.evidence_inclusion = "Record paired scores, range, revisions and invalid attempts.";
    c.evidence_exclusion = "No candidate-supplied scores or holdout feedback during selection.";
    c.stopping_criteria =
        "One tuning round. Highest improving sum, first on ties. One final holdout. Human review.";
    c.evaluator = kEvaluator;
    c.baseline = "threshold=30";
    c.deliverables = {"Matched tuning evidence and, if eligible, one holdout report."};
    c.limits = {2, 1, 60, 1, 65536};
    return c;
}

ResearchPlan ThresholdExperiment::plan() {
    return {1, 1, {{"tuning", {}, kEvaluator}, {"holdout", {"tuning"}, kEvaluator}}};
}

DomainResult ThresholdExperiment::step(const std::filesystem::path& root, const std::string& id,
                                       std::optional<std::uint64_t> elapsed_seconds) const {
    auto stored = ResearchService(root).load(id);
    if (!stored.session)
        return stored.result;
    const auto& session = *stored.session;
    auto admitted = admit(session, charter(id), elapsed_seconds);
    if (!admitted.ok())
        return admitted;
    AttemptLedger attempts(root);
    EvidenceLedger ledger(root);
    const auto scan = attempts.scan(id);
    const bool final = !scan.records.empty();
    std::vector<int> candidates{thresholds_[0], thresholds_[1]};
    std::vector<std::string> completed;
    std::error_code ec;
    const auto target = root / id / (final ? "holdout.json" : "tuning.json");
    if (std::filesystem::symlink_status(target, ec).type() != std::filesystem::file_type::not_found)
        return DomainResult::refused("evidence already exists or is inaccessible");
    if (scan.unreadable || (final && !completed_tuning(scan)))
        return DomainResult::refused("attempt already reserved or unusable");
    if (final) {
        auto selected = frozen_winner(ledger, session.charter(), thresholds_);
        if (!selected)
            return DomainResult::refused("no verified improvement for holdout");
        candidates = {*selected};
        completed.emplace_back("tuning");
    }
    const std::string stage = final ? "holdout" : "tuning";
    AttemptIntent intent{id, stage, stage, 1, 0, "fixture"};
    auto reserved = attempts.reserve(session, intent, completed, elapsed_seconds);
    if (!reserved.ok())
        return reserved;
    const auto data = dataset(final ? kFinal : kTune);
    return finish(attempts, ledger,
                  evidence(session.charter(), data, compare(data, candidates), stage),
                  session.charter().limits.storage_bytes);
}
namespace {
std::optional<ThresholdExperiment> approved_trial(const ResearchCharter& charter) {
    const auto scope = Json::parse(charter.scope, nullptr, false);
    if (!scope.contains("thresholds"))
        return std::nullopt;
    const auto& values = scope.at("thresholds");
    if (!values.is_array() || values.size() != 2 || !values[0].is_number_integer() ||
        !values[1].is_number_integer())
        return std::nullopt;
    ThresholdExperiment trial(values[0].get<int>(), values[1].get<int>());
    if (!(trial.charter(charter.id) == charter))
        return std::nullopt;
    return trial;
}

bool verified_record(const std::filesystem::path& root, const std::string& id,
                     const AttemptRecord& row, EvidenceRecord& record) {
    return row.succeeded && row.owner_id == "fixture" && row.attempt_id == row.leg_id &&
           row.charter_revision == 1 && EvidenceLedger(root).get(id, row.attempt_id, record).ok() &&
           record.kind == EvidenceKind::Measurement && record.leg_id == row.leg_id &&
           record.attempt_id == row.attempt_id && record.charter_revision == row.charter_revision &&
           row.summary == evidence_digest(record) &&
           record.content_sha256 == agent::sha256_hex(record.excerpt);
}

// The settlement binds the evidence digest. A crash between settlement and
// saving Review must never trigger another holdout evaluation.
bool ready_for_review(const std::filesystem::path& root, const std::string& id) {
    const auto scan = AttemptLedger(root).scan(id);
    if (scan.unreadable || scan.records.empty() || scan.records.size() > 2)
        return false;
    bool final = false;
    bool tuning = false;
    for (const auto& row : scan.records) {
        EvidenceRecord record;
        if (!verified_record(root, id, row, record))
            return false;
        if (row.leg_id == "holdout")
            final = true;
        if (row.leg_id == "tuning") {
            tuning = true;
            const auto body = Json::parse(record.excerpt, nullptr, false);
            if (body.is_object() && !body.contains("selected"))
                final = true;
        }
    }
    return tuning && final;
}
} // namespace

DomainResult ResearchService::advance_empirical(std::string_view id) {
    const auto stored = load(id);
    if (!stored.session)
        return stored.result;
    const auto& session = *stored.session;
    const auto trial = approved_trial(session.charter());
    if (!trial || session.phase() != ResearchPhase::Execute || !session.approval() ||
        !(session.plan() == ThresholdExperiment::plan()))
        return DomainResult::refused("approved empirical execution required");
    const auto& key = session.charter().id;
    if (!ready_for_review(root_, key)) {
        auto result = trial->step(root_, key, 0);
        if (!result.ok() || !ready_for_review(root_, key))
            return result;
    }
    return mutate(id, [&session](ResearchSession& current) {
        if (!(current == session))
            return DomainResult::stale("empirical study changed before review");
        return current.begin_review();
    });
}
namespace {
void interpret_runs(ResearchReview& review, const Json& runs, const std::string& stage) {
    for (const auto& run : runs) {
        const auto name = stage + " threshold " + run.at("threshold").dump();
        if (run.at("class") == "invalid")
            review.gaps.push_back(name + " outside the permitted range");
        if (run.at("class") == "regression")
            review.counterevidence.push_back(name + " regressed with paired range " +
                                             run.at("delta_range").dump());
        if (run.at("class") == "inconclusive")
            review.gaps.push_back(name + " did not clear the paired margin");
    }
}

ResearchReview empirical_review(const Json& tuning, const Json& held, bool executing) {
    ResearchReview review;
    review.uncertainty =
        "Three paired seeds per split. Results apply only to this synthetic fixture.";
    review.alternatives = {"Check whether tuning gains are specific to the sampled inputs.",
                           "Keep the baseline unless independent measurements justify a change."};
    if (!tuning.empty())
        interpret_runs(review, tuning.at("runs"), "tuning");
    if (!held.empty())
        interpret_runs(review, held.at("runs"), "holdout");
    if (executing) {
        review.action = ReviewAction::Continue;
        review.reason = tuning.empty()
                            ? "Measure the two approved candidates against baseline."
                            : "Advance the frozen comparison or recover its settled review.";
    } else if (!held.empty() && held.contains("selected")) {
        review.action = ReviewAction::Conclude;
        review.reason = "Threshold " + held.at("selected").dump() +
                        " improved on every holdout seed. Paired gain range " +
                        held.at("runs").at(0).at("delta_range").dump() + " per 100.";
    } else if (held.empty() && !review.counterevidence.empty()) {
        review.action = ReviewAction::Conclude;
        review.reason = "No tested candidate met the tuning rule. Retain the baseline.";
    } else {
        review.action = ReviewAction::Pivot;
        review.reason = "The comparison is inconclusive. Seek independent evidence without reusing "
                        "the holdout.";
    }
    return review;
}

bool read_stages(const std::filesystem::path& root, const ResearchCharter& charter,
                 const AttemptScan& scan, Json& tuning, Json& held) {
    for (const auto& row : scan.records) {
        EvidenceRecord record;
        if (!verified_record(root, charter.id, row, record))
            return false;
        auto body = Json::parse(record.excerpt, nullptr, false);
        if (!body.is_object() || !body.contains("protocol") ||
            body.at("protocol") != charter_binding_sha256(charter))
            return false;
        if (row.leg_id == "tuning")
            tuning = std::move(body);
        else if (row.leg_id == "holdout")
            held = std::move(body);
        else
            return false;
    }
    return true;
}

bool consistent_stages(const Json& tuning, const Json& held, bool executing) {
    if (!held.empty() &&
        (!tuning.contains("selected") || !held.contains("runs") || held.at("runs").size() != 1))
        return false;
    if (!executing && (tuning.empty() || tuning.contains("selected") == held.empty()))
        return false;
    return true;
}
} // namespace

std::optional<ResearchReview> ThresholdExperiment::assess(const std::filesystem::path& root,
                                                          const ResearchSession& session) {
    const auto& charter = session.charter();
    if (!approved_trial(charter) || !(session.plan() == plan()))
        return std::nullopt;
    const auto scan = AttemptLedger(root).scan(charter.id);
    if (scan.unreadable || scan.records.size() > 2)
        return std::nullopt;
    Json tuning, held;
    if (!read_stages(root, charter, scan, tuning, held))
        return std::nullopt;
    const bool executing = session.phase() == ResearchPhase::Execute;
    if (!consistent_stages(tuning, held, executing))
        return std::nullopt;
    try {
        if (!held.empty() && held.at("runs").at(0).at("threshold") != tuning.at("selected"))
            return std::nullopt;
        return empirical_review(tuning, held, executing);
    } catch (const Json::exception&) {
        return std::nullopt;
    }
}
} // namespace agent::plugins::research
