#include "plugins/research/research_store.h"

#include "agent/private_file.h"
#include "agent/sha256.h"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <utility>

namespace agent::plugins::research {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr int kSchema = 1;

class WriterLock {
public:
    explicit WriterLock(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
        if (fd_ < 0)
            return;
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            busy_ = errno == EWOULDBLOCK || errno == EAGAIN;
            ::close(fd_);
            fd_ = -1;
        }
    }
    ~WriterLock() {
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
    }
    WriterLock(const WriterLock&) = delete;
    WriterLock& operator=(const WriterLock&) = delete;
    WriterLock(WriterLock&&) = delete;
    WriterLock& operator=(WriterLock&&) = delete;

    bool held() const noexcept { return fd_ >= 0; }
    bool busy() const noexcept { return busy_; }

private:
    int fd_ = -1;
    bool busy_ = false;
};

const char* state_name(ResearchState state) noexcept {
    switch (state) {
    case ResearchState::Draft:
        return "draft";
    case ResearchState::AwaitingCharterApproval:
        return "awaiting_charter_approval";
    case ResearchState::Active:
        return "active";
    case ResearchState::AwaitingDecision:
        return "awaiting_decision";
    case ResearchState::Paused:
        return "paused";
    case ResearchState::Interrupted:
        return "interrupted";
    case ResearchState::Completed:
        return "completed";
    case ResearchState::Failed:
        return "failed";
    case ResearchState::Cancelled:
        return "cancelled";
    }
    return "";
}

const char* phase_name(ResearchPhase phase) noexcept {
    switch (phase) {
    case ResearchPhase::Plan:
        return "plan";
    case ResearchPhase::Execute:
        return "execute";
    case ResearchPhase::Review:
        return "review";
    }
    return "";
}

bool named_state(const std::string& name, ResearchState& state) {
    if (name == "draft")
        return state = ResearchState::Draft, true;
    if (name == "awaiting_charter_approval")
        return state = ResearchState::AwaitingCharterApproval, true;
    if (name == "active")
        return state = ResearchState::Active, true;
    if (name == "awaiting_decision")
        return state = ResearchState::AwaitingDecision, true;
    if (name == "paused")
        return state = ResearchState::Paused, true;
    if (name == "interrupted")
        return state = ResearchState::Interrupted, true;
    if (name == "completed")
        return state = ResearchState::Completed, true;
    if (name == "failed")
        return state = ResearchState::Failed, true;
    if (name == "cancelled")
        return state = ResearchState::Cancelled, true;
    return false;
}

bool named_phase(const std::string& name, ResearchPhase& phase) {
    if (name == "plan")
        return phase = ResearchPhase::Plan, true;
    if (name == "execute")
        return phase = ResearchPhase::Execute, true;
    if (name == "review")
        return phase = ResearchPhase::Review, true;
    return false;
}

json limits_json(const ResourceLimits& limits) {
    return json{{"max_concurrent_legs", limits.max_concurrent_legs},
                {"max_legs", limits.max_legs},
                {"storage_bytes", limits.storage_bytes},
                {"token_budget", limits.token_budget},
                {"wall_seconds", limits.wall_seconds}};
}

json charter_json(const ResearchCharter& charter) {
    return json{{"baseline", charter.baseline},
                {"deliverables", charter.deliverables},
                {"evaluator", charter.evaluator},
                {"evidence_exclusion", charter.evidence_exclusion},
                {"evidence_inclusion", charter.evidence_inclusion},
                {"id", charter.id},
                {"limits", limits_json(charter.limits)},
                {"methodology", charter.methodology},
                {"objective", charter.objective},
                {"question", charter.question},
                {"revision", charter.revision},
                {"scope", charter.scope},
                {"stopping_criteria", charter.stopping_criteria}};
}

