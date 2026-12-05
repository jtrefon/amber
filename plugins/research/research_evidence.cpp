#include "plugins/research/research_evidence.h"

#include <cctype>
#include <string>
#include <string_view>

namespace agent::plugins::research {
namespace {

bool sha256_hex(std::string_view value) {
    if (value.size() != 64)
        return false;
    for (unsigned char c : value) {
        if (std::isxdigit(c) == 0 || std::isupper(c) != 0)
            return false;
    }
    return true;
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
    if (!record.leg_id.empty() && !validate_research_id(record.leg_id).ok())
        return DomainResult::invalid("leg id is not canonical");
    if (!record.attempt_id.empty() && !validate_research_id(record.attempt_id).ok())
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

} // namespace

DomainResult validate_evidence(const EvidenceRecord& record) {
    if (DomainResult id = check_identity(record); !id.ok())
        return id;
    if (!sha256_hex(record.content_sha256))
        return DomainResult::invalid("content digest must be 64 lowercase hex characters");
    if (!relative_provenance(record.provenance) || credential_marker(record.provenance))
        return DomainResult::invalid("provenance must be a relative path with no credential");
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
    if (DomainResult observed =
            bounded_field(record.observed_at, kMaxObservedBytes, "observed time", false);
        !observed.ok())
        return observed;
    if (DomainResult quality = bounded_field(record.quality, kMaxObservedBytes, "quality", false);
        !quality.ok())
        return quality;
    return bounded_field(record.uncertainty, kMaxObservedBytes, "uncertainty", false);
}

} // namespace agent::plugins::research
