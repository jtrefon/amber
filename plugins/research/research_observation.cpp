#include "plugins/research/research_service.h"
#include "agent/mcp_tools.h"
#include "agent/sha256.h"
#include "agent/workspace.h"
#include "plugins/web/web_client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <map>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace agent::plugins::research {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr int kMaxSource = 65536;
constexpr std::size_t kMaxSources = 16;

std::string leg_id(std::size_t index, std::uint32_t revision) {
    const auto prefix = revision == 1 ? std::string{} : "r" + std::to_string(revision) + "-";
    return prefix + "source-" + std::to_string(index + 1);
}

bool valid_text(const std::string& value) {
    if (value.empty() || value.find('\0') != std::string::npos)
        return false;
    try {
        (void)Json(value).dump();
        return true;
    } catch (const Json::exception&) {
        return false;
    }
}

bool clean(const std::string& value) {
    if (value.size() > 512 || !valid_text(value) ||
        value.find_first_not_of(' ') == std::string::npos)
        return false;
    return std::none_of(value.begin(), value.end(),
                        [](unsigned char c) { return c < 32 || c == 127; }) &&
           value.find("Bearer ") == std::string::npos && value.find("sk-") == std::string::npos &&
           value.find("api_key") == std::string::npos;
}

bool valid_local(const std::string& path) {
    if (path.front() == '/' || path.back() == '/' || path.find("//") != std::string::npos)
        return false;
    const fs::path relative(path);
    return std::all_of(relative.begin(), relative.end(), [](const fs::path& part) {
        return !part.empty() && part.native().front() != '.';
    });
}

bool valid_source(const ObservationSource& source) {
    const auto& text = source.locator;
    if (!clean(text) || !validate_research_id(source.publisher).ok() ||
        text.find_first_of("@?#\\") != std::string::npos)
        return false;
    if (source.kind == SourceKind::Mcp)
        return validate_research_id(source.server).ok() && text.find("://") != std::string::npos;
    if (!source.server.empty())
        return false;
    if (source.kind == SourceKind::Local)
        return valid_local(text);
    std::string error;
    return source.kind == SourceKind::Web && text.rfind("https://", 0) == 0 &&
           web::safe_web_url(text, error);
}

std::string location(const ObservationSource& source) {
    if (source.kind == SourceKind::Mcp)
        return "mcp:" + source.server + ":" + source.locator;
    return (source.kind == SourceKind::Local ? "local:" : "web:") + source.locator;
}

Json descriptor(const ObservationSource& s) {
    return Json::array({s.kind, s.locator, s.publisher, s.server});
}

std::optional<ObservationStudy> restore(const ResearchSession& session) {
    const auto& c = session.charter();
    const auto scope = Json::parse(c.scope, nullptr, false);
    if (!scope.contains("sources") || !scope.at("sources").is_array() || !session.approval())
        return std::nullopt;
    ObservationStudy study;
    study.question = c.question;
    try {
        study.supporting_line = scope.at("support").get<std::string>();
        study.contrary_line = scope.at("contradict").get<std::string>();
        for (const auto& item : scope.at("sources"))
            study.sources.push_back({item.at(0).get<SourceKind>(), item.at(1).get<std::string>(),
                                     item.at(2).get<std::string>(), item.at(3).get<std::string>()});
    } catch (const Json::exception&) {
        return std::nullopt;
    }
    auto expected = study.charter(c.id);
    if (expected)
        expected->revision = c.revision;
    if (!expected || !(*expected == c) || !(session.plan() == study.plan(c.revision)))
        return std::nullopt;
    return study;
}