bool limits_from(const json& node, ResourceLimits& limits) {
    limits.max_concurrent_legs = node.at("max_concurrent_legs").get<std::uint32_t>();
    limits.max_legs = node.at("max_legs").get<std::uint32_t>();
    limits.storage_bytes = node.at("storage_bytes").get<std::uint64_t>();
    limits.token_budget = node.at("token_budget").get<std::uint64_t>();
    limits.wall_seconds = node.at("wall_seconds").get<std::uint64_t>();
    return validate_resource_limits(limits).ok();
}

bool charter_from(const json& node, ResearchCharter& charter) {
    charter.deliverables = node.at("deliverables").get<std::vector<std::string>>();
    charter.id = node.at("id").get<std::string>();
    charter.methodology = node.at("methodology").get<std::string>();
    charter.objective = node.at("objective").get<std::string>();
    charter.question = node.at("question").get<std::string>();
    charter.revision = node.at("revision").get<std::uint32_t>();
    charter.scope = node.at("scope").get<std::string>();
    charter.evidence_inclusion = node.at("evidence_inclusion").get<std::string>();
    charter.evidence_exclusion = node.at("evidence_exclusion").get<std::string>();
    charter.stopping_criteria = node.at("stopping_criteria").get<std::string>();
    charter.evaluator = node.at("evaluator").get<std::string>();
    charter.baseline = node.at("baseline").get<std::string>();
    return limits_from(node.at("limits"), charter.limits) && validate_charter(charter).ok();
}

json leg_json(const ResearchLeg& leg) {
    return json{{"depends_on", leg.depends_on}, {"id", leg.id}, {"strategy", leg.strategy}};
}

json plan_json(const ResearchPlan& plan) {
    json legs = json::array();
    for (const ResearchLeg& leg : plan.legs)
        legs.push_back(leg_json(leg));
    return json{{"base_charter_revision", plan.base_charter_revision},
                {"legs", std::move(legs)},
                {"revision", plan.revision}};
}

bool plan_from(const json& node, const ResearchCharter& charter, ResearchPlan& plan) {
    plan.base_charter_revision = node.at("base_charter_revision").get<std::uint32_t>();
    plan.revision = node.at("revision").get<std::uint32_t>();
    plan.legs.clear();
    for (const json& leg : node.at("legs")) {
        ResearchLeg parsed;
        parsed.depends_on = leg.at("depends_on").get<std::vector<std::string>>();
        parsed.id = leg.at("id").get<std::string>();
        parsed.strategy = leg.at("strategy").get<std::string>();
        plan.legs.push_back(std::move(parsed));
    }
    return validate_plan(plan, charter).ok();
}

json proposal_json(const ResearchProposal& proposal) {
    return json{{"base_charter_revision", proposal.base_charter_revision},
                {"charter", charter_json(proposal.charter)},
                {"revision", proposal.revision},
                {"summary", proposal.summary}};
}

json decision_json(const RecordedDecision& decision) {
    return json{{"accepted", decision.accepted},
                {"base_charter_revision", decision.base_charter_revision},
                {"proposal_revision", decision.proposal_revision},
                {"rationale", decision.rationale},
                {"resulting_charter_revision", decision.resulting_charter_revision}};
}

bool proposal_from(const json& node, ResearchProposal& proposal) {
    proposal.base_charter_revision = node.at("base_charter_revision").get<std::uint32_t>();
    proposal.revision = node.at("revision").get<std::uint32_t>();
    proposal.summary = node.at("summary").get<std::string>();
    return charter_from(node.at("charter"), proposal.charter);
}

bool decision_from(const json& node, RecordedDecision& decision) {
    decision.accepted = node.at("accepted").get<bool>();
    decision.base_charter_revision = node.at("base_charter_revision").get<std::uint32_t>();
    decision.proposal_revision = node.at("proposal_revision").get<std::uint32_t>();
    decision.rationale = node.at("rationale").get<std::string>();
    decision.resulting_charter_revision =
        node.at("resulting_charter_revision").get<std::uint32_t>();
    return true;
}

