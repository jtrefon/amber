#include "plugins/research/research_evidence.h"
#include "plugins/research/research_ledger.h"
#include "plugins/research/research_store.h"
#include "test_util.h"

#include "agent/sha256.h"

#include <nlohmann/json.hpp>

#include <sys/stat.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace agent::plugins::research;

namespace {

EvidenceRecord valid_source() {
    EvidenceRecord record;
    record.id = "ev-source-1";
    record.kind = EvidenceKind::Source;
    record.research_id = "res-cache-prefill";
    record.charter_revision = 1;
    record.content_sha256 = std::string(64, 'a');
    record.provenance = "notes/source.md";
    record.locator = "line 4";
    record.excerpt = "The measured prefix was cached.";
    return record;
}

void expect_invalid(const EvidenceRecord& record) {
    const DomainResult result = validate_evidence(record);
    ASSERT_TRUE(result.status == DomainStatus::Invalid);
    ASSERT_FALSE(result.reason.empty());
}

EmpiricalRecord valid_empirical() {
    EmpiricalRecord empirical;
    empirical.evaluator_id = "eval-holdout";
    empirical.baseline_revision = "abc123";
    empirical.candidate_revision = "def456";
    empirical.config_digest = std::string(64, 'b');
    empirical.dataset_split = "holdout";
    empirical.dataset_fingerprint = std::string(64, 'c');
    empirical.seed = "17";
    empirical.environment = "fixture";
    return empirical;
}

} // namespace

TEST(research_evidence_accepts_a_source_and_a_measurement) {
    ASSERT_TRUE(validate_evidence(valid_source()).ok());
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-1";
    measured.kind = EvidenceKind::Measurement;
    measured.leg_id = "leg-baseline";
    measured.attempt_id = "attempt-1";
    measured.empirical = valid_empirical();
    measured.empirical->wall_seconds = 0;
    ASSERT_TRUE(validate_evidence(measured).ok());
    ASSERT_TRUE(measured.empirical->wall_seconds.has_value());
    ASSERT_TRUE(*measured.empirical->wall_seconds == 0);

    EvidenceRecord claimed = valid_source();
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.stance = ClaimStance::Qualify;
    claim.statement = "The prefix was cached for this fixture.";
    claimed.claims.push_back(claim);
    EvidenceClaim other = claim;
    other.id = "claim-2";
    other.stance = ClaimStance::Support;
    other.statement = "A second reading does not replace the first.";
    claimed.claims.push_back(other);
    ASSERT_TRUE(validate_evidence(claimed).ok());
}

TEST(research_evidence_rejects_escape_credentials_and_a_short_digest) {
    EvidenceRecord escaped = valid_source();
    escaped.provenance = "../secrets/key";
    expect_invalid(escaped);

    EvidenceRecord absolute = valid_source();
    absolute.provenance = "/etc/passwd";
    expect_invalid(absolute);

    EvidenceRecord secret = valid_source();
    secret.excerpt = "token sk-live-secret";
    expect_invalid(secret);

    EvidenceRecord digest = valid_source();
    digest.content_sha256 = "abcd";
    expect_invalid(digest);
}

TEST(research_evidence_rejects_malformed_identity) {
    EvidenceRecord bad_id = valid_source();
    bad_id.id = "Not Canonical";
    expect_invalid(bad_id);

    EvidenceRecord bad_research = valid_source();
    bad_research.research_id = "res/cache";
    expect_invalid(bad_research);

    EvidenceRecord revision = valid_source();
    revision.charter_revision = 0;
    expect_invalid(revision);

    EvidenceRecord leg = valid_source();
    leg.leg_id = "Leg";
    expect_invalid(leg);

    EvidenceRecord attempt = valid_source();
    attempt.attempt_id = "attempt/1";
    expect_invalid(attempt);
}

