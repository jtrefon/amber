#include "src/research_lock.h"
#include "agent/workspace.h"
#include "plugins/web/web_client.h"
#include "tui/research_workspace.h"
#include "plugins/research/research_view.h"
#include "plugins/research/research_files.h"
#include "plugins/research/research_store.h"
#include "tui/keys.h"
#include "tui/textutil.h"
#include <algorithm>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <unistd.h>

namespace tui {
namespace {
namespace fs = std::filesystem;
namespace res = agent::plugins::research;
using std::to_string;

bool real_study(const fs::path& root, const std::string& id) {
    std::error_code ec;
    return res::validate_research_id(id).ok() &&
           fs::is_directory(fs::symlink_status(root / id, ec));
}

std::string line(std::string value) {
    for (char& c : value) {
        if (static_cast<unsigned char>(c) < 32 || c == 127)
            c = ' ';
    }
    return value;
}

std::string phase(res::ResearchPhase value) {
    switch (value) {
    case res::ResearchPhase::Plan:
        return "plan";
    case res::ResearchPhase::Execute:
        return "execute";
    case res::ResearchPhase::Review:
        return "review";
    }
    return {};
}

std::string summary(const res::ResearchSession& session) {
    const auto status = session.status();
    std::string label = res::state_name(status.state);
    if (status.phase)
        label += " / " + phase(*status.phase);
    return label + "  rev " + to_string(status.charter_revision);
}

std::string preview(const std::string& value, std::size_t limit) {
    if (value.size() <= limit)
        return line(value);
    while (limit > 0 && (static_cast<unsigned char>(value[limit]) & 0xc0) == 0x80)
        --limit;
    return line(value.substr(0, limit)) + "...";
}

void budget(ScreenView& screen, const fs::path& root, const res::ResearchSession& session,
            const res::ResearchView& view) {
    const auto& status = view.status;
    const auto& limits = status.limits;
    const res::AttemptLedger ledger(root);
    auto& rows = screen.rows;
    rows.push_back({"Budget limits", false, true});
    const auto charge = view.unreadable_attempts ? std::string("unknown")
                                                 : to_string(ledger.charged_tokens(session));
    rows.push_back({"Tokens " + charge + " / " + to_string(limits.token_budget) +
                    " charged  |  open reservations " + to_string(view.budget.reserved_tokens)});
    std::string wall = "Wall limit " + to_string(limits.wall_seconds) + " s";
    if (status.phase == res::ResearchPhase::Execute ||
        status.resume_phase == res::ResearchPhase::Execute) {
        const auto elapsed = ledger.elapsed(session);
        if (elapsed)
            wall = "Wall " + to_string(*elapsed) + " / " + to_string(limits.wall_seconds) + " s";
        if (!elapsed || *elapsed >= limits.wall_seconds)
            wall += " - exhausted or unavailable";
    }
    rows.push_back({wall});
    auto used = res::storage_used(root / status.id, limits.storage_bytes);
    rows.push_back({"Storage " +
                    (used ? to_string(*used) : std::string("over limit or unavailable")) + " / " +
                    to_string(limits.storage_bytes) + " bytes"});
}

void progress(ScreenView& screen, const res::ResearchView& view) {
    const auto& limits = view.status.limits;
    auto& rows = screen.rows;
    const auto done = std::count_if(view.legs.begin(), view.legs.end(), [](const auto& leg) {
        return leg.state == res::LegState::Succeeded;
    });
    rows.push_back({"Progress " + to_string(done) + "/" + to_string(view.legs.size()) +
                        " legs  |  limit " + to_string(limits.max_legs),
                    false, true});
    for (const auto& leg : view.legs) {
        const std::string state =
            leg.open_attempt_id.empty() ? res::leg_state_name(leg.state) : "unsettled";
        rows.push_back({line(leg.id) + "  " + state + "  attempts " + to_string(leg.attempts)});
        if (!leg.open_attempt_id.empty())
            rows.push_back(
                {"Unsettled attempt " + line(leg.open_attempt_id) + " - reconcile before retry",
                 false, true});
    }
    if (view.status.phase == res::ResearchPhase::Execute && done > 0 &&
        static_cast<std::size_t>(done) == view.legs.size() && !view.unreadable_attempts &&
        !view.unreadable_evidence)
        rows.push_back({"Results settled - check CLI review for pending recovery", false, true});
    if (view.unreadable_attempts || view.unreadable_evidence)
        rows.push_back({"Unreadable records - attempts " + to_string(view.unreadable_attempts) +
                            ", evidence " + to_string(view.unreadable_evidence),
                        false, true});
}

void evidence(ScreenView& screen, const fs::path& root, const res::ResearchView& view) {
    auto& rows = screen.rows;
    rows.push_back({"Evidence (" + to_string(view.evidence_count) + ")", false, true});
    res::EvidenceLedger ledger(root);
    for (const auto& item : view.findings) {
        res::EvidenceRecord record;
        if (!ledger.get(view.status.id, item.id, record).ok()) {
            rows.push_back({line(item.id) + "  unreadable"});
            continue;
        }
        std::string label = line(item.id) + "  " + line(item.leg_id) + "  rev " +
                            to_string(record.charter_revision);
        if (item.access == res::EvidenceAccess::Unavailable)
            label += "  unavailable";
        if (item.contradicting)
            label += "  contradicts";
        rows.push_back({label});
        rows.push_back({"  " + line(record.publisher + " " + record.locator)});
        if (record.empirical)
            rows.push_back({"  Baseline " + line(record.empirical->baseline_revision) +
                            "  candidate " + line(record.empirical->candidate_revision)});
        if (!record.excerpt.empty())
            rows.push_back({"  Excerpt  " + preview(record.excerpt, 320)});
    }
    if (view.evidence_count > view.findings.size())
        rows.push_back({"Showing the latest " + to_string(view.findings.size()) + " records"});
}

void describe(ScreenView& screen, const fs::path& root, const res::ResearchSession& session) {
    const auto view =
        res::build_view(session, res::AttemptLedger(root), res::EvidenceLedger(root), 64);
    const auto& status = view.status;
    screen.header = summary(session) + "  |  " + line(session.charter().evaluator);
    auto& rows = screen.rows;
    rows.push_back({line(session.charter().question)});
    if (status.resume_phase)
        rows.push_back({"Resume phase  " + phase(*status.resume_phase)});
    if (status.proposal_revision)
        rows.push_back({"Pending proposal rev " + to_string(*status.proposal_revision) + "  " +
                        line(status.proposal_summary)});
    if (!status.outcome_reason.empty())
        rows.push_back({line(status.outcome_reason)});
    budget(screen, root, session, view);
    progress(screen, view);
    evidence(screen, root, view);
}
} // namespace

StudyRows research_studies(const fs::path& root) {
    StudyRows result;
    agent::research_host::StudyLock reader(root);
    if (!reader.opened())
        return result;
    const bool ready = reader.acquire(LOCK_SH);
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto id = it->path().filename().string();
        if (!real_study(root, id))
            continue;
        std::string label = "busy";
        if (ready) {
            auto stored = res::ResearchStore(root).inspect(id);
            label = stored.session ? summary(*stored.session) + "  " +
                                         preview(stored.session->charter().question, 160)
                                   : "unavailable";
        }
        result.emplace_back(id, std::string(id).append("  ").append(label));
    }
    std::sort(result.begin(), result.end());
    return result;
}

