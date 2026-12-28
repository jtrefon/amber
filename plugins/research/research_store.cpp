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
    WriterLock(const std::string& path, bool observing) {
        fd_ = ::open(path.c_str(), O_NOFOLLOW | (observing ? O_RDONLY : O_RDWR | O_CREAT), 0600);
        if (fd_ < 0)
            return;
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            // EAGAIN and EWOULDBLOCK are the same value on the hosts we build.
            busy_ = errno == EWOULDBLOCK;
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
    static constexpr const char* kNames[] = {
        "draft",     "awaiting_charter_approval",
        "active",    "awaiting_decision",
        "paused",    "interrupted",
        "completed", "failed",
        "cancelled",
    };
    static_assert(static_cast<unsigned>(ResearchState::Cancelled) + 1 ==
                      sizeof(kNames) / sizeof(kNames[0]),
                  "state_name covers every ResearchState");
    return kNames[static_cast<unsigned>(state)];
}

const char* phase_name(ResearchPhase phase) noexcept {
    static constexpr const char* kNames[] = {"plan", "execute", "review"};
    static_assert(static_cast<unsigned>(ResearchPhase::Review) + 1 ==
                      sizeof(kNames) / sizeof(kNames[0]),
                  "phase_name covers every ResearchPhase");
    return kNames[static_cast<unsigned>(phase)];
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
    json node;
    node["max_concurrent_legs"] = limits.max_concurrent_legs;
    node["max_legs"] = limits.max_legs;
    node["storage_bytes"] = limits.storage_bytes;
    node["token_budget"] = limits.token_budget;
    node["wall_seconds"] = limits.wall_seconds;
    return node;
}

json charter_json(const ResearchCharter& charter) {
    json node;
    node["baseline"] = charter.baseline;
    node["deliverables"] = charter.deliverables;
    node["evaluator"] = charter.evaluator;
    node["evidence_exclusion"] = charter.evidence_exclusion;
    node["evidence_inclusion"] = charter.evidence_inclusion;
    node["id"] = charter.id;
    node["limits"] = limits_json(charter.limits);
    node["methodology"] = charter.methodology;
    node["objective"] = charter.objective;
    node["question"] = charter.question;
    node["revision"] = charter.revision;
    node["scope"] = charter.scope;
    node["stopping_criteria"] = charter.stopping_criteria;
    return node;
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
    if (!limits_from(node.at("limits"), charter.limits))
        return false;
    return validate_charter(charter).ok();
}

json leg_json(const ResearchLeg& leg) {
    return json{{"depends_on", leg.depends_on}, {"id", leg.id}, {"strategy", leg.strategy}};
}

json plan_json(const ResearchPlan& plan) {
    json legs = json::array();
    for (const ResearchLeg& leg : plan.legs)
        legs.push_back(leg_json(leg));
    json node;
    node["base_charter_revision"] = plan.base_charter_revision;
    node["legs"] = std::move(legs);
    node["revision"] = plan.revision;
    return node;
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
    json node;
    node["base_charter_revision"] = proposal.base_charter_revision;
    node["charter"] = charter_json(proposal.charter);
    node["revision"] = proposal.revision;
    node["summary"] = proposal.summary;
    node["impact"] = proposal.impact;
    node["alternatives"] = proposal.alternatives;
    node["objections"] = proposal.objections;
    return node;
}

json decision_json(const RecordedDecision& decision) {
    json node;
    node["accepted"] = decision.accepted;
    node["base_charter_revision"] = decision.base_charter_revision;
    node["proposal_revision"] = decision.proposal_revision;
    node["rationale"] = decision.rationale;
    node["resulting_charter_revision"] = decision.resulting_charter_revision;
    return node;
}

bool advisory_from(const json& node, const char* key, std::vector<std::string>& into) {
    const auto it = node.find(key);
    if (it == node.end())
        return true; // snapshots written before the advisory payload existed
    if (!it->is_array())
        return false;
    for (const auto& item : *it) {
        if (!item.is_string())
            return false;
        into.push_back(item.get<std::string>());
    }
    return true;
}