TEST(research_evidence_rejects_a_blank_or_oversized_body) {
    EvidenceRecord upper = valid_source();
    upper.content_sha256 = std::string(64, 'A');
    expect_invalid(upper);

    EvidenceRecord junk = valid_source();
    junk.content_sha256 = std::string(64, 'g');
    expect_invalid(junk);

    EvidenceRecord blank_excerpt = valid_source();
    blank_excerpt.excerpt = "   ";
    expect_invalid(blank_excerpt);

    EvidenceRecord blank_locator = valid_source();
    blank_locator.locator.clear();
    expect_invalid(blank_locator);

    EvidenceRecord huge = valid_source();
    huge.excerpt = std::string(kMaxExcerptBytes + 1, 'x');
    expect_invalid(huge);

    EvidenceRecord quality = valid_source();
    quality.quality = std::string(kMaxObservedBytes + 1, 'q');
    expect_invalid(quality);

    EvidenceRecord observed = valid_source();
    observed.observed_at = std::string(kMaxObservedBytes + 1, 't');
    expect_invalid(observed);
    EvidenceRecord retrieved = valid_source();
    retrieved.retrieved_at = "Bearer token";
    expect_invalid(retrieved);
}

TEST(research_evidence_rejects_a_path_or_secret_outside_the_excerpt) {
    EvidenceRecord secret_path = valid_source();
    secret_path.provenance = "notes/sk-token.txt";
    expect_invalid(secret_path);

    EvidenceRecord scheme = valid_source();
    scheme.provenance = "https://example.test/a";
    expect_invalid(scheme);

    EvidenceRecord empty_path = valid_source();
    empty_path.provenance.clear();
    expect_invalid(empty_path);

    EvidenceRecord dotted = valid_source();
    dotted.provenance = "notes/../source.md";
    expect_invalid(dotted);

    EvidenceRecord slash_pair = valid_source();
    slash_pair.provenance = "notes//source.md";
    expect_invalid(slash_pair);

    EvidenceRecord windows = valid_source();
    windows.provenance = "notes\\source.md";
    expect_invalid(windows);

    EvidenceRecord long_path = valid_source();
    long_path.provenance = std::string(kMaxProvenanceBytes + 1, 'p');
    expect_invalid(long_path);

    EvidenceRecord dot = valid_source();
    dot.provenance = "notes/./source.md";
    expect_invalid(dot);

    EvidenceRecord publisher = valid_source();
    publisher.publisher = "Bearer secret";
    expect_invalid(publisher);

    EvidenceRecord key = valid_source();
    key.uncertainty = "api_key=hidden";
    expect_invalid(key);
}

TEST(research_evidence_keeps_an_unreported_counter_unset) {
    const EmpiricalRecord empirical = valid_empirical();
    ASSERT_FALSE(empirical.wall_seconds.has_value());
    ASSERT_FALSE(empirical.token_count.has_value());
}

TEST(research_evidence_rejects_a_measurement_without_its_protocol) {
    EvidenceRecord measured = valid_source();
    measured.kind = EvidenceKind::Measurement;
    expect_invalid(measured);

    EvidenceRecord blank_claim = valid_source();
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.stance = ClaimStance::Contradict;
    claim.statement = "   ";
    blank_claim.claims.push_back(claim);
    expect_invalid(blank_claim);
}

TEST(research_evidence_rejects_a_source_measurement_or_duplicate_claim) {
    EvidenceRecord sourced = valid_source();
    sourced.empirical = valid_empirical();
    expect_invalid(sourced);

    EvidenceRecord duplicate = valid_source();
    EvidenceClaim first;
    first.id = "claim-1";
    first.statement = "one reading";
    EvidenceClaim second = first;
    second.stance = ClaimStance::Support;
    duplicate.claims.push_back(first);
    duplicate.claims.push_back(second);
    expect_invalid(duplicate);

    EvidenceRecord bad_evaluator = valid_source();
    bad_evaluator.kind = EvidenceKind::Measurement;
    bad_evaluator.empirical = valid_empirical();
    bad_evaluator.empirical->evaluator_id = "Eval";
    expect_invalid(bad_evaluator);

    EvidenceRecord bad_digest = valid_source();
    bad_digest.kind = EvidenceKind::Measurement;
    bad_digest.empirical = valid_empirical();
    bad_digest.empirical->dataset_fingerprint = "abcd";
    expect_invalid(bad_digest);

    EvidenceRecord blank_seed = valid_source();
    blank_seed.kind = EvidenceKind::Measurement;
    blank_seed.empirical = valid_empirical();
    blank_seed.empirical->seed.clear();
    expect_invalid(blank_seed);

    EvidenceRecord crowded = valid_source();
    for (std::size_t i = 0; i < kMaxClaims + 1; ++i) {
        EvidenceClaim extra;
        extra.id = "claim-" + std::to_string(i);
        extra.statement = "kept";
        crowded.claims.push_back(extra);
    }
    expect_invalid(crowded);
}