// Reuse workspace policy, then walk each component by descriptor to keep
// symlink replacement from changing the approved file during the read.
std::optional<std::string> read_local(const std::string& name) {
    std::string resolved, error;
    if (!Workspace::confine(name, resolved, error))
        return std::nullopt;
    int fd = ::open(Workspace::workspace_root().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    for (const auto& part : fs::path(name)) {
        const int next = ::openat(fd, part.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (next < 0)
            return std::nullopt;
        fd = next;
    }
    struct stat info {};
    std::array<char, kMaxSource + 1> bytes{};
    const bool regular =
        ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size <= kMaxSource;
    const auto n = regular ? ::read(fd, bytes.data(), bytes.size()) : -1;
    ::close(fd);
    if (n <= 0 || n != info.st_size)
        return std::nullopt;
    return std::string(bytes.data(), static_cast<std::size_t>(n));
}

std::optional<std::string> read_source(const ObservationSource& s, const ObservationAccess& access,
                                       std::string& reason) {
    reason = "Source lacks a current host grant.";
    const auto permitted = [&](const ObservationSource& grant) {
        return descriptor(grant) == descriptor(s);
    };
    if (!std::any_of(access.approved.begin(), access.approved.end(), permitted))
        return std::nullopt;
    reason = "Approved source is unavailable.";
    if (s.kind == SourceKind::Local)
        return read_local(s.locator);
    if (s.kind == SourceKind::Web && access.web) {
        auto response = access.web->get_exact(s.locator, 10, kMaxSource + 1);
        if (response && response->status == 200)
            return response->body;
    }
    if (s.kind == SourceKind::Mcp && access.mcp) {
        auto tool = agent::make_read_resource_tool(*access.mcp);
        const Json args = {{"server", s.server}, {"uri", s.locator}};
        if (tool && tool->is_read_only() && !tool->requires_approval(args)) {
            const auto response = tool->execute(args);
            if (response.ok)
                return response.output;
        }
    }
    return std::nullopt;
}

struct History {
    ObservationReport report;
    std::map<std::string, std::string> digests;
    std::set<std::string> publishers;
    std::size_t count = 0;
    std::uint32_t revision = 1;
};

void extract(EvidenceRecord& record, const ObservationStudy& study, const std::string& text) {
    std::istringstream lines(text);
    std::string line;
    unsigned number = 0;
    bool support = false, contrary = false;
    while (std::getline(lines, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == study.supporting_line && !support) {
            support = true;
            record.claims.push_back({"for", ClaimStance::Support, line});
            record.locator += " L" + std::to_string(number);
        }
        if (line == study.contrary_line && !contrary) {
            contrary = true;
            record.claims.push_back({"against", ClaimStance::Contradict, line});
            record.locator += " L" + std::to_string(number);
        }
    }
    for (const auto& claim : record.claims)
        record.excerpt += claim.statement + "\n";
    if (record.claims.empty())
        record.excerpt = "Neither approved statement was found.";
}

EvidenceRecord observe(const ObservationStudy& study, const History& history, const std::string& id,
                       const ObservationAccess& access) {
    const auto& source = study.sources.at(history.count);
    EvidenceRecord record;
    record.id = record.attempt_id = record.leg_id = leg_id(history.count, history.revision);
    record.research_id = id;
    record.charter_revision = history.revision;
    record.publisher = source.publisher;
    record.provenance = record.id + ".json";
    record.locator = location(source);
    record.uncertainty = "Exact line match only. Publisher attribution is supplied by the study.";
    std::optional<std::string> text;
    try {
        text = read_source(source, access, record.quality);
    } catch (const std::exception&) {
        text.reset();
    }
    using namespace std::chrono;
    record.retrieved_at =
        std::to_string(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    if (!text || text->size() > kMaxSource || !valid_text(*text)) {
        record.access = EvidenceAccess::Unavailable;
        record.source_independent = false;
        record.excerpt = text ? "Response is empty, oversized or invalid text." : record.quality;
        record.quality = "Unavailable";
        record.content_sha256 = agent::sha256_hex("unavailable:" + record.locator);
        return record;
    }
    record.content_sha256 = agent::sha256_hex(*text);
    const auto copy = history.digests.find(record.content_sha256);
    record.source_independent =
        copy == history.digests.end() && !history.publishers.count(record.publisher);
    record.quality =
        copy == history.digests.end() ? "Exact text comparison" : "Copy of " + copy->second;
    extract(record, study, *text);
    return record;
}

void include(History& history, const EvidenceRecord& record) {
    auto& report = history.report;
    ++history.count;
    if (record.access == EvidenceAccess::Unavailable) {
        report.unavailable.push_back(record.id);
        return;
    }
    if (!history.digests.emplace(record.content_sha256, record.id).second) {
        report.duplicates.push_back(record.id);
        return;
    }
    history.publishers.insert(record.publisher);
    if (record.claims.empty())
        report.unresolved.push_back(record.id);
    for (const auto& claim : record.claims) {
        if (claim.stance == ClaimStance::Support)
            report.supporting.push_back(record.id);
        if (claim.stance == ClaimStance::Contradict)
            report.contradicting.push_back(record.id);
    }
}

bool verified(const AttemptRecord& row, const EvidenceRecord& r, const ObservationSource& source) {
    return row.settled && row.owner_id == "observation" &&
           row.charter_revision == r.charter_revision && row.leg_id == r.id &&
           r.attempt_id == r.id && r.leg_id == r.id && r.publisher == source.publisher &&
           r.locator.rfind(location(source), 0) == 0 && row.summary == evidence_digest(r) &&
           row.outcome == (r.access == EvidenceAccess::Available ? AttemptOutcome::Succeeded
                                                                 : AttemptOutcome::Failed);
}

void assess(History& history, std::size_t expected) {
    auto& report = history.report;
    report.independent_publishers = history.publishers.size();
    report.conflict = !report.supporting.empty() && !report.contradicting.empty();
    report.incomplete = history.count != expected || report.conflict ||
                        !report.unavailable.empty() || !report.unresolved.empty() ||
                        history.publishers.size() < 2;
    if (report.conflict)
        report.assessment = ObservationAssessment::Conflicting;
    else if (!report.incomplete)
        report.assessment = report.supporting.empty() ? ObservationAssessment::Contradicted
                                                      : ObservationAssessment::Supported;
}

std::optional<History> history_of(const fs::path& root, const ResearchCharter& charter,
                                  const ObservationStudy& study) {
    History history;
    const auto& id = charter.id;
    history.revision = charter.revision;
    auto scan = AttemptLedger(root).scan(id);
    auto& rows = scan.records;
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [&](const auto& row) {
                                  return row.settled && row.charter_revision < charter.revision;
                              }),
               rows.end());
    if (scan.unreadable || scan.records.size() > study.sources.size())
        return std::nullopt;
    while (history.count < scan.records.size()) {
        const auto key = leg_id(history.count, history.revision);
        const auto found = std::find_if(scan.records.begin(), scan.records.end(),
                                        [&](const auto& a) { return a.attempt_id == key; });
        EvidenceRecord r;
        if (found == scan.records.end() || found->charter_revision != charter.revision ||
            !EvidenceLedger(root).get(id, key, r).ok() ||
            !verified(*found, r, study.sources.at(history.count)))
            return std::nullopt;
        include(history, r);
    }
    assess(history, study.sources.size());
    return history;
}

DomainResult acquire(const fs::path& root, const ResearchSession& session,
                     const ObservationStudy& study, const History& history,
                     const ObservationAccess& access) {
    const auto& c = session.charter();
    const auto key = leg_id(history.count, history.revision);
    std::error_code ec;
    const auto path = root / c.id / (key + ".json");
    if (fs::symlink_status(path, ec).type() != fs::file_type::not_found)
        return DomainResult::refused("source evidence already exists or is inaccessible");
    AttemptLedger ledger(root);
    auto reserved = ledger.reserve(session, {c.id, key, key, c.revision, 0, "observation"}, {}, 0);
    if (!reserved.ok())
        return reserved;
    auto record = observe(study, history, c.id, access);
    if (!ledger.time_available(session)) {
        record.access = EvidenceAccess::Unavailable;
        record.source_independent = false;
        record.claims.clear();
        record.quality = "Deadline exceeded";
        record.excerpt = "Response arrived after the study deadline.";
    }
    const auto saved = EvidenceLedger(root).put(record, c.limits.storage_bytes);
    AttemptAccounting accounting;
    accounting.retryable = false;
    accounting.usage_known = true;
    if (saved.ok()) {
        accounting.artifact_path = record.provenance;
        accounting.summary = evidence_digest(record);
    }
    const bool success = saved.ok() && record.access == EvidenceAccess::Available;
    if (!success)
        accounting.reason = saved.ok() ? record.excerpt : saved.reason;
    const auto result = ledger.settle_attempt(
        c.id, key, success ? AttemptOutcome::Succeeded : AttemptOutcome::Failed, accounting);
    return result.ok() ? saved : result;
}
} // namespace

