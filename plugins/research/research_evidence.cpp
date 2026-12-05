#include "plugins/research/research_evidence.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace agent::plugins::research {
namespace {

bool lower_hex(unsigned char c) {
    return std::isxdigit(c) != 0 && std::isupper(c) == 0;
}

bool sha256_hex(std::string_view value) {
    if (value.size() != 64)
        return false;
    return std::all_of(value.begin(), value.end(), lower_hex);
}

bool credential_marker(std::string_view text) {
    return text.find("sk-") != std::string_view::npos ||
           text.find("api_key") != std::string_view::npos ||
           text.find("Bearer ") != std::string_view::npos;
}

bool relative_provenance(std::string_view path) {
    if (path.empty() || path.size() > kMaxProvenanceBytes)
        return false;
    if (path.front() == '/' || path.find('\\') != std::string_view::npos)
        return false;
    if (path.find("://") != std::string_view::npos)
        return false;
    std::size_t start = 0;
    for (;;) {
        const auto slash = path.find('/', start);
        const auto end = slash == std::string_view::npos ? path.size() : slash;
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        if (slash == std::string_view::npos)
            return true;
        start = slash + 1;
    }
}

DomainResult check_identity(const EvidenceRecord& record) {
    if (!validate_research_id(record.id).ok())
        return DomainResult::invalid("evidence id is not canonical");
    if (!validate_research_id(record.research_id).ok())
        return DomainResult::invalid("research id is not canonical");
    if (record.charter_revision == 0)
        return DomainResult::invalid("charter revision must be at least 1");
    const bool leg_named = !record.leg_id.empty();
    const DomainResult leg = validate_research_id(record.leg_id);
    if (leg_named && !leg.ok())
        return DomainResult::invalid("leg id is not canonical");
    const bool attempt_named = !record.attempt_id.empty();
    const DomainResult attempt = validate_research_id(record.attempt_id);
    if (attempt_named && !attempt.ok())
        return DomainResult::invalid("attempt id is not canonical");
    return DomainResult::accepted();
}

DomainResult bounded_field(std::string_view text, std::size_t cap, std::string_view label,
                           bool required) {
    if (required && text.find_first_not_of(" \t\r\n") == std::string_view::npos)
        return DomainResult::invalid(std::string(label) + " is empty");
    if (text.size() > cap)
        return DomainResult::invalid(std::string(label) + " exceeds its byte cap");
    if (credential_marker(text))
        return DomainResult::invalid(std::string(label) + " contains a credential");
    return DomainResult::accepted();
}

DomainResult check_text(const EvidenceRecord& record) {
    if (DomainResult locator = bounded_field(record.locator, kMaxLocatorBytes, "locator", true);
        !locator.ok())
        return locator;
    if (DomainResult excerpt = bounded_field(record.excerpt, kMaxExcerptBytes, "excerpt", true);
        !excerpt.ok())
        return excerpt;
    if (DomainResult publisher =
            bounded_field(record.publisher, kMaxObservedBytes, "publisher", false);
        !publisher.ok())
        return publisher;
    if (DomainResult author = bounded_field(record.author, kMaxObservedBytes, "author", false);
        !author.ok())
        return author;
    if (DomainResult observed =
            bounded_field(record.observed_at, kMaxObservedBytes, "observed time", false);
        !observed.ok())
        return observed;
    DomainResult retrieved =
        bounded_field(record.retrieved_at, kMaxObservedBytes, "retrieval time", false);
    if (!retrieved.ok())
        return retrieved;
    DomainResult quality = bounded_field(record.quality, kMaxObservedBytes, "quality", false);
    if (!quality.ok())
        return quality;
    return bounded_field(record.uncertainty, kMaxObservedBytes, "uncertainty", false);
}

DomainResult check_claims(const std::vector<EvidenceClaim>& claims) {
    if (claims.size() > kMaxClaims)
        return DomainResult::invalid("evidence has too many claims");
    std::size_t i = 0;
    while (i < claims.size()) {
        const DomainResult id = validate_research_id(claims[i].id);
        if (!id.ok())
            return DomainResult::invalid("claim id is not canonical");
        if (DomainResult statement =
                bounded_field(claims[i].statement, kMaxExcerptBytes, "claim", true);
            !statement.ok())
            return statement;
        std::size_t earlier = 0;
        while (earlier < i) {
            if (claims[earlier].id == claims[i].id)
                return DomainResult::invalid("claim id is duplicated");
            ++earlier;
        }
        ++i;
    }
    return DomainResult::accepted();
}

DomainResult empirical_text(const EmpiricalRecord& empirical) {
    if (DomainResult baseline = bounded_field(empirical.baseline_revision, kMaxObservedBytes,
                                              "baseline revision", true);
        !baseline.ok())
        return baseline;
    if (DomainResult candidate = bounded_field(empirical.candidate_revision, kMaxObservedBytes,
                                               "candidate revision", true);
        !candidate.ok())
        return candidate;
    if (DomainResult split =
            bounded_field(empirical.dataset_split, kMaxObservedBytes, "dataset split", true);
        !split.ok())
        return split;
    if (DomainResult seed = bounded_field(empirical.seed, kMaxObservedBytes, "seed", true);
        !seed.ok())
        return seed;
    return bounded_field(empirical.environment, kMaxObservedBytes, "environment", true);
}

DomainResult check_empirical(const EvidenceRecord& record) {
    if (record.kind == EvidenceKind::Source) {
        if (record.empirical.has_value())
            return DomainResult::invalid("a source record has no measurement");
        return DomainResult::accepted();
    }
    if (!record.empirical.has_value())
        return DomainResult::invalid("a measurement record has no protocol");
    const EmpiricalRecord& empirical = *record.empirical;
    if (!validate_research_id(empirical.evaluator_id).ok())
        return DomainResult::invalid("evaluator id is not canonical");
    if (DomainResult text = empirical_text(empirical); !text.ok())
        return text;
    if (!sha256_hex(empirical.config_digest) || !sha256_hex(empirical.dataset_fingerprint))
        return DomainResult::invalid("empirical digest must be 64 lowercase hex characters");
    return DomainResult::accepted();
}

} // namespace

DomainResult validate_evidence(const EvidenceRecord& record) {
    if (DomainResult id = check_identity(record); !id.ok())
        return id;
    if (!sha256_hex(record.content_sha256))
        return DomainResult::invalid("content digest must be 64 lowercase hex characters");
    if (!relative_provenance(record.provenance) || credential_marker(record.provenance))
        return DomainResult::invalid("provenance must be a relative path with no credential");
    if (DomainResult text = check_text(record); !text.ok())
        return text;
    if (DomainResult claims = check_claims(record.claims); !claims.ok())
        return claims;
    return check_empirical(record);
}

} // namespace agent::plugins::research
