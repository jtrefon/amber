#include "plugins/research/research_ledger.h"
#include <limits>

#include "agent/private_file.h"
#include "agent/sha256.h"
#include "plugins/research/research_files.h"
#include "plugins/research/research_store.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace agent::plugins::research {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr int kSchema = 1;

const char* kind_name(EvidenceKind kind) noexcept {
    return kind == EvidenceKind::Measurement ? "measurement" : "source";
}

const char* access_name(EvidenceAccess access) noexcept {
    return access == EvidenceAccess::Unavailable ? "unavailable" : "available";
}

bool named_access(const std::string& name, EvidenceAccess& access) {
    if (name == "available")
        return access = EvidenceAccess::Available, true;
    if (name == "unavailable")
        return access = EvidenceAccess::Unavailable, true;
    return false;
}

const char* stance_name(ClaimStance stance) noexcept {
    if (stance == ClaimStance::Contradict)
        return "contradict";
    if (stance == ClaimStance::Qualify)
        return "qualify";
    return "support";
}

bool named_kind(const std::string& name, EvidenceKind& kind) {
    if (name == "source")
        return kind = EvidenceKind::Source, true;
    if (name == "measurement")
        return kind = EvidenceKind::Measurement, true;
    return false;
}

bool named_stance(const std::string& name, ClaimStance& stance) {
    if (name == "support")
        return stance = ClaimStance::Support, true;
    if (name == "contradict")
        return stance = ClaimStance::Contradict, true;
    if (name == "qualify")
        return stance = ClaimStance::Qualify, true;
    return false;
}

json encode_claims(const std::vector<EvidenceClaim>& claims) {
    json out = json::array();
    for (const EvidenceClaim& claim : claims) {
        json item;
        item["id"] = claim.id;
        item["stance"] = stance_name(claim.stance);
        item["statement"] = claim.statement;
        out.push_back(std::move(item));
    }
    return out;
}

json counter_json(const std::optional<std::uint64_t>& value) {
    if (!value.has_value())
        return nullptr;
    return *value;
}

json encode_empirical(const EmpiricalRecord& empirical) {
    json body;
    body["evaluator_id"] = empirical.evaluator_id;
    body["baseline_revision"] = empirical.baseline_revision;
    body["candidate_revision"] = empirical.candidate_revision;
    body["config_digest"] = empirical.config_digest;
    body["dataset_split"] = empirical.dataset_split;
    body["dataset_fingerprint"] = empirical.dataset_fingerprint;
    body["seed"] = empirical.seed;
    body["environment"] = empirical.environment;
    body["wall_seconds"] = counter_json(empirical.wall_seconds);
    body["token_count"] = counter_json(empirical.token_count);
    return body;
}

json encode_record(const EvidenceRecord& record) {
    json body;
    body["id"] = record.id;
    body["kind"] = kind_name(record.kind);
    body["research_id"] = record.research_id;
    body["charter_revision"] = record.charter_revision;
    body["leg_id"] = record.leg_id;
    body["attempt_id"] = record.attempt_id;
    body["content_sha256"] = record.content_sha256;
    body["provenance"] = record.provenance;
    body["locator"] = record.locator;
    body["excerpt"] = record.excerpt;
    body["publisher"] = record.publisher;
    body["author"] = record.author;
    body["observed_at"] = record.observed_at;
    body["retrieved_at"] = record.retrieved_at;
    body["quality"] = record.quality;
    body["uncertainty"] = record.uncertainty;
    body["access"] = access_name(record.access);
    body["source_independent"] = record.source_independent;
    body["claims"] = encode_claims(record.claims);
    json empirical = nullptr;
    if (record.empirical.has_value())
        empirical = encode_empirical(*record.empirical);
    body["empirical"] = std::move(empirical);
    return body;
}

std::string envelope(const EvidenceRecord& record) {
    const json payload = encode_record(record);
    json body;
    body["schema"] = kSchema;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = payload;
    return body.dump();
}

bool evidence_path(const fs::path& root, std::string_view research_id, std::string_view evidence_id,
                   fs::path& out) {
    const DomainResult research = validate_research_id(research_id);
    const DomainResult evidence = validate_research_id(evidence_id);
    if (!research.ok() || !evidence.ok())
        return false;
    out = root / std::string(research_id) / (std::string(evidence_id) + ".json");
    return true;
}

std::optional<std::uint64_t> counter_of(const json& node) {
    if (node.is_null())
        return std::nullopt;
    return node.get<std::uint64_t>();
}

