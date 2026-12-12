#include "plugins/research/research_coordinator.h"

#include "agent/private_file.h"
#include "agent/sha256.h"
#include "plugins/research/research_files.h"

#include <nlohmann/json.hpp>

#include <cmath>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>

namespace agent::plugins::research {
namespace {

const ResearchLeg* find_leg(const ResearchPlan& plan, std::string_view id) {
    std::size_t index = 0;
    while (index < plan.legs.size()) {
        const ResearchLeg& leg = plan.legs[index];
        ++index;
        if (leg.id == id)
            return &leg;
    }
    return nullptr;
}

bool dependency_done(const ResearchLeg& leg, const std::vector<std::string>& completed) {
    std::size_t index = 0;
    while (index < leg.depends_on.size()) {
        const std::string& needed = leg.depends_on[index];
        ++index;
        const bool done =
            std::any_of(completed.begin(), completed.end(),
                        [&](const std::string& finished) { return finished == needed; });
        if (!done)
            return false;
    }
    return true;
}

} // namespace

namespace {

std::filesystem::path canonical_path(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(path, ec);
    if (ec)
        return {};
    return resolved;
}

bool inside_path(const std::filesystem::path& root, const std::filesystem::path& path) {
    const std::filesystem::path resolved = canonical_path(path);
    if (resolved.empty())
        return false;
    const std::filesystem::path relative = resolved.lexically_relative(canonical_path(root));
    const bool comparable = !relative.empty();
    if (!comparable)
        return false;
    auto part = relative.begin();
    bool more = part != relative.end();
    while (more) {
        const bool escapes = *part == "..";
        if (escapes)
            return false;
        ++part;
        more = part != relative.end();
    }
    return true;
}

} // namespace

MeasurementClass classify_measurement(double baseline, double candidate, double tolerance,
                                      bool higher_is_better) {
    const bool baseline_ok = std::isfinite(baseline);
    const bool candidate_ok = std::isfinite(candidate);
    const bool tolerance_ok = std::isfinite(tolerance);
    const bool tolerance_named = tolerance >= 0;
    const bool usable = baseline_ok && candidate_ok && tolerance_ok && tolerance_named;
    if (!usable)
        return MeasurementClass::Invalid;
    const double improvement = candidate - baseline;
    const double decline = baseline - candidate;
    const double delta = higher_is_better ? improvement : decline;
    const bool improved = delta > tolerance;
    if (improved)
        return MeasurementClass::Improvement;
    const bool regressed = -delta > tolerance;
    if (regressed)
        return MeasurementClass::Regression;
    return MeasurementClass::Inconclusive;
}

DomainResult confine_candidate(const std::filesystem::path& worktree,
                               const std::filesystem::path& evaluator,
                               const std::filesystem::path& candidate) {
    const bool in_worktree = inside_path(worktree, candidate);
    const bool on_evaluator = inside_path(evaluator, candidate);
    const bool contained = in_worktree && !on_evaluator;
    if (!contained)
        return DomainResult::refused("research candidate leaves its worktree");
    return DomainResult::accepted();
}

DomainResult ResearchCoordinator::admit(const ResearchSession& session, const AttemptIntent& intent,
                                        const std::vector<std::string>& completed_legs,
                                        std::uint32_t admitted) const {
    DomainResult attempt = validate_research_id(intent.attempt_id);
    if (!attempt.ok())
        return attempt;
    if (intent.research_id != session.charter().id)
        return DomainResult::invalid("research id does not match the session");
    if (intent.charter_revision != session.charter().revision)
        return DomainResult::stale("charter revision does not match the session");
    const std::optional<ResearchPlan> plan = session.plan();
    if (!plan.has_value())
        return DomainResult::refused("research is not executing");
    const bool executing_phase = session.phase() == ResearchPhase::Execute;
    if (!executing_phase)
        return DomainResult::refused("research is not executing");
    const ResearchLeg* leg = find_leg(*plan, intent.leg_id);
    if (leg == nullptr)
        return DomainResult::invalid("research leg is not in the plan");
    const bool ready = dependency_done(*leg, completed_legs);
    if (!ready)
        return DomainResult::refused("research leg dependency is not done");
    if (admitted >= session.charter().limits.max_concurrent_legs)
        return DomainResult::refused("research concurrency limit is reached");
    return DomainResult::accepted();
}

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr int kSchema = 1;

bool result_name(std::string_view name) {
    constexpr std::string_view suffix = ".result.json";
    const bool long_enough = name.size() >= suffix.size();
    if (!long_enough)
        return false;
    return name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool json_name(std::string_view name) {
    constexpr std::string_view suffix = ".json";
    const bool long_enough = name.size() > suffix.size();
    if (!long_enough)
        return false;
    return name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

fs::path attempt_file(const fs::path& root, std::string_view research_id,
                      std::string_view attempt_id, bool result) {
    std::string name(attempt_id);
    const char* suffix = result ? ".result.json" : ".json";
    name += suffix;
    return root / std::string(research_id) / "attempts" / name;
}

std::string envelope(json payload) {
    json body;
    body["schema"] = kSchema;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = std::move(payload);
    return body.dump();
}

std::optional<json> payload_of(const fs::path& path) {
    std::ifstream in(path);
    const bool opened = static_cast<bool>(in);
    if (!opened)
        return std::nullopt;
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    const json body = json::parse(bytes, nullptr, false);
    const bool object = body.is_object();
    if (!object)
        return std::nullopt;
    const int schema = body.value("schema", 0);
    if (schema != kSchema)
        return std::nullopt;
    const bool checksum_present = body.contains("checksum");
    if (!checksum_present)
        return std::nullopt;
    const bool checksum_text = body["checksum"].is_string();
    if (!checksum_text)
        return std::nullopt;
    const bool payload_present = body.contains("payload");
    if (!payload_present)
        return std::nullopt;
    const bool payload_object = body["payload"].is_object();
    if (!payload_object)
        return std::nullopt;
    const std::string checksum = body["checksum"].get<std::string>();
    const std::string actual = agent::sha256_hex(body["payload"].dump());
    if (checksum != actual)
        return std::nullopt;
    return body["payload"];
}

bool identified(std::string_view research_id, std::string_view attempt_id) {
    const DomainResult research = validate_research_id(research_id);
    const DomainResult attempt = validate_research_id(attempt_id);
    return research.ok() && attempt.ok();
}

struct ReservationFile {
    fs::path path;
    std::string name;
    json payload;
};

std::vector<fs::directory_entry> entries_in(const fs::path& dir) {
    std::vector<fs::directory_entry> entries;
    const bool directory = fs::is_directory(dir);
    if (!directory)
        return entries;
    fs::directory_iterator it(dir);
    const fs::directory_iterator end;
    bool more = it != end;
    while (more) {
        entries.push_back(*it);
        ++it;
        more = it != end;
    }
    return entries;
}

std::vector<ReservationFile> reservations(const fs::path& dir) {
    std::vector<ReservationFile> found;
    const std::vector<fs::directory_entry> entries = entries_in(dir);
    std::size_t index = 0;
    while (index < entries.size()) {
        const fs::directory_entry& entry = entries[index];
        ++index;
        const bool regular = entry.is_regular_file();
        const std::string name = entry.path().filename().string();
        const bool result = result_name(name);
        const bool json_file = json_name(name);
        const bool reservation = regular && !result && json_file;
        if (!reservation)
            continue;
        const std::optional<json> payload = payload_of(entry.path());
        if (!payload)
            continue;
        found.push_back(ReservationFile{entry.path(), name, *payload});
    }
    return found;
}

std::uint64_t reserved_tokens(const fs::path& root, std::string_view research_id) {
    std::uint64_t spent = 0;
    const std::vector<ReservationFile> files =
        reservations(root / std::string(research_id) / "attempts");
    std::size_t index = 0;
    while (index < files.size()) {
        const json& payload = files[index].payload;
        ++index;
        const bool present = payload.contains("token_reserve");
        if (!present)
            continue;
        const bool number = payload["token_reserve"].is_number_unsigned();
        if (!number)
            continue;
        spent += payload["token_reserve"].get<std::uint64_t>();
    }
    return spent;
}

std::uint32_t attempts_for_leg(const fs::path& root, std::string_view research_id,
                               std::string_view leg_id) {
    std::uint32_t count = 0;
    const std::vector<ReservationFile> files =
        reservations(root / std::string(research_id) / "attempts");
    std::size_t index = 0;
    while (index < files.size()) {
        const bool same_leg = files[index].payload.value("leg_id", std::string()) == leg_id;
        ++index;
        if (same_leg)
            ++count;
    }
    return count;
}

bool leg_settled(const fs::path& root, std::string_view research_id, std::string_view leg_id) {
    const fs::path dir = root / std::string(research_id) / "attempts";
    const std::vector<ReservationFile> files = reservations(dir);
    return std::any_of(files.begin(), files.end(), [&](const ReservationFile& file) {
        const bool same_leg = file.payload.value("leg_id", std::string()) == leg_id;
        const std::string result = file.name.substr(0, file.name.size() - 5) + ".result.json";
        const bool settled = fs::is_regular_file(dir / result);
        return same_leg && settled;
    });
}

std::uint64_t directory_bytes(const fs::path& dir) {
    std::uint64_t total = 0;
    const std::vector<fs::directory_entry> entries = entries_in(dir);
    std::size_t index = 0;
    while (index < entries.size()) {
        const fs::directory_entry& entry = entries[index];
        ++index;
        const bool regular = entry.is_regular_file();
        if (!regular)
            continue;
        total += static_cast<std::uint64_t>(fs::file_size(entry.path()));
    }
    return total;
}

bool fits_storage(const fs::path& root, std::string_view research_id, std::uint64_t budget,
                  std::uint64_t extra) {
    const std::uint64_t used = directory_bytes(root / std::string(research_id) / "attempts");
    return extra <= budget && used <= budget - extra;
}

DomainResult commit_reservation(const fs::path& root, const fs::path& path,
                                const AttemptIntent& intent, std::uint64_t budget) {
    json payload;
    payload["attempt_id"] = intent.attempt_id;
    payload["charter_revision"] = intent.charter_revision;
    payload["token_reserve"] = intent.token_reserve;
    payload["leg_id"] = intent.leg_id;
    payload["research_id"] = intent.research_id;
    const std::string body = envelope(std::move(payload));
    const bool room = fits_storage(root, intent.research_id, budget, body.size());
    if (!room)
        return DomainResult::refused("research storage budget is exhausted");
    const bool stored = commit_exclusive(path, body);
    if (!stored)
        return DomainResult::refused("research attempt cannot be reserved");
    return DomainResult::accepted();
}

bool within_budget(std::uint64_t spent, std::uint64_t reserve, std::uint64_t budget) {
    return reserve <= budget && spent <= budget - reserve;
}

AttemptReservation reservation_of(const ReservationFile& file) {
    AttemptReservation row;
    row.intent.research_id = file.payload.at("research_id").get<std::string>();
    row.intent.leg_id = file.payload.at("leg_id").get<std::string>();
    row.intent.attempt_id = file.payload.at("attempt_id").get<std::string>();
    row.intent.charter_revision = file.payload.at("charter_revision").get<std::uint32_t>();
    return row;
}

bool still_open(const fs::path& dir, const ReservationFile& file) {
    const std::string result = file.name.substr(0, file.name.size() - 5) + ".result.json";
    const bool settled = fs::is_regular_file(dir / result);
    return !settled;
}

} // namespace

AttemptLedger::AttemptLedger(std::filesystem::path root) : root_(std::move(root)) {}

DomainResult AttemptLedger::reserve(const ResearchSession& session, const AttemptIntent& intent,
                                    const std::vector<std::string>& completed_legs,
                                    std::optional<std::uint64_t> elapsed_seconds) const {
    const bool named = identified(intent.research_id, intent.attempt_id);
    if (!named)
        return DomainResult::invalid("research attempt id is invalid");
    if (!elapsed_seconds.has_value())
        return DomainResult::refused("research wall time is unknown");
    const std::uint64_t elapsed = *elapsed_seconds;
    if (elapsed > session.charter().limits.wall_seconds)
        return DomainResult::refused("research wall time is exhausted");
    const fs::path dir = root_ / intent.research_id / "attempts";
    const bool directory = agent::ensure_private_dir(dir.string());
    if (!directory)
        return DomainResult::refused("research attempt directory cannot be created");
    const auto admitted = static_cast<std::uint32_t>(open(intent.research_id).size());
    DomainResult decision = ResearchCoordinator{}.admit(session, intent, completed_legs, admitted);
    if (!decision.ok())
        return decision;
    const std::uint64_t spent = reserved_tokens(root_, intent.research_id);
    const bool affordable =
        within_budget(spent, intent.token_reserve, session.charter().limits.token_budget);
    if (!affordable)
        return DomainResult::refused("research token budget is exhausted");
    const std::uint32_t used = attempts_for_leg(root_, intent.research_id, intent.leg_id);
    if (used >= kMaxAttemptsPerLeg)
        return DomainResult::refused("research leg retry limit is reached");
    const fs::path path = attempt_file(root_, intent.research_id, intent.attempt_id, false);
    return commit_reservation(root_, path, intent, session.charter().limits.storage_bytes);
}

DomainResult AttemptLedger::settle(std::string_view research_id, std::string_view attempt_id,
                                   bool succeeded) const {
    const bool named = identified(research_id, attempt_id);
    if (!named)
        return DomainResult::invalid("research attempt id is invalid");
    const fs::path reserved = attempt_file(root_, research_id, attempt_id, false);
    const bool stored = fs::is_regular_file(reserved);
    if (!stored)
        return DomainResult::invalid("research attempt is missing");
    const fs::path result = attempt_file(root_, research_id, attempt_id, true);
    json payload;
    payload["attempt_id"] = std::string(attempt_id);
    payload["succeeded"] = succeeded;
    const bool written = commit_exclusive(result, envelope(std::move(payload)));
    if (!written)
        return DomainResult::refused("research attempt result cannot be stored");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::reconcile(std::string_view research_id,
                                      std::string_view attempt_id) const {
    const bool named = identified(research_id, attempt_id);
    if (!named)
        return DomainResult::invalid("research attempt id is invalid");
    const fs::path reserved = attempt_file(root_, research_id, attempt_id, false);
    const bool stored = fs::is_regular_file(reserved);
    if (!stored)
        return DomainResult::invalid("research attempt is missing");
    const fs::path result = attempt_file(root_, research_id, attempt_id, true);
    const bool known = fs::is_regular_file(result);
    if (!known)
        return DomainResult::refused("research attempt result is unknown");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::conclude(const ResearchSession& session) const {
    const std::optional<ResearchPlan> plan = session.plan();
    if (!plan.has_value())
        return DomainResult::refused("research is not executing");
    const bool executing_phase = session.phase() == ResearchPhase::Execute;
    if (!executing_phase)
        return DomainResult::refused("research is not executing");
    const bool pending = !open(session.charter().id).empty();
    if (pending)
        return DomainResult::refused("research attempt is still open");
    std::size_t index = 0;
    while (index < plan->legs.size()) {
        const ResearchLeg& leg = plan->legs[index];
        ++index;
        const bool settled = leg_settled(root_, session.charter().id, leg.id);
        if (!settled)
            return DomainResult::refused("research leg is not settled");
    }
    return DomainResult::accepted();
}

namespace {

enum class AttemptRead { NotReservation, Unreadable, Record };

AttemptRead read_attempt(const fs::path& dir, const fs::directory_entry& entry,
                         AttemptRecord& out) {
    if (!entry.is_regular_file())
        return AttemptRead::NotReservation;
    const std::string name = entry.path().filename().string();
    if (!json_name(name))
        return AttemptRead::NotReservation;
    if (result_name(name))
        return AttemptRead::NotReservation;
    const std::optional<json> payload = payload_of(entry.path());
    if (!payload)
        return AttemptRead::Unreadable;
    if (!payload->contains("leg_id"))
        return AttemptRead::Unreadable;
    if (!(*payload)["leg_id"].is_string())
        return AttemptRead::Unreadable;
    out.attempt_id = name.substr(0, name.size() - 5);
    out.leg_id = (*payload)["leg_id"].get<std::string>();
    out.charter_revision = payload->value("charter_revision", 0u);
    out.token_reserve = payload->value("token_reserve", std::uint64_t{0});
    const fs::path result = dir / (out.attempt_id + ".result.json");
    out.settled = fs::is_regular_file(result);
    if (!out.settled)
        return AttemptRead::Record;
    const std::optional<json> outcome = payload_of(result);
    if (!outcome)
        return AttemptRead::Unreadable;
    out.succeeded = outcome->value("succeeded", false);
    return AttemptRead::Record;
}

} // namespace

AttemptScan AttemptLedger::scan(std::string_view research_id) const {
    AttemptScan out;
    const DomainResult id = validate_research_id(research_id);
    if (!id.ok())
        return out;
    const fs::path dir = root_ / std::string(research_id) / "attempts";
    const std::vector<fs::directory_entry> entries = entries_in(dir);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        AttemptRecord record;
        const AttemptRead read = read_attempt(dir, entries[index], record);
        if (read == AttemptRead::Unreadable)
            ++out.unreadable;
        if (read == AttemptRead::Record)
            out.records.push_back(std::move(record));
    }
    std::sort(out.records.begin(), out.records.end(),
              [](const AttemptRecord& left, const AttemptRecord& right) {
                  return left.attempt_id < right.attempt_id;
              });
    return out;
}

std::vector<AttemptReservation> AttemptLedger::open(std::string_view research_id) const {
    std::vector<AttemptReservation> pending;
    const DomainResult id = validate_research_id(research_id);
    if (!id.ok())
        return pending;
    const fs::path dir = root_ / std::string(research_id) / "attempts";
    const std::vector<ReservationFile> files = reservations(dir);
    std::size_t index = 0;
    while (index < files.size()) {
        const ReservationFile& file = files[index];
        ++index;
        const bool open_attempt = still_open(dir, file);
        if (!open_attempt)
            continue;
        const bool named = file.payload.contains("research_id");
        if (!named)
            continue;
        pending.push_back(reservation_of(file));
    }
    return pending;
}

} // namespace agent::plugins::research