TEST(research_evidence_rejects_each_broken_protocol_field) {
    EvidenceRecord config = valid_source();
    config.kind = EvidenceKind::Measurement;
    config.empirical = valid_empirical();
    config.empirical->config_digest = "abcd";
    expect_invalid(config);

    EvidenceRecord baseline = config;
    baseline.empirical = valid_empirical();
    baseline.empirical->baseline_revision.clear();
    expect_invalid(baseline);

    EvidenceRecord candidate = config;
    candidate.empirical = valid_empirical();
    candidate.empirical->candidate_revision = " ";
    expect_invalid(candidate);

    EvidenceRecord split = config;
    split.empirical = valid_empirical();
    split.empirical->dataset_split.clear();
    expect_invalid(split);

    EvidenceRecord environment = config;
    environment.empirical = valid_empirical();
    environment.empirical->environment.clear();
    expect_invalid(environment);

    EvidenceRecord claim = valid_source();
    EvidenceClaim broken;
    broken.id = "Claim";
    broken.statement = "kept";
    claim.claims.push_back(broken);
    expect_invalid(claim);

    EvidenceRecord author = valid_source();
    author.author = "sk-author";
    expect_invalid(author);
}

TEST(research_evidence_refuses_a_second_write_of_the_same_id) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    ASSERT_TRUE(ledger.put(record).ok());
    record.excerpt = "replaced";
    const DomainResult second = ledger.put(record);
    ASSERT_TRUE(second.status == DomainStatus::Refused);
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).ok());
    ASSERT_TRUE(loaded.excerpt == "The measured prefix was cached.");
    fs::remove_all(root);
}

TEST(research_evidence_roundtrips_a_measurement_without_inventing_zero) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-round";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-1";
    measured.kind = EvidenceKind::Measurement;
    measured.empirical = valid_empirical();
    measured.empirical->wall_seconds = 0;
    measured.source_independent = false;
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.stance = ClaimStance::Contradict;
    claim.statement = "The holdout did not move.";
    measured.claims.push_back(claim);
    EvidenceClaim qualified = claim;
    qualified.id = "claim-2";
    qualified.stance = ClaimStance::Qualify;
    qualified.statement = "The seed was reported.";
    measured.claims.push_back(qualified);
    ASSERT_TRUE(ledger.put(measured).ok());

    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(measured.research_id, measured.id, loaded).ok());
    ASSERT_TRUE(loaded.kind == EvidenceKind::Measurement);
    ASSERT_TRUE(loaded.empirical.has_value());
    ASSERT_TRUE(loaded.empirical->wall_seconds.has_value());
    ASSERT_TRUE(*loaded.empirical->wall_seconds == 0);
    ASSERT_FALSE(loaded.empirical->token_count.has_value());
    ASSERT_FALSE(loaded.source_independent);
    fs::remove_all(root);
}

