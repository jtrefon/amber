#include "plugins/research/research_evidence.h"
#include "test_util.h"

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

void expect_invalid(EvidenceRecord record) {
    const DomainResult result = validate_evidence(record);
    ASSERT_TRUE(result.status == DomainStatus::Invalid);
    ASSERT_FALSE(result.reason.empty());
}

} // namespace

TEST(research_evidence_accepts_a_source_and_a_measurement) {
    ASSERT_TRUE(validate_evidence(valid_source()).ok());
    EvidenceRecord measured = valid_source();
    measured.id = "ev-measure-1";
    measured.kind = EvidenceKind::Measurement;
    measured.leg_id = "leg-baseline";
    measured.attempt_id = "attempt-1";
    ASSERT_TRUE(validate_evidence(measured).ok());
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