std::optional<ResearchCharter> ObservationStudy::charter(const std::string& id) const {
    if (sources.empty() || sources.size() > kMaxSources || !clean(question) ||
        !clean(supporting_line) || !clean(contrary_line) || supporting_line == contrary_line)
        return std::nullopt;
    Json scope = {{"workspace", agent::sha256_hex(Workspace::workspace_root())},
                  {"sources", Json::array()}};
    std::set<std::string> seen;
    for (const auto& source : sources) {
        if (!valid_source(source) || !seen.insert(location(source)).second)
            return std::nullopt;
        scope["sources"].push_back(descriptor(source));
    }
    ResearchCharter c;
    c.id = id;
    c.question = question;
    c.objective = "Compare the approved statements across named sources.";
    scope["support"] = supporting_line;
    scope["contradict"] = contrary_line;
    c.scope = scope.dump();
    c.methodology =
        "Read each approved source once. Match entire lines. Group exact copies and publishers.";
    c.evidence_inclusion = "Retain support, contrary statements and unresolved sources.";
    c.evidence_exclusion = "Do not count identical documents as independent corroboration.";
    c.evaluator = "observation-v1";
    c.baseline = "No corroboration assumed.";
    c.stopping_criteria =
        "One pass, then human review including conflicts and unavailable sources.";
    c.deliverables = {"Cited observations and gaps"};
    c.limits = {static_cast<std::uint32_t>(sources.size()), 1, 300, 1, 1024ULL * 1024};
    if (!validate_charter(c).ok())
        return std::nullopt;
    return c;
}