bool decode_claims(const json& node, std::vector<EvidenceClaim>& claims) {
    claims.clear();
    std::size_t index = 0;
    while (index < node.size()) {
        const json& item = node.at(index);
        EvidenceClaim claim;
        claim.id = item.at("id").get<std::string>();
        const std::string stance = item.at("stance").get<std::string>();
        const bool known = named_stance(stance, claim.stance);
        if (!known)
            return false;
        claim.statement = item.at("statement").get<std::string>();
        claims.push_back(std::move(claim));
        ++index;
    }
    return true;
}

void decode_empirical(const json& node, EmpiricalRecord& empirical) {
    empirical.evaluator_id = node.at("evaluator_id").get<std::string>();
    empirical.baseline_revision = node.at("baseline_revision").get<std::string>();
    empirical.candidate_revision = node.at("candidate_revision").get<std::string>();
    empirical.config_digest = node.at("config_digest").get<std::string>();
    empirical.dataset_split = node.at("dataset_split").get<std::string>();
    empirical.dataset_fingerprint = node.at("dataset_fingerprint").get<std::string>();
    empirical.seed = node.at("seed").get<std::string>();
    empirical.environment = node.at("environment").get<std::string>();
    empirical.wall_seconds = counter_of(node.at("wall_seconds"));
    empirical.token_count = counter_of(node.at("token_count"));
}

bool decode_record(const json& body, EvidenceRecord& out) {
    out.id = body.at("id").get<std::string>();
    const std::string kind = body.at("kind").get<std::string>();
    const bool known_kind = named_kind(kind, out.kind);
    if (!known_kind)
        return false;
    out.research_id = body.at("research_id").get<std::string>();
    out.charter_revision = body.at("charter_revision").get<std::uint32_t>();
    out.leg_id = body.at("leg_id").get<std::string>();
    out.attempt_id = body.at("attempt_id").get<std::string>();
    out.content_sha256 = body.at("content_sha256").get<std::string>();
    out.provenance = body.at("provenance").get<std::string>();
    out.locator = body.at("locator").get<std::string>();
    out.excerpt = body.at("excerpt").get<std::string>();
    out.publisher = body.at("publisher").get<std::string>();
    out.author = body.at("author").get<std::string>();
    out.observed_at = body.at("observed_at").get<std::string>();
    out.retrieved_at = body.at("retrieved_at").get<std::string>();
    out.quality = body.at("quality").get<std::string>();
    out.uncertainty = body.at("uncertainty").get<std::string>();
    const std::string access = body.at("access").get<std::string>();
    const bool known_access = named_access(access, out.access);
    if (!known_access)
        return false;
    out.source_independent = body.at("source_independent").get<bool>();
    const json& claims = body.at("claims");
    const bool claims_ok = decode_claims(claims, out.claims);
    if (!claims_ok)
        return false;
    const json& empirical = body.at("empirical");
    if (empirical.is_null()) {
        out.empirical.reset();
        return true;
    }
    EmpiricalRecord decoded;
    decode_empirical(empirical, decoded);
    out.empirical = std::move(decoded);
    return true;
}

bool open_envelope(const std::string& bytes, EvidenceRecord& out) {
    const json body = json::parse(bytes);
    const int schema = body.at("schema").get<int>();
    if (schema != kSchema)
        return false;
    const json payload = body.at("payload");
    const std::string checksum = body.at("checksum").get<std::string>();
    const std::string actual = agent::sha256_hex(payload.dump());
    if (checksum != actual)
        return false;
    return decode_record(payload, out);
}

std::string read_regular(const fs::path& path) {
    const fs::file_status status = fs::symlink_status(path);
    if (status.type() != fs::file_type::regular)
        return {};
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

bool claim_mentions(const EvidenceRecord& record, std::string_view topic) {
    return std::any_of(record.claims.begin(), record.claims.end(), [&](const EvidenceClaim& claim) {
        return claim.statement.find(topic) != std::string::npos;
    });
}

bool topic_hit(const EvidenceRecord& record, std::string_view topic) {
    if (topic.empty())
        return true;
    const bool in_excerpt = record.excerpt.find(topic) != std::string::npos;
    if (in_excerpt)
        return true;
    return claim_mentions(record, topic);
}

bool selected(const EvidenceRecord& record, std::string_view leg_id, std::string_view topic,
              std::string_view source, std::uint32_t charter_revision) {
    const bool leg_limited = !leg_id.empty();
    if (leg_limited && record.leg_id != leg_id)
        return false;
    const bool source_limited = !source.empty();
    if (source_limited && record.provenance != source)
        return false;
    const bool revision_limited = charter_revision != 0;
    if (revision_limited && record.charter_revision != charter_revision)
        return false;
    return topic_hit(record, topic);
}

std::string flat(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        const bool flattened = c == '\n' || c == '\r' || c == '#';
        if (flattened)
            out.push_back(' ');
        else
            out.push_back(c);
    }
    return out;
}

