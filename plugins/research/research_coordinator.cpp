#include "plugins/research/research_coordinator.h"

#include "agent/private_file.h"
#include "agent/sha256.h"
#include "plugins/research/research_files.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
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

const char* attempt_outcome_name(AttemptOutcome outcome) noexcept {
    static constexpr const char* kNames[] = {"succeeded",   "failed",  "cancelled", "timed_out",
                                             "interrupted", "unknown", "refused"};
    return kNames[static_cast<std::size_t>(outcome)];
}

bool parse_attempt_outcome(std::string_view name, AttemptOutcome& out) noexcept {
    if (name == "succeeded")
        return out = AttemptOutcome::Succeeded, true;
    if (name == "failed")
        return out = AttemptOutcome::Failed, true;
    if (name == "cancelled")
        return out = AttemptOutcome::Cancelled, true;
    if (name == "timed_out")
        return out = AttemptOutcome::TimedOut, true;
    if (name == "interrupted")
        return out = AttemptOutcome::Interrupted, true;
    if (name == "unknown")
        return out = AttemptOutcome::Unknown, true;
    if (name == "refused")
        return out = AttemptOutcome::Refused, true;
    return false;
}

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

bool suffixed(std::string_view name, std::string_view suffix) {
    const bool long_enough = name.size() >= suffix.size();
    if (!long_enough)
        return false;
    return name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool result_name(std::string_view name) {
    return suffixed(name, ".result.json");
}
bool binding_name(std::string_view name) {
    return suffixed(name, ".binding.json");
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

fs::path binding_file(const fs::path& root, std::string_view research_id,
                      std::string_view attempt_id) {
    return root / std::string(research_id) / "attempts" /
           (std::string(attempt_id) + ".binding.json");
}

std::string envelope(json payload) {
    json body;
    body["schema"] = kSchema;
    body["checksum"] = agent::sha256_hex(payload.dump());
    body["payload"] = std::move(payload);
    return body.dump();
}

std::optional<json> payload_of(const fs::path& path) {
    const auto bytes = read_ledger_file(path);
    if (bytes.empty())
        return std::nullopt;
    const json body = json::parse(bytes, nullptr, false);
    const bool object = body.is_object();
    if (!object)
        return std::nullopt;
    const auto schema_field = body.find("schema");
    const auto end = body.end();
    if (schema_field == end || !schema_field->is_number_integer())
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
        const bool auxiliary = result_name(name) || binding_name(name);
        const bool json_file = json_name(name);
        const bool reservation = regular && !auxiliary && json_file;
        if (!reservation)
            continue;
        const std::optional<json> payload = payload_of(entry.path());
        if (!payload)
            continue;
        found.push_back(ReservationFile{entry.path(), name, *payload});
    }
    return found;
}

std::string attempt_id_of(const std::string& reservation_name) {
    constexpr std::size_t kSuffix = 5; // ".json"
    return reservation_name.substr(0, reservation_name.size() - kSuffix);
}

std::uint64_t add_charge(std::uint64_t total, std::uint64_t extra) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    return extra > max - total ? max : total + extra;
}

std::optional<std::uint64_t> observed_charge(const json& result) {
    const bool known = result.value("usage_known", false);
    if (!known)
        return std::nullopt;
    const auto prompt = result.find("prompt_tokens");
    const auto completion = result.find("completion_tokens");
    if (prompt == result.end() || completion == result.end())
        return std::nullopt;
    if (!prompt->is_number_unsigned() || !completion->is_number_unsigned())
        return std::nullopt;
    return add_charge(prompt->get<std::uint64_t>(), completion->get<std::uint64_t>());
}

std::uint64_t reservation_charge(const fs::path& dir, const ReservationFile& file) {
    const auto result = payload_of(dir / (attempt_id_of(file.name) + ".result.json"));
    if (result) {
        const std::optional<std::uint64_t> observed = observed_charge(*result);
        if (observed.has_value())
            return *observed;
    }
    if (!file.payload.contains("leg_id"))
        return 0;
    const auto reserve = file.payload.find("token_reserve");
    const auto end = file.payload.end();
    if (reserve == end || !reserve->is_number_unsigned())
        return std::numeric_limits<std::uint64_t>::max();
    return reserve->get<std::uint64_t>();
}