TEST(research_evidence_roundtrips_claim_stances) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-stances";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-1";
    measured.kind = EvidenceKind::Measurement;
    measured.empirical = valid_empirical();
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.stance = ClaimStance::Contradict;
    claim.statement = "The holdout did not move.";
    measured.claims.push_back(claim);
    EvidenceClaim qualified = claim;
    qualified.id = "claim-2";
    qualified.stance = ClaimStance::Qualify;
    qualified.statement = "The seed was reported.";
    measured.claims.push_back(qualified);
    ASSERT_TRUE(ledger.put(measured).ok());
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(measured.research_id, measured.id, loaded).ok());
    ASSERT_TRUE(loaded.claims.size() == 2);
    ASSERT_TRUE(loaded.claims[0].stance == ClaimStance::Contradict);
    ASSERT_TRUE(loaded.claims[1].stance == ClaimStance::Qualify);
    fs::remove_all(root);
}

TEST(research_evidence_rejects_a_blank_record_and_a_tampered_file) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-tamper";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    ASSERT_TRUE(ledger.put(record).ok());

    EvidenceRecord blank = valid_source();
    blank.id = "ev-blank";
    blank.excerpt.clear();
    ASSERT_TRUE(ledger.put(blank).status == DomainStatus::Invalid);
    ASSERT_FALSE(fs::exists(root / blank.research_id / "ev-blank.json"));

    const fs::path file = root / record.research_id / (record.id + ".json");
    std::ifstream in(file, std::ios::binary);
    std::string bytes(std::istreambuf_iterator<char>(in), {});
    in.close();
    const auto pos = bytes.find("cached");
    ASSERT_TRUE(pos != std::string::npos);
    bytes[pos] = 'C';
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << bytes;
    out.close();
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    const fs::path junk = root / record.research_id / "ev-junk.json";
    std::ofstream(junk) << "{";
    EvidenceRecord junked;
    ASSERT_TRUE(ledger.get(record.research_id, "ev-junk", junked).status == DomainStatus::Invalid);

    EvidenceRecord missing;
    ASSERT_TRUE(ledger.get(record.research_id, "ev-missing", missing).status ==
                DomainStatus::Invalid);
    fs::remove_all(root);
}

TEST(research_evidence_rejects_a_stored_file_that_breaks_its_contract) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-contract";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    ASSERT_TRUE(ledger.put(record).ok());
    const fs::path file = root / record.research_id / (record.id + ".json");
    std::ifstream in(file, std::ios::binary);
    const std::string original(std::istreambuf_iterator<char>(in), {});
    in.close();

    auto write = [&](const std::string& bytes) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << bytes;
    };
    std::string schema = original;
    const auto at = schema.find("\"schema\":1");
    ASSERT_TRUE(at != std::string::npos);
    schema.replace(at, 10, "\"schema\":2");
    write(schema);
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    nlohmann::json body = nlohmann::json::parse(original);
    body["payload"]["id"] = "ev-other-1";
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    write(body.dump());
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    body = nlohmann::json::parse(original);
    body["payload"]["excerpt"] = " ";
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    write(body.dump());
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    body = nlohmann::json::parse(original);
    body["payload"]["kind"] = "other";
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    write(body.dump());
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    body = nlohmann::json::parse(original);
    body["payload"]["research_id"] = "res-other";
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    write(body.dump());
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);
    fs::remove_all(root);
}

TEST(research_evidence_rejects_an_unknown_stance_and_a_bad_lookup) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-stance";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    ASSERT_TRUE(ledger.put(record).ok());
    const fs::path file = root / record.research_id / (record.id + ".json");
    std::ifstream in(file, std::ios::binary);
    nlohmann::json body =
        nlohmann::json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    in.close();
    body["payload"]["claims"] =
        nlohmann::json::array({{{"id", "claim-1"}, {"stance", "maybe"}, {"statement", "kept"}}});
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << body.dump();
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.get("Nope", record.id, loaded).status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.get(record.research_id, "Nope", loaded).status == DomainStatus::Invalid);
    ASSERT_TRUE(ledger.get(record.research_id, "ev-missing", loaded).status ==
                DomainStatus::Invalid);

    body["checksum"] = std::string(64, '0');
    std::ofstream(file, std::ios::binary | std::ios::trunc) << body.dump();
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);

    fs::remove_all(root);
    fs::create_directories(root);
    std::ofstream(root / record.research_id) << "not a directory";
    ASSERT_TRUE(ledger.put(record).status == DomainStatus::Refused);
    fs::remove_all(root);
}