ScreenView research_detail(const fs::path& root, const std::string& id) try {
    ScreenView screen;
    screen.title = "Research / " + line(id);
    screen.footer = "v review  Esc back  r refresh  |  Up/Down  PgUp/PgDn";
    agent::research_host::StudyLock reader(root);
    if (!reader.acquire(LOCK_SH))
        screen.header = "Research busy or unavailable - refresh to retry";
    else if (!real_study(root, id))
        screen.header = "Study unavailable";
    else {
        const auto stored = res::ResearchStore(root).inspect(id);
        if (!stored.session)
            screen.header = "Unavailable - " + line(stored.result.reason);
        else
            describe(screen, root, *stored.session);
    }
    return screen;
} catch (const fs::filesystem_error&) {
    ScreenView screen;
    screen.title = "Research";
    screen.header = "Unreadable research store";
    screen.footer = "Esc back  r refresh";
    return screen;
}

PaintedScreen paint_work(ScreenView& view, Size size, int selected) {
    int height = std::max(1, size.h - 4);
    int end = std::max(0, static_cast<int>(view.rows.size()) - height);
    view.first_row = std::clamp(view.first_row, 0, end);
    if (selected >= 0)
        view.first_row = std::clamp(view.first_row, selected - height + 1, selected);
    view.scroll_up = view.first_row > 0;
    view.scroll_down = view.first_row < end;
    return paint_screen(view, size);
}