std::uint64_t reserved_tokens(const fs::path& root, std::string_view research_id) {
    const fs::path dir = root / std::string(research_id) / "attempts";
    const std::vector<ReservationFile> files = reservations(dir);
    std::uint64_t spent = 0;
    std::size_t index = 0;
    while (index < files.size()) {
        spent = add_charge(spent, reservation_charge(dir, files[index]));
        ++index;
    }
    return spent;
}

bool leg_nonretryable(const fs::path& root, std::string_view research_id, std::string_view leg_id) {
    const fs::path dir = root / std::string(research_id) / "attempts";
    const std::vector<ReservationFile> files = reservations(dir);
    return std::any_of(files.begin(), files.end(), [&](const ReservationFile& file) {
        const bool same_leg = file.payload.value("leg_id", std::string()) == leg_id;
        if (!same_leg)
            return false;
        const auto result = payload_of(dir / (attempt_id_of(file.name) + ".result.json"));
        if (!result)
            return false;
        return !result->value("succeeded", false) && !result->value("retryable", true);
    });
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
        if (!same_leg)
            return false;
        return fs::is_regular_file(dir / (attempt_id_of(file.name) + ".result.json"));
    });
}

class AdmissionLock {
public:
    explicit AdmissionLock(const fs::path& dir)
        : fd_(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW)) {}
    ~AdmissionLock() {
        if (fd_ >= 0)
            ::close(fd_);
    }
    AdmissionLock(const AdmissionLock&) = delete;
    AdmissionLock& operator=(const AdmissionLock&) = delete;
    bool acquire() const { return fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0; }

private:
    int fd_;
};

std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::optional<std::uint64_t> clock_elapsed(const fs::path& file, const ResearchCharter& charter) {
    std::error_code ec;
    const auto status = fs::symlink_status(file, ec);
    if (!fs::is_regular_file(status))
        return std::nullopt;
    const auto size = fs::file_size(file, ec);
    if (size > 1024)
        return std::nullopt;
    const auto clock = payload_of(file);
    if (!clock || !clock->contains("started") || !clock->at("started").is_number_unsigned())
        return std::nullopt;
    const auto start = clock->at("started").get<std::int64_t>();
    const auto now = now_ms();
    const auto id = clock->find("id");
    const auto end = clock->end();
    if (id == end)
        return std::nullopt;
    const auto expected = json(charter.id);
    if (*id != expected)
        return std::nullopt;
    if (start <= 0 || now < start)
        return std::nullopt;
    return static_cast<std::uint64_t>((now - start) / 1000);
}

DomainResult commit_reservation(const fs::path& root, const fs::path& path,
                                const AttemptIntent& intent, std::uint64_t budget) {
    json payload;
    payload["attempt_id"] = intent.attempt_id;
    payload["charter_revision"] = intent.charter_revision;
    payload["owner_id"] = intent.owner_id;
    payload["token_reserve"] = intent.token_reserve;
    payload["storage_bytes"] = budget;
    payload["leg_id"] = intent.leg_id;
    payload["research_id"] = intent.research_id;
    const std::string body = envelope(std::move(payload));
    const bool room = fits_storage(root / intent.research_id, budget, body.size());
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
    row.intent.research_id = file.payload.value("research_id", std::string());
    row.intent.leg_id = file.payload.value("leg_id", std::string());
    row.intent.attempt_id = file.payload.value("attempt_id", std::string());
    row.intent.charter_revision = file.payload.value("charter_revision", std::uint32_t{0});
    row.intent.token_reserve = file.payload.value("token_reserve", std::uint64_t{0});
    row.intent.owner_id = file.payload.value("owner_id", std::string());
    return row;
}

bool still_open(const fs::path& dir, const ReservationFile& file) {
    const bool settled = fs::is_regular_file(dir / (attempt_id_of(file.name) + ".result.json"));
    return !settled;
}

json result_payload(std::string_view attempt_id, AttemptOutcome outcome,
                    const AttemptAccounting& accounting) {
    json payload;
    payload["attempt_id"] = std::string(attempt_id);
    payload["succeeded"] = outcome == AttemptOutcome::Succeeded;
    payload["outcome"] = attempt_outcome_name(outcome);
    payload["retryable"] = accounting.retryable;
    payload["task_id"] = accounting.task_id;
    payload["usage_known"] = accounting.usage_known;
    payload["prompt_tokens"] = accounting.prompt_tokens;
    payload["completion_tokens"] = accounting.completion_tokens;
    payload["artifact_path"] = accounting.artifact_path;
    payload["reason"] = accounting.reason;
    payload["summary"] = accounting.summary;
    return payload;
}