TEST(research_evidence_finds_a_record_by_leg_and_topic) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-find";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord cached = valid_source();
    cached.leg_id = "leg-baseline";
    EvidenceRecord other = valid_source();
    other.id = "ev-source-2";
    other.leg_id = "leg-other";
    other.excerpt = "A different observation.";
    ASSERT_TRUE(ledger.put(cached).ok());
    ASSERT_TRUE(ledger.put(other).ok());
    const std::vector<EvidenceRecord> found =
        ledger.find(cached.research_id, "leg-baseline", "cached");
    ASSERT_TRUE(found.size() == 1);
    ASSERT_TRUE(found[0].id == cached.id);
    const std::vector<EvidenceRecord> all = ledger.find(cached.research_id, "", "");
    ASSERT_TRUE(all.size() == 2);
    ASSERT_TRUE(ledger.find("Nope", "", "").empty());
    ASSERT_TRUE(ledger.find("res-absent", "", "").empty());
    fs::create_directories(root / "res-empty");
    ASSERT_TRUE(ledger.find("res-empty", "", "").empty());
    fs::remove_all(root);
}

TEST(research_evidence_find_skips_non_records) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-find-skip";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord cached = valid_source();
    cached.leg_id = "leg-baseline";
    EvidenceRecord other = valid_source();
    other.id = "ev-source-2";
    ASSERT_TRUE(ledger.put(cached).ok());
    ASSERT_TRUE(ledger.put(other).ok());
    other.claims.push_back(EvidenceClaim{"claim-9", ClaimStance::Support, "unique-token"});
    ASSERT_TRUE(ledger.put(other).status == DomainStatus::Refused);
    EvidenceRecord claimed = other;
    claimed.id = "ev-source-3";
    ASSERT_TRUE(ledger.put(claimed).ok());
    const std::vector<EvidenceRecord> by_claim =
        ledger.find(cached.research_id, "", "unique-token");
    ASSERT_TRUE(by_claim.size() == 1);
    ASSERT_TRUE(by_claim[0].id == claimed.id);
    std::ofstream(root / cached.research_id / "note.txt") << "cached";
    std::ofstream(root / cached.research_id / "broken.json") << "{";
    std::error_code ec;
    fs::create_symlink(cached.id + ".json", root / cached.research_id / "ev-link.json", ec);
    const std::vector<EvidenceRecord> still = ledger.find(cached.research_id, "", "");
    ASSERT_TRUE(still.size() == 3);
    fs::remove_all(root);
}

TEST(research_evidence_finds_a_record_by_its_source) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-source";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord notes = valid_source();
    EvidenceRecord other = valid_source();
    other.id = "ev-source-2";
    other.provenance = "notes/other.md";
    other.content_sha256 = std::string(64, 'b');
    ASSERT_TRUE(ledger.put(notes).ok());
    ASSERT_TRUE(ledger.put(other).ok());
    const std::vector<EvidenceRecord> found =
        ledger.find(notes.research_id, "", "", notes.provenance);
    ASSERT_TRUE(found.size() == 1);
    ASSERT_TRUE(found[0].id == notes.id);
    fs::remove_all(root);
}

TEST(research_evidence_find_stops_at_the_result_cap) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-cap";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    const EvidenceRecord sample = valid_source();
    for (std::size_t i = 0; i < kMaxFind + 1; ++i) {
        EvidenceRecord record = sample;
        record.id = "item-" + std::to_string(i);
        ASSERT_TRUE(ledger.put(record).ok());
    }
    ASSERT_TRUE(ledger.find(sample.research_id, "", "").size() == kMaxFind);
    fs::remove_all(root);
}

