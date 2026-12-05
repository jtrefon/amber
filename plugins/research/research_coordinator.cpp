#include "plugins/research/research_coordinator.h"

#include "agent/private_file.h"
#include "agent/sha256.h"
#include "plugins/research/research_files.h"

#include <nlohmann/json.hpp>

#include <cmath>

#include <fstream>
#include <iterator>
#include <limits>
#include <optional>

namespace agent::plugins::research {
namespace {

const ResearchLeg* find_leg(const ResearchPlan& plan, std::string_view id) {
    for (const ResearchLeg& leg : plan.legs) {
        if (leg.id == id)
            return &leg;
    }
    return nullptr;
}

bool dependency_done(const ResearchLeg& leg, const std::vector<std::string>& completed) {
    for (const std::string& needed : leg.depends_on) {
        bool done = false;
        for (const std::string& finished : completed)
            done = done || finished == needed;
        if (!done)
            return false;
    }
    return true;
}

bool executing(const ResearchSession& session) {
    const std::optional<ResearchPhase> phase = session.phase();
    return session.state() == ResearchState::Active && phase == ResearchPhase::Execute &&
           session.plan().has_value();
}

} // namespace

namespace {

std::filesystem::path canonical_path(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(path, ec);
    if (ec)
        return std::filesystem::absolute(path).lexically_normal();
    return resolved;
}

bool inside_path(const std::filesystem::path& root, const std::filesystem::path& path) {
    const std::filesystem::path relative =
        canonical_path(path).lexically_relative(canonical_path(root));
    if (relative.empty())
        return false;
    for (const std::filesystem::path& part : relative) {
        if (part == "..")
            return false;
    }
    return true;
}

} // namespace

MeasurementClass classify_measurement(double baseline, double candidate, double tolerance,
                                      bool higher_is_better) {
    const bool usable = std::isfinite(baseline) && std::isfinite(candidate) &&
                        std::isfinite(tolerance) && tolerance >= 0;
    if (!usable)
        return MeasurementClass::Invalid;
    const double delta = higher_is_better ? candidate - baseline : baseline - candidate;
    if (delta > tolerance)
        return MeasurementClass::Improvement;
    if (-delta > tolerance)
        return MeasurementClass::Regression;
    return MeasurementClass::Inconclusive;
}

DomainResult confine_candidate(const std::filesystem::path& worktree,
                               const std::filesystem::path& evaluator,
                               const std::filesystem::path& candidate) {
    const bool contained = inside_path(worktree, candidate) && !inside_path(evaluator, candidate);
    if (!contained)
        return DomainResult::refused("research candidate leaves its worktree");
    return DomainResult::accepted();
}

DomainResult ResearchCoordinator::admit(const ResearchSession& session, const AttemptIntent& intent,
                                        const std::vector<std::string>& completed_legs,
                                        std::uint32_t admitted) const {
    const DomainResult attempt = validate_research_id(intent.attempt_id);
    if (!attempt.ok())
        return attempt;
    if (intent.research_id != session.charter().id)
        return DomainResult::invalid("research id does not match the session");
    if (intent.charter_revision != session.charter().revision)
        return DomainResult::stale("charter revision does not match the session");
    if (!executing(session))
        return DomainResult::refused("research is not executing");
    const ResearchLeg* leg = find_leg(*session.plan(), intent.leg_id);
    if (leg == nullptr)
        return DomainResult::invalid("research leg is not in the plan");
    if (!dependency_done(*leg, completed_legs))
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
    return name.size() >= suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool json_name(std::string_view name) {
    constexpr std::string_view suffix = ".json";
    return name.size() > suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

fs::path attempt_file(const fs::path& root, std::string_view research_id,
                      std::string_view attempt_id, bool result) {
    std::string name(attempt_id);
    name += result ? ".result.json" : ".json";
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
    if (!in)
        return std::nullopt;
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    const json body = json::parse(bytes, nullptr, false);
    const bool shaped = body.is_object() && body.value("schema", 0) == kSchema &&
                        body.contains("checksum") && body["checksum"].is_string() &&
                        body.contains("payload") && body["payload"].is_object();
    if (!shaped)
        return std::nullopt;
    if (body["checksum"].get<std::string>() != agent::sha256_hex(body["payload"].dump()))
        return std::nullopt;
    return body["payload"];
}

bool identified(std::string_view research_id, std::string_view attempt_id) {
    return validate_research_id(research_id).ok() && validate_research_id(attempt_id).ok();
}

std::uint64_t reserved_tokens(const fs::path& root, std::string_view research_id) {
    std::uint64_t spent = 0;
    const fs::path dir = root / std::string(research_id) / "attempts";
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return spent;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!it->is_regular_file() || result_name(name) || !json_name(name))
            continue;
        const std::optional<json> payload = payload_of(it->path());
        const bool counted = payload && payload->contains("token_reserve") &&
                             (*payload)["token_reserve"].is_number_unsigned();
        if (!counted)
            continue;
        const auto tokens = (*payload)["token_reserve"].get<std::uint64_t>();
        spent = tokens > std::numeric_limits<std::uint64_t>::max() - spent
                    ? std::numeric_limits<std::uint64_t>::max()
                    : spent + tokens;
    }
    return spent;
}

std::uint32_t attempts_for_leg(const fs::path& root, std::string_view research_id,
                               std::string_view leg_id) {
    std::uint32_t count = 0;
    const fs::path dir = root / std::string(research_id) / "attempts";
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return count;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!it->is_regular_file() || result_name(name) || !json_name(name))
            continue;
        const std::optional<json> payload = payload_of(it->path());
        if (payload && payload->value("leg_id", std::string()) == leg_id)
            ++count;
    }
    return count;
}