ResearchWorkspace::ResearchWorkspace(fs::path root)
    : ResearchWorkspace(std::move(root), agent::Workspace::project_root()) {}
ResearchWorkspace::ResearchWorkspace(fs::path root, std::string project)
    : root_(std::move(root)), project_(std::move(project)) {
    refresh();
}
void ResearchWorkspace::refresh() {
    if (opened())
        detail_ = research_detail(root_, id_);
    else
        studies_ = research_studies(root_);
}
void ResearchWorkspace::open(const std::string& id) {
    id_ = id;
    offset_ = 0;
    refresh();
}
bool ResearchWorkspace::key(int ch) {
    if (!opened())
        return false;
    if (pending_.valid() || (review_ && review_key(ch)))
        return true;
    switch (ch) {
    case 'v':
        begin_review();
        break;
    case 27:
        id_.clear();
        refresh();
        break;
    case 'r':
        refresh();
        break;
    case keys::kUp:
        --offset_;
        break;
    case keys::kDown:
        ++offset_;
        break;
    case keys::kPPage:
        offset_ -= 10;
        break;
    case keys::kNPage:
        offset_ += 10;
        break;
    case keys::kHome:
        offset_ = 0;
        break;
    case keys::kEnd:
        offset_ = std::numeric_limits<int>::max() / 2;
        break;
    default:
        break;
    }
    return true;
}
PaintedScreen ResearchWorkspace::paint(Size size) {
    poll();
    const auto& original = review_ ? review_->screen : detail_;
    ScreenView view = original;
    view.rows.clear();
    for (const auto& row : original.rows) {
        for (const auto& part : text::wrap(row.text, std::max(1, size.w - 5)))
            view.rows.push_back({part, false, row.header});
    }
    if (review_) {
        at_end_ = offset_ + std::max(1, size.h - 4) >= static_cast<int>(view.rows.size());
        view.footer = controls();
        if (mode_ == Mode::Reason) {
            view.show_filter = true;
            view.filter = reason_.substr(
                reason_.size() -
                std::min(reason_.size(), static_cast<std::size_t>(std::max(1, size.w - 7))));
            view.filter_cursor = static_cast<int>(view.filter.size());
        }
    }
    view.first_row = offset_;
    auto painted = paint_work(view, size, -1);
    offset_ = view.first_row;
    return painted;
}

void ResearchWorkspace::begin_review() {
    agent::ScopedProjectRoot scope(project_);
    review_ = inspect_review(root_, id_);
    offset_ = 0;
    mode_ = Mode::Review;
    accept_ = false;
    at_end_ = false;
    reason_.clear();
}