TEST(research_evidence_bibliography_cites_a_record_without_its_excerpt) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-bib";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    record.excerpt = "SECRET-EXCERPT-BODY";
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.stance = ClaimStance::Support;
    claim.statement = "The prefix was cached.";
    record.claims.push_back(claim);
    const std::string empty = ledger.bibliography(record.research_id);
    ASSERT_TRUE(empty == "# Evidence\n\n");
    ASSERT_TRUE(ledger.put(record).ok());
    const std::string page = ledger.bibliography(record.research_id);
    ASSERT_TRUE(page.find(record.id) != std::string::npos);
    ASSERT_TRUE(page.find(record.provenance) != std::string::npos);
    ASSERT_TRUE(page.find(claim.statement) != std::string::npos);
    ASSERT_TRUE(page.find("SECRET-EXCERPT-BODY") == std::string::npos);
    fs::remove_all(root);
}

TEST(research_evidence_bibliography_orders_copies_and_omits_an_unreported_counter) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-bib-order";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord later = valid_source();
    later.id = "ev-b";
    EvidenceRecord earlier = later;
    earlier.id = "ev-a";
    ASSERT_TRUE(ledger.put(later).ok());
    ASSERT_TRUE(ledger.put(earlier).ok());
    const std::string page = ledger.bibliography(later.research_id);
    const auto a = page.find("## ev-a");
    const auto b = page.find("## ev-b");
    ASSERT_TRUE(a != std::string::npos);
    ASSERT_TRUE(b != std::string::npos);
    ASSERT_TRUE(a < b);
    ASSERT_TRUE(page.find("copy of: ev-a") != std::string::npos);
    fs::remove_all(root);
}

TEST(research_evidence_bibliography_separates_a_distinct_copy) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-bib-copy";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord earlier = valid_source();
    earlier.id = "ev-a";
    EvidenceRecord relocated = earlier;
    relocated.id = "ev-c";
    relocated.provenance = "notes/elsewhere.md";
    EvidenceRecord different = earlier;
    different.id = "ev-d";
    different.content_sha256 = std::string(64, 'c');
    ASSERT_TRUE(ledger.put(earlier).ok());
    ASSERT_TRUE(ledger.put(relocated).ok());
    ASSERT_TRUE(ledger.put(different).ok());
    const std::string page = ledger.bibliography(earlier.research_id);
    ASSERT_TRUE(page.find("## ev-c") != std::string::npos);
    ASSERT_TRUE(page.find("## ev-d") != std::string::npos);
    ASSERT_TRUE(page.find("copy of:") == std::string::npos);
    fs::remove_all(root);
}

TEST(research_evidence_bibliography_omits_an_unreported_counter) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-bib-omit";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-1";
    measured.kind = EvidenceKind::Measurement;
    measured.empirical = valid_empirical();
    measured.excerpt = "MEASURED-BODY";
    ASSERT_TRUE(ledger.put(measured).ok());
    const std::string page = ledger.bibliography(measured.research_id);
    ASSERT_TRUE(page.find("wall seconds") == std::string::npos);
    ASSERT_TRUE(page.find("MEASURED-BODY") == std::string::npos);
    ASSERT_TRUE(page.find("eval-holdout") != std::string::npos);
    fs::remove_all(root);
}

TEST(research_evidence_bibliography_records_a_reported_zero) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-bib-zero";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-9";
    measured.kind = EvidenceKind::Measurement;
    measured.provenance = "notes/measured.md";
    measured.content_sha256 = std::string(64, 'd');
    measured.source_independent = false;
    measured.empirical = valid_empirical();
    measured.empirical->wall_seconds = 0;
    EvidenceClaim claim;
    claim.id = "claim-1";
    claim.statement = "kept\r\n# next";
    measured.claims.push_back(claim);
    ASSERT_TRUE(ledger.put(measured).ok());
    const std::string page = ledger.bibliography(measured.research_id);
    ASSERT_TRUE(page.find("wall seconds: 0") != std::string::npos);
    ASSERT_TRUE(page.find("independent: no") != std::string::npos);
    ASSERT_TRUE(page.find("\n# next") == std::string::npos);
    ASSERT_TRUE(page.find("kept    next") != std::string::npos);
    fs::remove_all(root);
}