bool leg_settled(const fs::path& root, std::string_view research_id, std::string_view leg_id) {
    const fs::path dir = root / std::string(research_id) / "attempts";
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return false;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!it->is_regular_file() || result_name(name) || !json_name(name))
            continue;
        const std::optional<json> payload = payload_of(it->path());
        if (!payload || payload->value("leg_id", std::string()) != leg_id)
            continue;
        const std::string result = name.substr(0, name.size() - 5) + ".result.json";
        if (fs::is_regular_file(dir / result))
            return true;
    }
    return false;
}

std::uint64_t directory_bytes(const fs::path& dir) {
    std::uint64_t total = 0;
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return total;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file())
            continue;
        std::error_code size_ec;
        const auto size = fs::file_size(it->path(), size_ec);
        if (size_ec)
            continue;
        const auto room = std::numeric_limits<std::uint64_t>::max() - total;
        total = size > room ? std::numeric_limits<std::uint64_t>::max() : total + size;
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
    if (!fits_storage(root, intent.research_id, budget, body.size()))
        return DomainResult::refused("research storage budget is exhausted");
    if (!commit_exclusive(path, body))
        return DomainResult::refused("research attempt cannot be reserved");
    return DomainResult::accepted();
}

bool within_budget(std::uint64_t spent, std::uint64_t reserve, std::uint64_t budget) {
    return reserve <= budget && spent <= budget - reserve;
}

void consider(const fs::directory_entry& entry, std::vector<AttemptReservation>& pending) {
    if (!entry.is_regular_file())
        return;
    const std::string name = entry.path().filename().string();
    if (result_name(name) || !json_name(name))
        return;
    const std::optional<json> payload = payload_of(entry.path());
    if (!payload)
        return;
    const std::string settled = name.substr(0, name.size() - 5) + ".result.json";
    if (fs::is_regular_file(entry.path().parent_path() / settled))
        return;
    try {
        AttemptReservation row;
        row.intent.research_id = payload->at("research_id").get<std::string>();
        row.intent.leg_id = payload->at("leg_id").get<std::string>();
        row.intent.attempt_id = payload->at("attempt_id").get<std::string>();
        row.intent.charter_revision = payload->at("charter_revision").get<std::uint32_t>();
        pending.push_back(std::move(row));
    } catch (const json::exception&) {
        return;
    }
}

} // namespace