void append_line(std::string& out, std::string_view label, std::string_view value) {
    if (value.empty())
        return;
    out += "- ";
    out += label;
    out += ": ";
    out += flat(value);
    out += '\n';
}

std::string cite(const EvidenceRecord& record, std::string_view copy_of) {
    std::string out = "## ";
    out += flat(record.id);
    out += "\n\n";
    append_line(out, "kind", kind_name(record.kind));
    append_line(out, "provenance", record.provenance);
    append_line(out, "locator", record.locator);
    append_line(out, "digest", record.content_sha256);
    if (!copy_of.empty())
        append_line(out, "copy of", copy_of);
    else {
        const char* independence = record.source_independent ? "yes" : "no";
        append_line(out, "independent", independence);
    }
    append_line(out, "access", access_name(record.access));
    append_line(out, "publisher", record.publisher);
    append_line(out, "author", record.author);
    append_line(out, "observed", record.observed_at);
    append_line(out, "retrieved", record.retrieved_at);
    for (const EvidenceClaim& claim : record.claims) {
        out += "- claim ";
        out += flat(claim.id);
        out += " (";
        out += stance_name(claim.stance);
        out += "): ";
        out += flat(claim.statement);
        out += '\n';
    }
    if (!record.empirical.has_value())
        return out + '\n';
    const EmpiricalRecord& empirical = *record.empirical;
    append_line(out, "evaluator", empirical.evaluator_id);
    append_line(out, "baseline", empirical.baseline_revision);
    append_line(out, "candidate", empirical.candidate_revision);
    if (empirical.wall_seconds.has_value())
        append_line(out, "wall seconds", std::to_string(*empirical.wall_seconds));
    return out + '\n';
}

std::string earlier_copy(const std::vector<EvidenceRecord>& records, const EvidenceRecord& record) {
    std::size_t index = 0;
    while (index < records.size()) {
        const EvidenceRecord& earlier = records[index];
        ++index;
        if (earlier.id == record.id)
            continue;
        const bool same_bytes = earlier.content_sha256 == record.content_sha256;
        const bool same_place = earlier.provenance == record.provenance;
        if (same_bytes && same_place)
            return earlier.id;
    }
    return {};
}

} // namespace

std::string evidence_digest(const EvidenceRecord& record) {
    return agent::sha256_hex(encode_record(record).dump());
}

EvidenceLedger::EvidenceLedger(fs::path root) : root_(std::move(root)) {}

DomainResult EvidenceLedger::put(const EvidenceRecord& record) const {
    return put(record, std::numeric_limits<std::uint64_t>::max());
}

DomainResult EvidenceLedger::put(const EvidenceRecord& record, std::uint64_t budget) const {
    DomainResult valid = validate_evidence(record);
    if (!valid.ok())
        return valid;
    const fs::path path = root_ / std::string(record.research_id) / (record.id + ".json");
    const auto dir = path.parent_path();
    const bool directory = agent::ensure_private_dir(dir.string());
    if (!directory)
        return DomainResult::refused("evidence directory could not be created");
    const std::string bytes = envelope(record);
    if (budget != std::numeric_limits<std::uint64_t>::max() &&
        !fits_storage(dir, budget, bytes.size()))
        return DomainResult::refused("evidence exceeds research storage budget");
    const bool stored = commit_exclusive(path, bytes);
    if (!stored)
        return DomainResult::refused("evidence id is already stored");
    return DomainResult::accepted();
}