TEST(research_evidence_survives_a_new_ledger_and_stays_in_its_root) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-restart";
    const fs::path other_root = fs::temp_directory_path() / "amber-evidence-ledger-other";
    fs::remove_all(root);
    fs::remove_all(other_root);
    EvidenceRecord record = valid_source();
    record.excerpt = "the first reading stands";
    {
        EvidenceLedger ledger(root);
        ASSERT_TRUE(ledger.put(record).ok());
    }
    EvidenceRecord loaded;
    EvidenceLedger restarted(root);
    ASSERT_TRUE(restarted.get(record.research_id, record.id, loaded).ok());
    ASSERT_TRUE(loaded.excerpt == record.excerpt);
    EvidenceLedger other(other_root);
    ASSERT_TRUE(other.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);
    EvidenceRecord negative = record;
    negative.id = "ev-source-2";
    negative.excerpt = "the reading did not hold";
    EvidenceClaim claim;
    claim.id = "claim-2";
    claim.stance = ClaimStance::Contradict;
    claim.statement = "The second reading contradicts the first.";
    negative.claims.push_back(claim);
    ASSERT_TRUE(restarted.put(negative).ok());
    EvidenceRecord first;
    ASSERT_TRUE(restarted.get(record.research_id, record.id, first).ok());
    ASSERT_TRUE(first.excerpt == "the first reading stands");
    ASSERT_TRUE(first.claims.empty());
    fs::remove_all(root);
    fs::remove_all(other_root);
}

TEST(research_evidence_files_are_owner_private) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-mode";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    ASSERT_TRUE(ledger.put(record).ok());
    const fs::path file = root / record.research_id / (record.id + ".json");
    struct stat file_info;
    ASSERT_TRUE(::stat(file.c_str(), &file_info) == 0);
    ASSERT_TRUE((file_info.st_mode & 0777) == 0600);
    struct stat dir_info;
    ASSERT_TRUE(::stat((root / record.research_id).c_str(), &dir_info) == 0);
    ASSERT_TRUE((dir_info.st_mode & 0777) == 0700);
    fs::remove_all(root);
}

TEST(research_evidence_keeps_an_unavailable_source) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-access";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    record.access = EvidenceAccess::Unavailable;
    record.excerpt = "the source could not be read";
    ASSERT_TRUE(ledger.put(record).ok());
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).ok());
    ASSERT_TRUE(loaded.access == EvidenceAccess::Unavailable);
    const std::string page = ledger.bibliography(record.research_id);
    ASSERT_TRUE(page.find("access: unavailable") != std::string::npos);
    ASSERT_TRUE(page.find(record.excerpt) == std::string::npos);
    const fs::path file = root / record.research_id / (record.id + ".json");
    std::ifstream in(file, std::ios::binary);
    nlohmann::json body =
        nlohmann::json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    in.close();
    body["payload"]["access"] = "gone";
    body["checksum"] = agent::sha256_hex(body["payload"].dump());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << body.dump();
    ASSERT_TRUE(ledger.get(record.research_id, record.id, loaded).status == DomainStatus::Invalid);
    fs::remove_all(root);
}

ResearchCharter evidence_charter() {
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

TEST(research_evidence_stays_beside_the_session_snapshot) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-beside-snapshot";
    fs::remove_all(root);
    fs::create_directories(root);
    const ResearchCharter charter = evidence_charter();
    const std::optional<ResearchSession> session = ResearchSession::create(charter);
    ASSERT_TRUE(session.has_value());
    ResearchStore store(root);
    ASSERT_TRUE(store.save(*session).ok());
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    record.research_id = charter.id;
    record.charter_revision = charter.revision;
    ASSERT_TRUE(ledger.put(record).ok());
    ASSERT_TRUE(fs::is_regular_file(root / charter.id / kSnapshotName));
    ASSERT_TRUE(fs::is_regular_file(root / charter.id / (record.id + ".json")));
    fs::remove_all(root);
}