void ResearchWorkspace::edit_reason(int ch) {
    if (!review_)
        return;
    if (ch == 127 || ch == keys::kBackspace || ch == 8) {
        if (!reason_.empty())
            reason_.pop_back();
    } else if (ch == '\n' || ch == '\r' || ch == keys::kEnter) {
        if (reason_.find_first_not_of(' ') != std::string::npos) {
            review_->screen.rows.push_back({"Your reason  " + reason_});
            offset_ = std::numeric_limits<int>::max() / 2;
            mode_ = Mode::Confirm;
        }
    } else if (ch >= 32 && ch <= 126 && reason_.size() < res::kMaxReasonBytes) {
        reason_.push_back(static_cast<char>(ch));
    }
}

bool ResearchWorkspace::review_key(int ch) {
    if (ch == 27 || (ch == 'n' && mode_ == Mode::Confirm)) {
        review_.reset();
        offset_ = 0;
        refresh();
        return true;
    }
    if (mode_ == Mode::Reason) {
        edit_reason(ch);
        return true;
    }
    if (mode_ == Mode::Confirm) {
        if (ch == 'y')
            submit();
        return true;
    }
    if (ch == 'G') {
        offset_ = std::numeric_limits<int>::max() / 2;
        return true;
    }
    if (ch != 'a' && ch != 'd')
        return ch == 'v' || ch == 'r';
    choose(ch == 'a');
    return true;
}

void ResearchWorkspace::choose(bool accept) {
    if (!review_ || !at_end_ || review_->action == StudyAction::None)
        return;
    accept_ = accept;
    if (review_->action == StudyAction::Proposal)
        mode_ = Mode::Reason;
    else if (accept_)
        mode_ = Mode::Confirm;
    else {
        review_.reset();
        offset_ = 0;
        refresh();
    }
}

namespace {
std::string decision_name(StudyAction action, bool accept) {
    switch (action) {
    case StudyAction::Charter:
        return "Approve charter";
    case StudyAction::Proposal:
        return accept ? "Accept proposal" : "Reject proposal";
    case StudyAction::Read:
        return "Read once now";
    case StudyAction::Conclude:
        return "Conclude study";
    case StudyAction::Stop:
        return "Cancel study";
    case StudyAction::None:
        return {};
    }
    return {};
}
} // namespace

std::string ResearchWorkspace::controls() const {
    if (pending_.valid())
        return "Applying decision...";
    if (mode_ == Mode::Reason)
        return accept_ ? "Reason to accept   Enter continue   Esc cancel"
                       : "Reason to reject   Enter continue   Esc cancel";
    if (mode_ == Mode::Confirm) {
        const auto action = decision_name(review_->action, accept_);
        return action + "?  y confirm   n cancel";
    }
    if (review_->action == StudyAction::None)
        return "Esc back   Up/Down scroll";
    if (!at_end_)
        return "Scroll to review   G end   Esc back";
    if (review_->action == StudyAction::Proposal)
        return "a accept   d reject   Esc back";
    return "a " + decision_name(review_->action, true) + "   d decline   Esc back";
}

void ResearchWorkspace::submit() try {
    if (!review_)
        return;
    pending_ =
        std::async(std::launch::async, [root = root_, id = id_, project = project_,
                                        shown = *review_, accept = accept_, reason = reason_] {
            agent::ScopedProjectRoot scope(project);
            agent::plugins::web::CurlWebTransport web;
            return confirm_review(root, id, shown, accept, reason, web);
        });
} catch (const std::exception&) {
    review_.reset();
    offset_ = 0;
    detail_.header = "Decision could not start - review again";
}

void ResearchWorkspace::poll() {
    if (!pending_.valid() ||
        pending_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    std::string result;
    try {
        result = pending_.get();
    } catch (const std::exception&) {
        result = "Unknown outcome - refresh before retrying";
    }
    review_.reset();
    offset_ = 0;
    refresh();
    detail_.rows.insert(detail_.rows.begin(), {line(result), false, true});
}
} // namespace tui