ResearchPlan ObservationStudy::plan() const {
    return plan(1);
}

ResearchPlan ObservationStudy::plan(std::uint32_t revision) const {
    ResearchPlan plan{1, revision, {}};
    for (std::size_t i = 0; i < sources.size(); ++i)
        plan.legs.push_back({leg_id(i, revision), {}, "observation-v1"});
    return plan;
}

DomainResult ResearchService::advance_observation(std::string_view id,
                                                  const ObservationAccess& access) {
    auto stored = load(id);
    if (!stored.session)
        return stored.result;
    const auto& session = *stored.session;
    const auto study = restore(session);
    if (!study || session.phase() != ResearchPhase::Execute)
        return DomainResult::refused("approved observational execution required");
    const auto history = history_of(root_, session.charter(), *study);
    if (!history)
        return DomainResult::refused("observation history is damaged or unsettled");
    if (history->count < study->sources.size()) {
        auto result = acquire(root_, session, *study, *history, access);
        if (!result.ok() || history->count + 1 < study->sources.size())
            return result;
    }
    return mutate(id, [&](ResearchSession& current) {
        if (!(current == session))
            return DomainResult::stale("study changed before review");
        return current.begin_review();
    });
}

std::optional<ObservationReport> ResearchService::observation_report(std::string_view id) const {
    const auto stored = load(id);
    if (!stored.session)
        return std::nullopt;
    const auto study = restore(*stored.session);
    if (!study)
        return std::nullopt;
    auto history = history_of(root_, stored.session->charter(), *study);
    if (!history)
        return std::nullopt;
    return history->report;
}
} // namespace agent::plugins::research