TEST(research_evidence_reloads_beside_the_session_snapshot) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-reload-snapshot";
    fs::remove_all(root);
    fs::create_directories(root);
    const ResearchCharter charter = evidence_charter();
    const std::optional<ResearchSession> session = ResearchSession::create(charter);
    ASSERT_TRUE(session.has_value());
    ResearchStore store(root);
    ASSERT_TRUE(store.save(*session).ok());
    ResearchStore restarted_store(root);
    const StoredResearch loaded = restarted_store.load(charter.id);
    ASSERT_TRUE(loaded.result.ok());
    ASSERT_TRUE(loaded.session.has_value());
    ASSERT_TRUE(loaded.session->charter().id == charter.id);
    ASSERT_TRUE(loaded.session->charter().revision == charter.revision);
    fs::remove_all(root);
}

TEST(research_evidence_finds_a_record_beside_the_snapshot) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-find-snapshot";
    fs::remove_all(root);
    fs::create_directories(root);
    const ResearchCharter charter = evidence_charter();
    const std::optional<ResearchSession> session = ResearchSession::create(charter);
    ASSERT_TRUE(session.has_value());
    ResearchStore store(root);
    ASSERT_TRUE(store.save(*session).ok());
    EvidenceLedger ledger(root);
    EvidenceRecord record = valid_source();
    record.research_id = charter.id;
    record.charter_revision = charter.revision;
    ASSERT_TRUE(ledger.put(record).ok());
    std::ofstream(root / charter.id / "notes.txt") << "skip";
    fs::create_directory(root / charter.id / "nested");
    EvidenceRecord got;
    ASSERT_TRUE(ledger.get(record.research_id, record.id, got).ok());
    ASSERT_TRUE(got.charter_revision == charter.revision);
    const std::vector<EvidenceRecord> found = ledger.find(charter.id, "", "");
    ASSERT_TRUE(found.size() == 1);
    ASSERT_TRUE(found[0].id == record.id);
    fs::remove_all(root);
}

TEST(research_evidence_keeps_a_stale_revision_out_of_the_active_view) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-stale";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord current = valid_source();
    current.charter_revision = 2;
    EvidenceRecord stale = valid_source();
    stale.id = "ev-source-stale";
    stale.charter_revision = 1;
    stale.content_sha256 = std::string(64, 'b');
    ASSERT_TRUE(ledger.put(stale).ok());
    ASSERT_TRUE(ledger.put(current).ok());

    const std::vector<EvidenceRecord> active =
        ledger.find(current.research_id, "", "", "", current.charter_revision);
    ASSERT_TRUE(active.size() == 1);
    ASSERT_TRUE(active[0].id == current.id);

    const std::vector<EvidenceRecord> prior =
        ledger.find(current.research_id, "", "", "", stale.charter_revision);
    ASSERT_TRUE(prior.size() == 1);
    ASSERT_TRUE(prior[0].id == stale.id);
    fs::remove_all(root);
}

TEST(research_evidence_keeps_a_stale_revision_readable) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "amber-evidence-ledger-stale-read";
    fs::remove_all(root);
    EvidenceLedger ledger(root);
    EvidenceRecord current = valid_source();
    current.charter_revision = 2;
    EvidenceRecord stale = valid_source();
    stale.id = "ev-source-stale";
    stale.charter_revision = 1;
    stale.content_sha256 = std::string(64, 'b');
    ASSERT_TRUE(ledger.put(stale).ok());
    ASSERT_TRUE(ledger.put(current).ok());
    const std::vector<EvidenceRecord> retained = ledger.find(current.research_id, "", "");
    ASSERT_TRUE(retained.size() == 2);
    EvidenceRecord loaded;
    ASSERT_TRUE(ledger.get(stale.research_id, stale.id, loaded).ok());
    ASSERT_TRUE(loaded.charter_revision == 1);
    const std::string page = ledger.bibliography(current.research_id);
    ASSERT_TRUE(page.find(stale.id) != std::string::npos);
    ASSERT_TRUE(page.find(current.id) != std::string::npos);
    fs::remove_all(root);
}
