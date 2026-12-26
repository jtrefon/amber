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

// The CLI holds the same directory exclusively for the entire transaction.
struct Reader {
    explicit Reader(const fs::path& root)
        : fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {}
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() {
        if (fd >= 0)
            ::close(fd);
    }
    bool ready() const { return fd >= 0 && ::flock(fd, LOCK_SH | LOCK_NB) == 0; }
    int fd;
};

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
    Reader reader(root);
    if (reader.fd < 0)
        return result;
    const bool ready = reader.ready();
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
    screen.footer = "Esc back  r refresh  |  read only  |  Up/Down  PgUp/PgDn";
    Reader reader(root);
    if (!reader.ready())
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

ResearchWorkspace::ResearchWorkspace(fs::path root) : root_(std::move(root)) {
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
    switch (ch) {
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
    ScreenView view = detail_;
    view.rows.clear();
    for (const auto& row : detail_.rows) {
        for (const auto& part : text::wrap(row.text, std::max(1, size.w - 5)))
            view.rows.push_back({part, false, row.header});
    }
    view.first_row = offset_;
    auto painted = paint_work(view, size, -1);
    offset_ = view.first_row;
    return painted;
}
} // namespace tui
