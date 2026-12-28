#include "src/research_lock.h"
#include "tui/research_review.h"
#include "agent/plugin_runtime.h"
#include "agent/sha256.h"
#include "agent/workspace.h"
#include "src/research_access.h"
#include "plugins/web/web_client.h"
#include <sys/file.h>

namespace tui {
namespace {
namespace res = agent::plugins::research;
namespace host = agent::research_host;
namespace fs = std::filesystem;
using Json = nlohmann::json;
using std::to_string;

struct Pending {
    StudyReview shown;
    std::string token;
    host::Grant grant;
    std::uint32_t revision = 0;

    void row(const std::string& label, const std::string& value) {
        if (!value.empty())
            shown.screen.rows.push_back({label + "  " + Json(value).dump(-1, ' ', true)});
    }
    void list(const std::string& label, const std::vector<std::string>& values) {
        for (const auto& item : values)
            row(label, item);
    }
    void heading(const std::string& text) { shown.screen.rows.push_back({text, false, true}); }
};

void scope_rows(Pending& p, const res::ResearchCharter& charter) {
    if (charter.evaluator != "observation-v1") {
        p.row("Scope", charter.scope);
        return;
    }
    const auto scope = Json::parse(charter.scope);
    p.row("Workspace fingerprint", scope.at("workspace").get<std::string>());
    p.row("Support", scope.at("support").get<std::string>());
    p.row("Contradict", scope.at("contradict").get<std::string>());
    p.heading("Sources in order - each needs its own grant");
    for (const auto& item : scope.at("sources")) {
        const auto kind = item.at(0).get<res::SourceKind>();
        const std::string type = kind == res::SourceKind::Mcp   ? "MCP"
                                 : kind == res::SourceKind::Web ? "Web"
                                                                : "Local";
        p.row(type + " publisher", item.at(2).get<std::string>());
        p.row("Server", item.at(3).get<std::string>());
        p.row("Destination", item.at(1).get<std::string>());
    }
}

void charter_rows(Pending& p, const res::ResearchCharter& charter) {
    p.heading("Charter revision " + to_string(charter.revision));
    p.row("Question", charter.question);
    p.row("Objective", charter.objective);
    p.row("Method", charter.methodology);
    scope_rows(p, charter);
    p.row("Include", charter.evidence_inclusion);
    p.row("Exclude", charter.evidence_exclusion);
    p.row("Stop when", charter.stopping_criteria);
    p.row("Baseline", charter.baseline);
    p.row("Evaluator", charter.evaluator);
    p.list("Deliverable", charter.deliverables);
    const auto& limits = charter.limits;
    p.heading("Limits");
    p.shown.screen.rows.push_back({to_string(limits.token_budget) + " tokens   " +
                                   to_string(limits.wall_seconds) + " s   " +
                                   to_string(limits.storage_bytes) + " bytes"});
    p.shown.screen.rows.push_back({to_string(limits.max_legs) + " legs   " +
                                   to_string(limits.max_concurrent_legs) + " concurrent"});
    p.row("Digest", res::charter_digest(charter));
}

void proposal_rows(Pending& p, const res::ResearchProposal& proposal) {
    p.revision = proposal.revision;
    p.shown.action = StudyAction::Proposal;
    p.shown.screen.title = "Review proposal " + to_string(proposal.revision);
    p.row("Change", proposal.summary);
    p.row("Impact", proposal.impact);
    p.list("Alternative", proposal.alternatives);
    p.list("Objection", proposal.objections);
    p.heading("Proposed replacement");
    charter_rows(p, proposal.charter);
    p.heading("Accepting resets the plan and requires fresh charter approval.");
}

void source_rows(Pending& p, const res::ObservationSource& source) {
    p.shown.screen.title = "Authorize source";
    p.shown.action = StudyAction::Read;
    p.row("Publisher", source.publisher);
    switch (source.kind) {
    case res::SourceKind::Local:
        p.grant.local = source.locator;
        p.row("Local path", source.locator);
        break;
    case res::SourceKind::Web:
        p.grant.web = source.locator;
        p.row("HTTPS URL", source.locator);
        break;
    case res::SourceKind::Mcp:
        p.grant.server = source.server;
        p.grant.resource = source.locator;
        p.row("MCP server", source.server);
        p.row("Resource URI", source.locator);
        break;
    }
    p.heading("One read now. Only authorize a free source. A failed read can spend an attempt.");
}

void decision_rows(Pending& p, const res::ResearchSession& session,
                   const res::ResearchReview& review) {
    p.token = review.token;
    p.row("Question", session.charter().question);
    p.row("Evaluator", session.charter().evaluator);
    p.row("Recommendation", review.reason);
    p.row("Uncertainty", review.uncertainty);
    p.list("Evidence", review.evidence);
    p.list("Counterevidence", review.counterevidence);
    p.list("Gap", review.gaps);
    p.list("Alternative", review.alternatives);
    switch (review.action) {
    case res::ReviewAction::Continue: {
        auto source = host::next_source(session, review);
        if (source)
            source_rows(p, *source);
        else
            p.heading("Continue execution or recovery from the CLI.");
        break;
    }
    case res::ReviewAction::Pivot:
    case res::ReviewAction::Replan:
        p.heading("Revise the study with CLI followup before deciding.");
        break;
    case res::ReviewAction::Conclude:
        p.shown.action = StudyAction::Conclude;
        p.heading("Conclude this study with the reviewed outcome.");
        break;
    case res::ReviewAction::Stop:
        p.shown.action = StudyAction::Stop;
        p.heading("Stop and cancel this study.");
        break;
    }
}

Pending unavailable(const std::string& message) {
    Pending p;
    p.shown.screen.title = "Research review";
    p.shown.screen.header = message;
    return p;
}

Pending prepare(res::ResearchService& service, const res::ResearchSession& s) {
    Pending p;
    auto& screen = p.shown.screen;
    const auto& charter = s.charter();
    screen.title = "Decision review";
    screen.header = charter.id + "  |  current revision " + to_string(charter.revision);
    p.row("Project", agent::Workspace::workspace_root());
    if (s.state() == res::ResearchState::AwaitingCharterApproval) {
        p.shown.action = StudyAction::Charter;
        screen.title = "Approve charter";
        p.revision = charter.revision;
        p.token = s.digest();
        charter_rows(p, charter);
        p.heading("Approval permits planning only. No execution or source access.");
    } else if (s.state() == res::ResearchState::AwaitingDecision && s.proposal()) {
        charter_rows(p, charter);
        proposal_rows(p, *s.proposal());
    } else if (auto review = service.review(charter.id)) {
        decision_rows(p, s, *review);
    } else {
        p.heading("No verified decision available. Check phase, attempts and evidence.");
    }
    Json binding = Json::array({screen.header, s.digest(), p.shown.action, p.token, p.revision});
    for (const auto& row : screen.rows)
        binding.push_back(row.text);
    p.shown.binding = agent::sha256_hex(binding.dump());
    return p;
}

Pending current(const fs::path& root, const std::string& id, res::ResearchService& service) {
    if (!res::validate_research_id(id).ok() || !fs::is_directory(fs::symlink_status(root / id)))
        return unavailable("Study unavailable");
    const auto stored = res::ResearchStore(root).inspect(id);
    if (!stored.session)
        return unavailable("Snapshot unavailable");
    if (!agent::bundled_plugin_enabled("research"))
        return unavailable("Research disabled");
    return prepare(service, *stored.session);
}

std::string apply(res::ResearchService& service, const std::string& id, const Pending& p,
                  bool accept, const std::string& reason, agent::plugins::web::WebTransport& web) {
    res::DomainResult result;
    std::string message;
    if (!accept && p.shown.action != StudyAction::Proposal)
        return "No change";
    switch (p.shown.action) {
    case StudyAction::Charter:
        result = service.approve(id, {p.revision, p.token});
        message = "Charter approved";
        break;
    case StudyAction::Proposal:
        result = service.decide(id, {p.revision, accept, reason});
        message = accept ? "Proposal accepted - review revised charter" : "Proposal rejected";
        break;
    case StudyAction::Read:
        result = host::step(service, id, p.token, p.grant, web);
        message = "Read attempted - inspect evidence";
        break;
    case StudyAction::Conclude:
    case StudyAction::Stop:
        result = service.act(id, p.token, {});
        message = p.shown.action == StudyAction::Conclude ? "Study concluded" : "Study stopped";
        break;
    case StudyAction::None:
        return "No action available";
    }
    return result.ok() ? message : "Refused - " + result.reason;
}
} // namespace

StudyReview inspect_review(const fs::path& root, const std::string& id) {
    try {
        host::StudyLock lock(root);
        if (!lock.acquire(LOCK_SH))
            return unavailable("Store busy or unavailable").shown;
        res::ResearchService service(root);
        return current(root, id, service).shown;
    } catch (const std::exception&) {
        return unavailable("Review unavailable").shown;
    }
}

std::string confirm_review(const fs::path& root, const std::string& id, const StudyReview& shown,
                           bool accept, const std::string& reason,
                           agent::plugins::web::WebTransport& web) {
    try {
        host::StudyLock lock(root);
        if (!lock.acquire(LOCK_EX))
            return "Store busy or unavailable - review again";
        res::ResearchService service(root);
        const auto fresh = current(root, id, service);
        if (shown.action == StudyAction::None || fresh.shown.action != shown.action ||
            fresh.shown.binding != shown.binding)
            return "Review changed or unavailable - review again";
        return apply(service, id, fresh, accept, reason, web);
    } catch (const std::exception&) {
        return "Unable to verify result - refresh before retrying";
    }
}
} // namespace tui