bool bound_approval(const json& node, const ResearchCharter& charter,
                    std::optional<CharterApproval>& approval) {
    if (node.is_null())
        return true;
    CharterApproval parsed;
    parsed.digest = node.at("digest").get<std::string>();
    parsed.revision = node.at("revision").get<std::uint32_t>();
    const std::string binding = node.at("content_sha256").get<std::string>();
    if (binding != charter_binding_sha256(charter) || parsed.digest != charter_digest(charter) ||
        parsed.revision != charter.revision)
        return false;
    approval = std::move(parsed);
    return true;
}

bool needs_approval(ResearchState state) noexcept {
    return state == ResearchState::Active || state == ResearchState::Paused ||
           state == ResearchState::Interrupted || state == ResearchState::AwaitingDecision ||
           state == ResearchState::Completed;
}

DomainResult check_shape(const ResearchSession& session) {
    if (session.state() == ResearchState::AwaitingDecision && !session.proposal().has_value())
        return DomainResult::invalid("a decision wait has no proposal");
    if (needs_approval(session.state()) && !session.approval().has_value())
        return DomainResult::invalid("research in this state has no charter approval");
    if (session.decisions().size() > kMaxDecisionHistory)
        return DomainResult::invalid("decision history exceeds 256");
    if (session.outcome_reason().size() > kMaxReasonBytes)
        return DomainResult::invalid("outcome reason exceeds 4096 bytes");
    return DomainResult::accepted();
}

bool escapes(const fs::path& root, const fs::path& file) {
    const fs::path relative = file.lexically_relative(root);
    return relative.empty() || *relative.begin() == "..";
}

DomainResult snapshot_file(const fs::path& root, std::string_view id, fs::path& file) {
    if (!validate_research_id(id).ok())
        return DomainResult::invalid("research id is not canonical");
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(root, ec)) || ec)
        return DomainResult::refused("research root is not a real directory");
    const fs::path resolved = fs::weakly_canonical(root, ec);
    if (ec || !fs::is_directory(resolved))
        return DomainResult::refused("research root is not a real directory");
    file = resolved / std::string(id) / kSnapshotName;
    if (escapes(resolved, file))
        return DomainResult::refused("research snapshot escapes its root");
    return DomainResult::accepted();
}

bool sync_directory(const fs::path& directory) {
    const int fd = ::open(directory.c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    return synced;
}

bool read_regular(const fs::path& path, std::string& bytes, std::string& error) {
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(path, ec))) {
        error = "research snapshot is a symlink";
        return false;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        error = "research snapshot cannot be read";
        return false;
    }
    char buffer[4096];
    while (bytes.size() <= kMaxSnapshotBytes) {
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n < 0) {
            ::close(fd);
            error = "research snapshot cannot be read";
            return false;
        }
        if (n == 0)
            break;
        bytes.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    if (bytes.size() > kMaxSnapshotBytes) {
        error = "research snapshot exceeds 4 MiB";
        return false;
    }
    return true;
}

} // namespace

const char* ResearchStore::resume_name(ResearchSession::ResumeKind kind) noexcept {
    switch (kind) {
    case ResearchSession::ResumeKind::ActivePhase:
        return "active_phase";
    case ResearchSession::ResumeKind::AwaitingDecision:
        return "awaiting_decision";
    case ResearchSession::ResumeKind::Paused:
        return "paused";
    }
    return "";
}

bool ResearchStore::named_resume(const std::string& name, ResearchSession::ResumeKind& kind) {
    if (name == "active_phase")
        kind = ResearchSession::ResumeKind::ActivePhase;
    else if (name == "awaiting_decision")
        kind = ResearchSession::ResumeKind::AwaitingDecision;
    else if (name == "paused")
        kind = ResearchSession::ResumeKind::Paused;
    else
        return false;
    return true;
}

