#include "plugins/research/research_ledger.h"

#include "agent/private_file.h"
#include "agent/sha256.h"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <unistd.h>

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
    body["empirical"] =
        record.empirical.has_value() ? encode_empirical(*record.empirical) : json(nullptr);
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
    if (!validate_research_id(research_id).ok() || !validate_research_id(evidence_id).ok())
        return false;
    out = root / std::string(research_id) / (std::string(evidence_id) + ".json");
    return true;
}

bool commit_exclusive(const fs::path& path, const std::string& bytes) {
    const fs::path temporary = fs::path(path.string() + ".tmp");
    if (!agent::write_private_file(temporary.string(), bytes))
        return false;
    if (::link(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    ::unlink(temporary.c_str());
    const int fd = ::open(path.parent_path().c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    const int synced = ::fsync(fd);
    ::close(fd);
    return synced == 0;
}

std::optional<std::uint64_t> counter_of(const json& node) {
    if (node.is_null())
        return std::nullopt;
    return node.get<std::uint64_t>();
}

bool decode_claims(const json& node, std::vector<EvidenceClaim>& claims) {
    claims.clear();
    for (const json& item : node) {
        EvidenceClaim claim;
        claim.id = item.at("id").get<std::string>();
        if (!named_stance(item.at("stance").get<std::string>(), claim.stance))
            return false;
        claim.statement = item.at("statement").get<std::string>();
        claims.push_back(std::move(claim));
    }
    return true;
}

bool decode_empirical(const json& node, EmpiricalRecord& empirical) {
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
    return true;
}

bool decode_record(const json& body, EvidenceRecord& out) {
    out.id = body.at("id").get<std::string>();
    if (!named_kind(body.at("kind").get<std::string>(), out.kind))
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
    if (!named_access(body.at("access").get<std::string>(), out.access))
        return false;
    out.source_independent = body.at("source_independent").get<bool>();
    if (!decode_claims(body.at("claims"), out.claims))
        return false;
    const json& empirical = body.at("empirical");
    if (empirical.is_null()) {
        out.empirical.reset();
        return true;
    }
    EmpiricalRecord decoded;
    if (!decode_empirical(empirical, decoded))
        return false;
    out.empirical = std::move(decoded);
    return true;
}

bool open_envelope(const std::string& bytes, EvidenceRecord& out) {
    const json body = json::parse(bytes);
    if (body.at("schema").get<int>() != kSchema)
        return false;
    const json payload = body.at("payload");
    if (body.at("checksum").get<std::string>() != agent::sha256_hex(payload.dump()))
        return false;
    return decode_record(payload, out);
}

std::string read_regular(const fs::path& path) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    if (ec || status.type() != fs::file_type::regular)
        return {};
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

bool topic_hit(const EvidenceRecord& record, std::string_view topic) {
    if (topic.empty() || record.excerpt.find(topic) != std::string::npos)
        return true;
    for (const EvidenceClaim& claim : record.claims) {
        if (claim.statement.find(topic) != std::string::npos)
            return true;
    }
    return false;
}

bool selected(const EvidenceRecord& record, std::string_view leg_id, std::string_view topic,
              std::string_view source, std::uint32_t charter_revision) {
    if (!leg_id.empty() && record.leg_id != leg_id)
        return false;
    if (!source.empty() && record.provenance != source)
        return false;
    if (charter_revision != 0 && record.charter_revision != charter_revision)
        return false;
    return topic_hit(record, topic);
}

std::string flat(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\n' || c == '\r' || c == '#')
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
    else
        append_line(out, "independent", record.source_independent ? "yes" : "no");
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
    for (const EvidenceRecord& earlier : records) {
        if (earlier.id == record.id)
            return {};
        if (earlier.content_sha256 == record.content_sha256 &&
            earlier.provenance == record.provenance)
            return earlier.id;
    }
    return {};
}

} // namespace

EvidenceLedger::EvidenceLedger(fs::path root) : root_(std::move(root)) {}

DomainResult EvidenceLedger::put(const EvidenceRecord& record) const {
    if (DomainResult valid = validate_evidence(record); !valid.ok())
        return valid;
    fs::path path;
    if (!evidence_path(root_, record.research_id, record.id, path))
        return DomainResult::invalid("evidence path is not canonical");
    std::error_code ec;
    if (fs::exists(path, ec))
        return DomainResult::refused("evidence id is already stored");
    if (!agent::ensure_private_dir((root_ / record.research_id).string()))
        return DomainResult::refused("evidence directory could not be created");
    if (!commit_exclusive(path, envelope(record)))
        return DomainResult::refused("evidence id is already stored");
    return DomainResult::accepted();
}

DomainResult EvidenceLedger::get(std::string_view research_id, std::string_view evidence_id,
                                 EvidenceRecord& out) const {
    fs::path path;
    if (!evidence_path(root_, research_id, evidence_id, path))
        return DomainResult::invalid("evidence path is not canonical");
    const std::string bytes = read_regular(path);
    if (bytes.empty())
        return DomainResult::invalid("research evidence is not stored");
    try {
        if (!open_envelope(bytes, out))
            return DomainResult::invalid("research evidence checksum does not match");
    } catch (const json::exception&) {
        return DomainResult::invalid("research evidence is malformed");
    }
    if (out.id != evidence_id || out.research_id != research_id)
        return DomainResult::invalid("research evidence identity does not match its path");
    return validate_evidence(out);
}

std::vector<EvidenceRecord> EvidenceLedger::find(std::string_view research_id,
                                                 std::string_view leg_id, std::string_view topic,
                                                 std::string_view source,
                                                 std::uint32_t charter_revision) const {
    std::vector<EvidenceRecord> found;
    if (!validate_research_id(research_id).ok())
        return found;
    const fs::path dir = root_ / std::string(research_id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return found;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (found.size() >= kMaxFind)
            break;
        const fs::file_status status = it->symlink_status(ec);
        if (ec || status.type() != fs::file_type::regular)
            continue;
        if (it->path().extension() != ".json")
            continue;
        EvidenceRecord record;
        if (!get(research_id, it->path().stem().string(), record).ok())
            continue;
        if (selected(record, leg_id, topic, source, charter_revision))
            found.push_back(std::move(record));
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