namespace {

bool json_file_name(const std::string& name) {
    constexpr std::string_view suffix = ".json";
    if (name == kSnapshotName || name.size() <= suffix.size())
        return false;
    return name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<fs::directory_entry> entries_in(const fs::path& dir) {
    std::vector<fs::directory_entry> entries;
    fs::directory_iterator it(dir);
    const fs::directory_iterator end;
    while (it != end) {
        entries.push_back(*it);
        ++it;
    }
    return entries;
}

bool read_evidence(const fs::path& path, EvidenceRecord& out) {
    const std::string bytes = read_regular(path);
    if (bytes.empty())
        return false;
    try {
        return open_envelope(bytes, out);
    } catch (const json::exception&) {
        return false;
    }
}

} // namespace

EvidenceListing EvidenceLedger::recent(std::string_view research_id, std::size_t limit) const {
    EvidenceListing listing;
    const DomainResult id = validate_research_id(research_id);
    if (!id.ok())
        return listing;
    const fs::path dir = root_ / std::string(research_id);
    if (!fs::is_directory(dir))
        return listing;
    const std::vector<fs::directory_entry> entries = entries_in(dir);
    for (const fs::directory_entry& entry : entries) {
        if (!entry.is_regular_file())
            continue;
        if (!json_file_name(entry.path().filename().string()))
            continue;
        EvidenceRecord record;
        const bool readable = read_evidence(entry.path(), record);
        if (!readable) {
            ++listing.unreadable;
            continue;
        }
        ++listing.total;
        listing.records.push_back(std::move(record));
    }
    std::sort(listing.records.begin(), listing.records.end(),
              [](const EvidenceRecord& left, const EvidenceRecord& right) {
                  if (left.retrieved_at != right.retrieved_at)
                      return left.retrieved_at > right.retrieved_at;
                  return left.id < right.id;
              });
    if (listing.records.size() > limit)
        listing.records.resize(limit);
    return listing;
}

DomainResult EvidenceLedger::get(std::string_view research_id, std::string_view evidence_id,
                                 EvidenceRecord& out) const {
    fs::path path;
    const bool located = evidence_path(root_, research_id, evidence_id, path);
    if (!located)
        return DomainResult::invalid("evidence path is not canonical");
    const std::string bytes = read_regular(path);
    if (bytes.empty())
        return DomainResult::invalid("research evidence is not stored");
    try {
        const bool opened = open_envelope(bytes, out);
        if (!opened)
            return DomainResult::invalid("research evidence checksum does not match");
    } catch (const json::exception&) {
        return DomainResult::invalid("research evidence is malformed");
    }
    const bool id_matches = out.id == evidence_id;
    const bool research_matches = out.research_id == research_id;
    if (!id_matches || !research_matches)
        return DomainResult::invalid("research evidence identity does not match its path");
    return validate_evidence(out);
}

struct FindFilter {
    std::string_view research_id;
    std::string_view leg_id;
    std::string_view topic;
    std::string_view source;
    std::uint32_t charter_revision = 0;
};

void consider_file(const EvidenceLedger& ledger, const fs::directory_entry& entry,
                   const FindFilter& filter, std::vector<EvidenceRecord>& found) {
    const fs::file_status status = entry.symlink_status();
    if (status.type() != fs::file_type::regular)
        return;
    const std::string extension = entry.path().extension().string();
    if (extension != ".json")
        return;
    EvidenceRecord record;
    const DomainResult loaded =
        ledger.get(filter.research_id, entry.path().stem().string(), record);
    const bool loaded_ok = loaded.ok();
    const bool matches =
        selected(record, filter.leg_id, filter.topic, filter.source, filter.charter_revision);
    if (loaded_ok && matches)
        found.push_back(std::move(record));
}

std::vector<EvidenceRecord> EvidenceLedger::find(std::string_view research_id,
                                                 std::string_view leg_id, std::string_view topic,
                                                 std::string_view source,
                                                 std::uint32_t charter_revision) const {
    std::vector<EvidenceRecord> found;
    const DomainResult id = validate_research_id(research_id);
    if (!id.ok())
        return found;
    const fs::path dir = root_ / std::string(research_id);
    const bool directory = fs::is_directory(dir);
    if (!directory)
        return found;
    const FindFilter filter{research_id, leg_id, topic, source, charter_revision};
    fs::directory_iterator it(dir);
    const fs::directory_iterator end;
    bool more = it != end;
    while (more) {
        if (found.size() >= kMaxFind)
            break;
        consider_file(*this, *it, filter, found);
        ++it;
        more = it != end;
    }
    return found;
}

std::string EvidenceLedger::bibliography(std::string_view research_id) const {
    std::vector<EvidenceRecord> records = find(research_id, "", "");
    std::sort(
        records.begin(), records.end(),
        [](const EvidenceRecord& left, const EvidenceRecord& right) { return left.id < right.id; });
    std::string out = "# Evidence\n\n";
    for (const EvidenceRecord& record : records)
        out += cite(record, earlier_copy(records, record));
    return out;
}

} // namespace agent::plugins::research