std::string ResearchStore::encode(const ResearchSession& session) {
    json payload = {{"approval", nullptr},
                    {"charter", charter_json(session.charter_)},
                    {"decisions", json::array()},
                    {"outcome_reason", session.outcome_reason_},
                    {"paused_phase", phase_name(session.paused_phase_)},
                    {"phase", phase_name(session.phase_)},
                    {"plan", nullptr},
                    {"proposal", nullptr},
                    {"proposal_return_phase", phase_name(session.proposal_return_phase_)},
                    {"proposal_revision", session.proposal_revision_},
                    {"resume_kind", resume_name(session.resume_point_.kind)},
                    {"resume_phase", phase_name(session.resume_point_.phase)},
                    {"state", state_name(session.state_)}};
    if (session.approval_.has_value()) {
        payload["approval"] = json{{"content_sha256", charter_binding_sha256(session.charter_)},
                                   {"digest", session.approval_->digest},
                                   {"revision", session.approval_->revision}};
    }
    if (session.plan_.has_value())
        payload["plan"] = plan_json(*session.plan_);
    if (session.proposal_.has_value())
        payload["proposal"] = proposal_json(*session.proposal_);
    for (const RecordedDecision& decision : session.decisions_)
        payload["decisions"].push_back(decision_json(decision));
    const std::string body = payload.dump();
    json envelope = {
        {"checksum", agent::sha256_hex(body)}, {"payload", payload}, {"schema", kSchema}};
    return envelope.dump();
}

bool ResearchStore::fill_records(const json& payload, ResearchSession& session,
                                 DomainResult& error) {
    if (!charter_from(payload.at("charter"), session.charter_)) {
        error = DomainResult::invalid("research snapshot charter is invalid");
        return false;
    }
    if (!bound_approval(payload.at("approval"), session.charter_, session.approval_)) {
        error = DomainResult::invalid("research snapshot approval is not bound to the charter");
        return false;
    }
    if (!payload.at("plan").is_null()) {
        ResearchPlan plan;
        if (!plan_from(payload.at("plan"), session.charter_, plan)) {
            error = DomainResult::invalid("research snapshot plan is invalid");
            return false;
        }
        session.plan_ = std::move(plan);
    }
    if (!payload.at("proposal").is_null()) {
        ResearchProposal proposal;
        if (!proposal_from(payload.at("proposal"), proposal)) {
            error = DomainResult::invalid("research snapshot proposal is invalid");
            return false;
        }
        session.proposal_ = std::move(proposal);
    }
    for (const json& node : payload.at("decisions")) {
        RecordedDecision decision;
        decision_from(node, decision);
        session.decisions_.push_back(std::move(decision));
    }
    session.outcome_reason_ = payload.at("outcome_reason").get<std::string>();
    session.proposal_revision_ = payload.at("proposal_revision").get<std::uint32_t>();
    return true;
}

bool ResearchStore::fill_enums(const json& payload, ResearchSession& session) {
    if (!named_state(payload.at("state").get<std::string>(), session.state_))
        return false;
    if (!named_phase(payload.at("phase").get<std::string>(), session.phase_))
        return false;
    if (!named_phase(payload.at("paused_phase").get<std::string>(), session.paused_phase_))
        return false;
    if (!named_phase(payload.at("proposal_return_phase").get<std::string>(),
                     session.proposal_return_phase_))
        return false;
    if (!named_resume(payload.at("resume_kind").get<std::string>(), session.resume_point_.kind))
        return false;
    return named_phase(payload.at("resume_phase").get<std::string>(), session.resume_point_.phase);
}