bool proposal_from(const json& node, ResearchProposal& proposal) {
    proposal.base_charter_revision = node.at("base_charter_revision").get<std::uint32_t>();
    proposal.revision = node.at("revision").get<std::uint32_t>();
    proposal.summary = node.at("summary").get<std::string>();
    proposal.impact = node.value("impact", std::string{});
    if (!advisory_from(node, "alternatives", proposal.alternatives))
        return false;
    if (!advisory_from(node, "objections", proposal.objections))
        return false;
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
    const bool sha_matches = binding == charter_binding_sha256(charter);
    const bool digest_matches = parsed.digest == charter_digest(charter);
    const bool revision_matches = parsed.revision == charter.revision;
    if (!sha_matches || !digest_matches || !revision_matches)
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

DomainResult snapshot_file(const fs::path& root, std::string_view id, fs::path& file) {
    if (!validate_research_id(id).ok())
        return DomainResult::invalid("research id is not canonical");
    std::error_code ec;
    const fs::file_status root_status = fs::symlink_status(root, ec);
    if (ec)
        return DomainResult::refused("research root is not a real directory");
    if (fs::is_symlink(root_status))
        return DomainResult::refused("research root is not a real directory");
    const fs::path resolved = fs::weakly_canonical(root, ec);
    const bool directory = fs::is_directory(resolved);
    if (!directory)
        return DomainResult::refused("research root is not a real directory");
    file = resolved / std::string(id) / kSnapshotName;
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
    const fs::file_status status = fs::symlink_status(path, ec);
    if (fs::is_symlink(status)) {
        error = "research snapshot is a symlink";
        return false;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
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
    static constexpr const char* kNames[] = {"active_phase", "awaiting_decision", "paused"};
    static_assert(static_cast<unsigned>(ResearchSession::ResumeKind::Paused) + 1 ==
                      sizeof(kNames) / sizeof(kNames[0]),
                  "resume_name covers every ResumeKind");
    return kNames[static_cast<unsigned>(kind)];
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
    json payload;
    payload["approval"] = nullptr;
    payload["charter"] = charter_json(session.charter_);
    payload["decisions"] = json::array();
    payload["outcome_reason"] = session.outcome_reason_;
    payload["paused_phase"] = phase_name(session.paused_phase_);
    payload["phase"] = phase_name(session.phase_);
    payload["plan"] = nullptr;
    payload["proposal"] = nullptr;
    payload["proposal_return_phase"] = phase_name(session.proposal_return_phase_);
    payload["proposal_revision"] = session.proposal_revision_;
    payload["resume_kind"] = resume_name(session.resume_point_.kind);
    payload["resume_phase"] = phase_name(session.resume_point_.phase);
    payload["state"] = state_name(session.state_);
    if (session.approval_.has_value()) {
        json approval;
        approval["content_sha256"] = charter_binding_sha256(session.charter_);
        approval["digest"] = session.approval_->digest;
        approval["revision"] = session.approval_->revision;
        payload["approval"] = std::move(approval);
    }
    if (session.plan_.has_value())
        payload["plan"] = plan_json(*session.plan_);
    if (session.proposal_.has_value())
        payload["proposal"] = proposal_json(*session.proposal_);
    for (const RecordedDecision& decision : session.decisions_)
        payload["decisions"].push_back(decision_json(decision));
    const std::string body = payload.dump();
    json envelope;
    envelope["checksum"] = agent::sha256_hex(body);
    envelope["payload"] = payload;
    envelope["schema"] = kSchema;
    return envelope.dump();
}

bool ResearchStore::fill_records(const json& payload, ResearchSession& session,
                                 DomainResult& error) {
    const bool charter_ok = charter_from(payload.at("charter"), session.charter_);
    if (!charter_ok) {
        error = DomainResult::invalid("research snapshot charter is invalid");
        return false;
    }
    const bool approval_ok =
        bound_approval(payload.at("approval"), session.charter_, session.approval_);
    if (!approval_ok) {
        error = DomainResult::invalid("research snapshot approval is not bound to the charter");
        return false;
    }
    if (!payload.at("plan").is_null()) {
        ResearchPlan plan;
        const bool plan_ok = plan_from(payload.at("plan"), session.charter_, plan);
        if (!plan_ok) {
            error = DomainResult::invalid("research snapshot plan is invalid");
            return false;
        }
        session.plan_ = std::move(plan);
    }
    if (!payload.at("proposal").is_null()) {
        ResearchProposal proposal;
        const bool proposal_ok = proposal_from(payload.at("proposal"), proposal);
        if (!proposal_ok) {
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
    const std::string state = payload.at("state").get<std::string>();
    const bool known_state = named_state(state, session.state_);
    if (!known_state)
        return false;
    const std::string phase = payload.at("phase").get<std::string>();
    const bool known_phase = named_phase(phase, session.phase_);
    if (!known_phase)
        return false;
    const std::string paused = payload.at("paused_phase").get<std::string>();
    const bool known_paused = named_phase(paused, session.paused_phase_);
    if (!known_paused)
        return false;
    const std::string proposal_return = payload.at("proposal_return_phase").get<std::string>();
    const bool known_return = named_phase(proposal_return, session.proposal_return_phase_);
    if (!known_return)
        return false;
    const std::string resume = payload.at("resume_kind").get<std::string>();
    const bool known_resume = named_resume(resume, session.resume_point_.kind);
    if (!known_resume)
        return false;
    const std::string resume_phase = payload.at("resume_phase").get<std::string>();
    const bool known_resume_phase = named_phase(resume_phase, session.resume_point_.phase);
    return known_resume_phase;
}

StoredResearch ResearchStore::decode(const std::string& bytes) {
    StoredResearch stored;
    try {
        const json envelope = json::parse(bytes);
        const int schema = envelope.at("schema").get<int>();
        if (schema != kSchema) {
            stored.result = DomainResult::invalid("research snapshot schema is not supported");
            return stored;
        }
        const json payload = envelope.at("payload");
        const std::string checksum = envelope.at("checksum").get<std::string>();
        const std::string actual = agent::sha256_hex(payload.dump());
        if (actual != checksum) {
            stored.result = DomainResult::invalid("research snapshot checksum does not match");
            return stored;
        }
        ResearchSession session;
        const bool records = fill_records(payload, session, stored.result);
        if (!records)
            return stored;
        const bool enums = fill_enums(payload, session);
        if (!enums) {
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
    const bool directory = agent::ensure_private_dir(file.parent_path().string());
    if (!directory)
        return DomainResult::refused("research directory cannot be created");
    WriterLock lock((file.parent_path() / kWriterLockName).string(), false);
    const bool held = lock.held();
    if (!held) {
        const char* reason =
            lock.busy() ? "research snapshot is locked" : "research snapshot lock failed";
        return DomainResult::refused(reason);
    }
    if (fault_ == SnapshotFault::BeforeRename)
        return DomainResult::refused("research snapshot failed before rename");
    const bool written = agent::write_private_file(file.string(), bytes);
    if (!written)
        return DomainResult::refused("research snapshot cannot be written");
    if (fault_ == SnapshotFault::AfterRename)
        return DomainResult::refused("research snapshot failed after rename");
    const bool synced = sync_directory(file.parent_path());
    if (!synced)
        return DomainResult::refused("research directory could not be synced");
    return DomainResult::accepted();
}

StoredResearch ResearchStore::load(std::string_view id) const {
    return load_snapshot(id, false);
}

StoredResearch ResearchStore::inspect(std::string_view id) const {
    return load_snapshot(id, true);
}

StoredResearch ResearchStore::load_snapshot(std::string_view id, bool observing) const {
    StoredResearch stored;
    fs::path file;
    stored.result = snapshot_file(root_, id, file);
    if (!stored.result.ok())
        return stored;
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(file, ec);
    const bool missing = status.type() == fs::file_type::not_found;
    if (missing) {
        stored.result = DomainResult::invalid("research snapshot is missing");
        return stored;
    }
    WriterLock lock((file.parent_path() / kWriterLockName).string(), observing);
    const bool held = lock.held();
    if (!held) {
        const char* reason =
            lock.busy() ? "research snapshot is locked" : "research snapshot lock failed";
        stored.result = DomainResult::refused(reason);
        return stored;
    }
    std::string bytes;
    std::string error;
    const bool readable = read_regular(file, bytes, error);
    if (!readable) {
        stored.result = DomainResult::invalid(std::move(error));
        return stored;
    }
    stored = decode(bytes);
    const bool loaded = stored.session.has_value();
    if (loaded && stored.session->charter().id != id) {
        stored.session.reset();
        stored.result = DomainResult::invalid("research snapshot id does not match its directory");
    }
    return stored;
}

} // namespace agent::plugins::research