AttemptLedger::AttemptLedger(std::filesystem::path root) : root_(std::move(root)) {}

DomainResult AttemptLedger::reserve(const ResearchSession& session, const AttemptIntent& intent,
                                    const std::vector<std::string>& completed_legs,
                                    std::optional<std::uint64_t> elapsed_seconds) const {
    if (!identified(intent.research_id, intent.attempt_id))
        return DomainResult::invalid("research attempt id is invalid");
    if (!elapsed_seconds.has_value())
        return DomainResult::refused("research wall time is unknown");
    if (*elapsed_seconds > session.charter().limits.wall_seconds)
        return DomainResult::refused("research wall time is exhausted");
    const fs::path dir = root_ / intent.research_id / "attempts";
    if (!agent::ensure_private_dir(dir.string()))
        return DomainResult::refused("research attempt directory cannot be created");
    const auto admitted = static_cast<std::uint32_t>(open(intent.research_id).size());
    const DomainResult decision =
        ResearchCoordinator{}.admit(session, intent, completed_legs, admitted);
    if (!decision.ok())
        return decision;
    const std::uint64_t spent = reserved_tokens(root_, intent.research_id);
    if (!within_budget(spent, intent.token_reserve, session.charter().limits.token_budget))
        return DomainResult::refused("research token budget is exhausted");
    const std::uint32_t used = attempts_for_leg(root_, intent.research_id, intent.leg_id);
    if (used >= kMaxAttemptsPerLeg)
        return DomainResult::refused("research leg retry limit is reached");
    const fs::path path = attempt_file(root_, intent.research_id, intent.attempt_id, false);
    if (fs::exists(path))
        return DomainResult::refused("research attempt is already reserved");
    return commit_reservation(root_, path, intent, session.charter().limits.storage_bytes);
}

DomainResult AttemptLedger::settle(std::string_view research_id, std::string_view attempt_id,
                                   bool succeeded) const {
    if (!identified(research_id, attempt_id))
        return DomainResult::invalid("research attempt id is invalid");
    const fs::path reserved = attempt_file(root_, research_id, attempt_id, false);
    std::error_code ec;
    if (!fs::is_regular_file(reserved, ec))
        return DomainResult::invalid("research attempt is missing");
    const fs::path result = attempt_file(root_, research_id, attempt_id, true);
    if (fs::exists(result))
        return DomainResult::refused("research attempt is already settled");
    json payload;
    payload["attempt_id"] = std::string(attempt_id);
    payload["succeeded"] = succeeded;
    if (!commit_exclusive(result, envelope(std::move(payload))))
        return DomainResult::refused("research attempt result cannot be stored");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::reconcile(std::string_view research_id,
                                      std::string_view attempt_id) const {
    if (!identified(research_id, attempt_id))
        return DomainResult::invalid("research attempt id is invalid");
    const fs::path reserved = attempt_file(root_, research_id, attempt_id, false);
    std::error_code ec;
    if (!fs::is_regular_file(reserved, ec))
        return DomainResult::invalid("research attempt is missing");
    const fs::path result = attempt_file(root_, research_id, attempt_id, true);
    if (!fs::is_regular_file(result, ec))
        return DomainResult::refused("research attempt result is unknown");
    return DomainResult::accepted();
}

DomainResult AttemptLedger::conclude(const ResearchSession& session) const {
    if (!executing(session))
        return DomainResult::refused("research is not executing");
    if (!open(session.charter().id).empty())
        return DomainResult::refused("research attempt is still open");
    for (const ResearchLeg& leg : session.plan()->legs) {
        if (!leg_settled(root_, session.charter().id, leg.id))
            return DomainResult::refused("research leg is not settled");
    }
    return DomainResult::accepted();
}

std::vector<AttemptReservation> AttemptLedger::open(std::string_view research_id) const {
    std::vector<AttemptReservation> pending;
    if (!validate_research_id(research_id).ok())
        return pending;
    const fs::path dir = root_ / std::string(research_id) / "attempts";
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return pending;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        consider(*it, pending);
    return pending;
}

} // namespace agent::plugins::research