StoredResearch ResearchStore::decode(const std::string& bytes) {
    StoredResearch stored;
    try {
        const json envelope = json::parse(bytes);
        if (envelope.at("schema").get<int>() != kSchema) {
            stored.result = DomainResult::invalid("research snapshot schema is not supported");
            return stored;
        }
        const json payload = envelope.at("payload");
        if (agent::sha256_hex(payload.dump()) != envelope.at("checksum").get<std::string>()) {
            stored.result = DomainResult::invalid("research snapshot checksum does not match");
            return stored;
        }
        ResearchSession session;
        if (!fill_records(payload, session, stored.result))
            return stored;
        if (!fill_enums(payload, session)) {
            stored.result = DomainResult::invalid("research snapshot has an unknown state");
            return stored;
        }
        if (planless_execution(session)) {
            stored.result = DomainResult::invalid("research execution has no plan");
            return stored;
        }
        stored.result = check_shape(session);
        if (stored.result.ok())
            stored.session = std::move(session);
        return stored;
    } catch (const json::exception&) {
        stored.result = DomainResult::invalid("research snapshot is malformed");
        return stored;
    }
}

bool ResearchStore::planless_execution(const ResearchSession& session) noexcept {
    if (session.plan_.has_value())
        return false;
    if (session.state_ == ResearchState::Active)
        return session.phase_ != ResearchPhase::Plan;
    if (session.state_ == ResearchState::Paused)
        return session.paused_phase_ != ResearchPhase::Plan;
    if (session.state_ == ResearchState::Completed)
        return true;
    if (session.state_ != ResearchState::Interrupted)
        return false;
    if (session.resume_point_.kind == ResearchSession::ResumeKind::AwaitingDecision)
        return false;
    return session.resume_point_.phase != ResearchPhase::Plan;
}

ResearchStore::ResearchStore(fs::path root, SnapshotFault fault)
    : root_(std::move(root)), fault_(fault) {}

DomainResult ResearchStore::save(const ResearchSession& session) const {
    fs::path file;
    DomainResult located = snapshot_file(root_, session.charter().id, file);
    if (!located.ok())
        return located;
    const std::string bytes = encode(session);
    if (bytes.size() > kMaxSnapshotBytes)
        return DomainResult::invalid("research snapshot exceeds 4 MiB");
    if (!agent::ensure_private_dir(file.parent_path().string()))
        return DomainResult::refused("research directory cannot be created");
    WriterLock lock((file.parent_path() / kWriterLockName).string());
    if (!lock.held())
        return DomainResult::refused(lock.busy() ? "research snapshot is locked"
                                                 : "research snapshot lock failed");
    if (fault_ == SnapshotFault::BeforeRename)
        return DomainResult::refused("research snapshot failed before rename");
    if (!agent::write_private_file(file.string(), bytes))
        return DomainResult::refused("research snapshot cannot be written");
    if (fault_ == SnapshotFault::AfterRename)
        return DomainResult::refused("research snapshot failed after rename");
    if (!sync_directory(file.parent_path()))
        return DomainResult::refused("research directory could not be synced");
    return DomainResult::accepted();
}

StoredResearch ResearchStore::load(std::string_view id) const {
    StoredResearch stored;
    fs::path file;
    stored.result = snapshot_file(root_, id, file);
    if (!stored.result.ok())
        return stored;
    std::error_code ec;
    if (!fs::exists(file, ec) || ec) {
        stored.result = DomainResult::invalid("research snapshot is missing");
        return stored;
    }
    WriterLock lock((file.parent_path() / kWriterLockName).string());
    if (!lock.held()) {
        stored.result = DomainResult::refused(lock.busy() ? "research snapshot is locked"
                                                          : "research snapshot lock failed");
        return stored;
    }
    std::string bytes;
    std::string error;
    if (!read_regular(file, bytes, error)) {
        stored.result = DomainResult::invalid(std::move(error));
        return stored;
    }
    stored = decode(bytes);
    if (stored.session.has_value() && stored.session->charter().id != id) {
        stored.session.reset();
        stored.result = DomainResult::invalid("research snapshot id does not match its directory");
    }
    return stored;
}

} // namespace agent::plugins::research