bool has_control_or_empty(std::string_view text, std::size_t cap) {
    if (text.empty() || text.size() > cap)
        return true;
    return std::any_of(text.begin(), text.end(),
                       [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool ensure_clock(const AttemptLedger& ledger, const ResearchSession& session,
                  const fs::path& dir) {
    if (ledger.time_available(session))
        return true;
    // In-memory coordinator fixtures have no service to start their clock.
    const auto snapshot = dir.parent_path() / "snapshot.json";
    if (fs::exists(snapshot))
        return false;
    const auto prior = reservations(dir);
    if (!prior.empty())
        return false;
    return ledger.start_budget(session).ok();
}

bool publish_attempt(const fs::path& reserved, const fs::path& path, const std::string& bytes) {
    const auto intent = payload_of(reserved);
    if (!intent || !intent->contains("storage_bytes") ||
        !intent->at("storage_bytes").is_number_unsigned())
        return false;
    const auto budget = intent->at("storage_bytes").get<std::uint64_t>();
    const auto study = reserved.parent_path().parent_path();
    return fits_storage(study, budget, bytes.size()) && commit_exclusive(path, bytes);
}

bool same_binding_payload(const json& payload, std::string_view task_id,
                          std::string_view owner_id) {
    if (payload.value("task_id", std::string()) != task_id)
        return false;
    return payload.value("owner_id", std::string()) == owner_id;
}

} // namespace

AttemptLedger::AttemptLedger(std::filesystem::path root) : root_(std::move(root)) {}

DomainResult AttemptLedger::start_budget(const ResearchSession& session) const {
    const auto& charter = session.charter();
    const auto file = root_ / charter.id / ".wall";
    if (fs::exists(file))
        return time_available(session)
                   ? DomainResult::accepted()
                   : DomainResult::refused("research clock is invalid or expired");
    const auto body = envelope({{"id", charter.id}, {"started", now_ms()}});
    const auto study = file.parent_path();
    if (!fits_storage(study, charter.limits.storage_bytes, body.size()) ||
        !commit_exclusive(file, body))
        return DomainResult::refused("cannot persist research clock");
    return DomainResult::accepted();
}

std::optional<std::uint64_t> AttemptLedger::elapsed(const ResearchSession& session) const {
    return clock_elapsed(root_ / session.charter().id / ".wall", session.charter());
}

std::uint64_t AttemptLedger::charged_tokens(const ResearchSession& session) const {
    return reserved_tokens(root_, session.charter().id);
}

bool AttemptLedger::time_available(const ResearchSession& session) const {
    const auto seconds = elapsed(session);
    return seconds && *seconds < session.charter().limits.wall_seconds;
}

DomainResult AttemptLedger::reserve(const ResearchSession& session, const AttemptIntent& intent,
                                    const std::vector<std::string>& completed_legs,
                                    std::optional<std::uint64_t> elapsed_seconds) const {
    const bool named = identified(intent.research_id, intent.attempt_id);
    if (!named)
        return DomainResult::invalid("research attempt id is invalid");
    if (!elapsed_seconds.has_value())
        return DomainResult::refused("research wall time is unknown");
    const std::uint64_t elapsed = *elapsed_seconds;
    if (elapsed >= session.charter().limits.wall_seconds)
        return DomainResult::refused("research wall time is exhausted");
    const fs::path dir = root_ / intent.research_id / "attempts";
    const bool directory = agent::ensure_private_dir(dir.string());
    if (!directory)
        return DomainResult::refused("research attempt directory cannot be created");
    AdmissionLock lock(dir);
    if (!lock.acquire())
        return DomainResult::refused("research admission is busy");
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
    if (leg_nonretryable(root_, intent.research_id, intent.leg_id))
        return DomainResult::refused("research leg has a nonretryable failure");
    if (!ensure_clock(*this, session, dir))
        return DomainResult::refused("research wall time is exhausted or unavailable");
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
    if (fs::is_regular_file(result))
        return DomainResult::refused("research attempt result cannot be stored");
    AttemptAccounting accounting;
    if (!succeeded)
        accounting.reason = "research attempt failed";
    const AttemptOutcome outcome = succeeded ? AttemptOutcome::Succeeded : AttemptOutcome::Failed;
    const bool written = publish_attempt(reserved, result,
                                         envelope(result_payload(attempt_id, outcome, accounting)));
    if (!written)
        return DomainResult::refused("research attempt result cannot be stored");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::settle_attempt(std::string_view research_id,
                                           std::string_view attempt_id, AttemptOutcome outcome,
                                           const AttemptAccounting& accounting) const {
    const bool named = identified(research_id, attempt_id);
    if (!named)
        return DomainResult::invalid("research attempt id is invalid");
    const fs::path reserved = attempt_file(root_, research_id, attempt_id, false);
    if (!fs::is_regular_file(reserved))
        return DomainResult::invalid("research attempt is missing");
    const fs::path result = attempt_file(root_, research_id, attempt_id, true);
    if (fs::is_regular_file(result)) {
        const std::optional<json> existing = payload_of(result);
        if (!existing)
            return DomainResult::refused("research attempt result cannot be read");
        if (existing->value("outcome", std::string()) != attempt_outcome_name(outcome))
            return DomainResult::refused("research attempt result already exists");
        if (existing->value("task_id", std::string()) != accounting.task_id)
            return DomainResult::refused("research attempt result already exists");
        return DomainResult::accepted();
    }
    const bool written = publish_attempt(reserved, result,
                                         envelope(result_payload(attempt_id, outcome, accounting)));
    if (!written)
        return DomainResult::refused("research attempt result cannot be stored");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::bind(std::string_view research_id, std::string_view attempt_id,
                                 std::string_view task_id, std::string_view owner_id) const {
    if (!identified(research_id, attempt_id))
        return DomainResult::invalid("research attempt id is invalid");
    if (has_control_or_empty(task_id, 256) || has_control_or_empty(owner_id, 256))
        return DomainResult::invalid("research task binding id is invalid");
    const std::optional<json> reservation =
        payload_of(attempt_file(root_, research_id, attempt_id, false));
    if (!reservation)
        return DomainResult::invalid("research attempt is missing");
    if (fs::is_regular_file(attempt_file(root_, research_id, attempt_id, true)))
        return DomainResult::refused("research attempt is already settled");
    const fs::path path = binding_file(root_, research_id, attempt_id);
    if (fs::is_regular_file(path)) {
        const std::optional<json> existing = payload_of(path);
        if (!existing)
            return DomainResult::refused("research task binding cannot be read");
        if (same_binding_payload(*existing, task_id, owner_id))
            return DomainResult::accepted();
        return DomainResult::refused("research attempt already has a different task binding");
    }
    json payload;
    payload["research_id"] = std::string(research_id);
    payload["attempt_id"] = std::string(attempt_id);
    payload["leg_id"] = reservation->value("leg_id", std::string());
    payload["charter_revision"] = reservation->value("charter_revision", std::uint32_t{0});
    payload["task_id"] = std::string(task_id);
    payload["owner_id"] = std::string(owner_id);
    if (!publish_attempt(attempt_file(root_, research_id, attempt_id, false), path,
                         envelope(std::move(payload))))
        return DomainResult::refused("research task binding cannot be stored");
    return DomainResult::accepted();
}

std::optional<AttemptBinding> AttemptLedger::binding(std::string_view research_id,
                                                     std::string_view attempt_id) const {
    if (!identified(research_id, attempt_id))
        return std::nullopt;
    const std::optional<json> payload = payload_of(binding_file(root_, research_id, attempt_id));
    if (!payload)
        return std::nullopt;
    if (payload->value("research_id", std::string()) != research_id)
        return std::nullopt;
    if (payload->value("attempt_id", std::string()) != attempt_id)
        return std::nullopt;
    AttemptBinding out;
    out.research_id = std::string(research_id);
    out.attempt_id = std::string(attempt_id);
    out.leg_id = payload->value("leg_id", std::string());
    out.charter_revision = payload->value("charter_revision", std::uint32_t{0});
    out.task_id = payload->value("task_id", std::string());
    out.owner_id = payload->value("owner_id", std::string());
    if (out.task_id.empty() || out.owner_id.empty() || out.leg_id.empty())
        return std::nullopt;
    return out;
}

std::optional<AttemptReservation> AttemptLedger::reservation(std::string_view research_id,
                                                             std::string_view attempt_id) const {
    if (!identified(research_id, attempt_id))
        return std::nullopt;
    const fs::path dir = root_ / std::string(research_id) / "attempts";
    const std::optional<json> payload =
        payload_of(attempt_file(root_, research_id, attempt_id, false));
    if (!payload)
        return std::nullopt;
    if (payload->value("research_id", std::string()) != research_id)
        return std::nullopt;
    if (payload->value("attempt_id", std::string()) != attempt_id)
        return std::nullopt;
    AttemptReservation out;
    out.intent.research_id = std::string(research_id);
    out.intent.attempt_id = std::string(attempt_id);
    out.intent.leg_id = payload->value("leg_id", std::string());
    out.intent.charter_revision = payload->value("charter_revision", std::uint32_t{0});
    out.intent.token_reserve = payload->value("token_reserve", std::uint64_t{0});
    out.intent.owner_id = payload->value("owner_id", std::string());
    if (out.intent.leg_id.empty())
        return std::nullopt;
    const std::optional<json> result = payload_of(dir / (std::string(attempt_id) + ".result.json"));
    if (!result)
        return out;
    out.settled = true;
    out.succeeded = result->value("succeeded", false);
    return out;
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

AttemptRead read_attempt_outcome(const fs::path& result, AttemptRecord& out) {
    const std::optional<json> outcome = payload_of(result);
    if (!outcome)
        return AttemptRead::Unreadable;
    out.succeeded = outcome->value("succeeded", false);
    out.outcome = out.succeeded ? AttemptOutcome::Succeeded : AttemptOutcome::Failed;
    const std::string outcome_name = outcome->value("outcome", std::string());
    if (!outcome_name.empty() && !parse_attempt_outcome(outcome_name, out.outcome))
        return AttemptRead::Unreadable;
    out.succeeded = out.outcome == AttemptOutcome::Succeeded;
    out.retryable = outcome->value("retryable", true);
    out.task_id = outcome->value("task_id", std::string());
    out.usage_known = outcome->value("usage_known", false);
    out.prompt_tokens = outcome->value("prompt_tokens", std::uint64_t{0});
    out.completion_tokens = outcome->value("completion_tokens", std::uint64_t{0});
    out.artifact_path = outcome->value("artifact_path", std::string());
    out.reason = outcome->value("reason", std::string());
    out.summary = outcome->value("summary", std::string());
    return AttemptRead::Record;
}

AttemptRead read_attempt(const fs::path& dir, const fs::directory_entry& entry,
                         AttemptRecord& out) {
    if (!entry.is_regular_file())
        return AttemptRead::NotReservation;
    const std::string name = entry.path().filename().string();
    if (!json_name(name))
        return AttemptRead::NotReservation;
    if (result_name(name) || binding_name(name))
        return AttemptRead::NotReservation;
    const std::optional<json> payload = payload_of(entry.path());
    if (!payload || !payload->contains("leg_id") || !(*payload)["leg_id"].is_string())
        return AttemptRead::Unreadable;
    out.attempt_id = attempt_id_of(name);
    out.leg_id = (*payload)["leg_id"].get<std::string>();
    out.owner_id = payload->value("owner_id", std::string());
    out.charter_revision = payload->value("charter_revision", 0u);
    out.token_reserve = payload->value("token_reserve", std::uint64_t{0});
    const fs::path result = dir / (out.attempt_id + ".result.json");
    out.settled = fs::is_regular_file(result);
    return out.settled ? read_attempt_outcome(result, out) : AttemptRead::Record;
}

} // namespace

AttemptScan AttemptLedger::scan(std::string_view research_id) const {
    AttemptScan out;
    const DomainResult id = validate_research_id(research_id);
    if (!id.ok())
        return out;
    const fs::path dir = root_ / std::string(research_id) / "attempts";
    const std::vector<fs::directory_entry> entries = entries_in(dir);
    for (const fs::directory_entry& entry : entries) {
        AttemptRecord record;
        const AttemptRead read = read_attempt(dir, entry, record);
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
