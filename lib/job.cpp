
#include "agent/job.h"

#include "agent/process.h"
#include "agent/workspace.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <sstream>

namespace agent {

std::unique_ptr<Job> Job::start(const Start& options) {
    // Private constructor, so make_unique cannot reach it (it gained that support
    // only with C++20 deducing-this). The marker must be on this line: it is
    // matched per line, not per comment block.
    auto job = std::unique_ptr<Job>(new Job); // hygiene-allow: private ctor
    job->id_ = options.id;
    job->command_ = options.command;
    job->cwd_ = options.cwd;
    job->hard_timeout_s_ = options.hard_timeout_s;
    job->idle_timeout_s_ = options.idle_timeout_s;
    job->start_ = std::chrono::steady_clock::now();
    job->last_output_ = job->start_;
    job->on_complete_ = options.on_complete;
    if (!job->begin(*options.err))
        return nullptr;
    return job;
}

std::unique_ptr<Job> Job::start(const std::string& id, const std::string& command,
                                const std::string& cwd, long hard_timeout_s, long idle_timeout_s,
                                std::string& err) {
    return start(Start{id, command, cwd, hard_timeout_s, idle_timeout_s, &err, {}});
}

void Job::set_origin(JobOrigin origin) {
    std::scoped_lock lk(mtx_);
    owner_id_ = std::move(origin.owner_id);
    label_ = origin.label.empty() ? command_ : std::move(origin.label);
}

// Non-static half of start(): spawn the process and launch the reader thread.
bool Job::begin(std::string& err) {
    int fd = -1;
    std::string spawn_err;
    pid_t pid = spawn_shell(command_, cwd_, fd, spawn_err);
    if (pid < 0) {
        err = spawn_err.empty() ? "spawn failed" : spawn_err;
        set_state(JobState::Failed);
        return false;
    }
    pid_ = pid;
    (void)setpgid(pid, pid); // race-free with the child's own setpgid(0, 0)
    read_fd_ = fd;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    set_state(JobState::Running);
    reader_ = std::thread([this] { reader_loop(); });
    return true;
}

Job::~Job() {
    if (reader_.joinable()) {
        kill_process_group(pid_);
        reader_.join();
    }
}

JobInfo Job::info() const {
    std::scoped_lock lk(mtx_);
    JobInfo i;
    i.id = id_;
    i.owner_id = owner_id_;
    i.label = label_;
    i.command = command_;
    i.pid = static_cast<int>(pid_);
    i.state = state_;
    i.exit_code = exit_code_;
    i.bytes = output_.size();
    i.truncated = truncated_;
    i.seconds_since_start = sec_since(start_);
    i.seconds_since_output = sec_since(last_output_);
    i.remaining_idle_s =
        (idle_timeout_s_ > 0) ? std::max(0L, idle_timeout_s_ - sec_since(last_output_)) : -1;
    i.remaining_hard_s =
        (hard_timeout_s_ > 0) ? std::max(0L, hard_timeout_s_ - sec_since(start_)) : -1;
    return i;
}

bool Job::is_done() const {
    std::scoped_lock lk(mtx_);
    return state_ == JobState::Done || state_ == JobState::Killed || state_ == JobState::Failed;
}

int Job::exit_code() const {
    std::scoped_lock lk(mtx_);
    return exit_code_;
}

std::string Job::read_delta() {
    std::scoped_lock lk(mtx_);
    if (read_cursor_ >= output_.size())
        return "";
    std::string delta = output_.substr(read_cursor_);
    read_cursor_ = output_.size();
    return delta;
}

std::string Job::output() const {
    std::scoped_lock lk(mtx_);
    return output_;
}

void Job::kill() {
    if (!begin_kill())
        return;
    if (reader_.joinable())
        reader_.join();
}

// Kill-once state transition: exactly one caller signals the process group
// and flips the latch (two concurrent kill() calls must not both reach
// reader_.join(), which is UB). The exit code and state are NOT touched here:
// the reader thread owns them in finalize() once the child is reaped, so no
// consumer can observe Killed with a stale exit code.
bool Job::begin_kill() {
    std::scoped_lock lk(mtx_);
    if (kill_done_)
        return false;
    bool was_running = (state_ == JobState::Running || state_ == JobState::Starting);
    if (was_running)
        kill_process_group(pid_);
    kill_done_ = true;
    return true;
}

// Single writer of the terminal (exit_code, state) pair, under one lock:
// the exit code is finalized BEFORE the state becomes observable, so a
// poller that sees Done/Killed always reads the real exit code.
void Job::finalize(int status, bool reaped, bool killed) {
    std::scoped_lock lk(mtx_);
    if (reaped) {
        if (WIFEXITED(status))
            exit_code_ = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            exit_code_ = 128 + WTERMSIG(status);
    } else {
        exit_code_ = -1; // kill landed but the child could not be reaped
    }
    if (state_ == JobState::Running || state_ == JobState::Starting)
        state_ = killed ? JobState::Killed : JobState::Done;
}

bool Job::check_timeouts() {
    if (is_done())
        return false;
    long idle = (idle_timeout_s_ > 0) ? idle_timeout_s_ - sec_since(last_output_) : 1 << 30;
    long hard = (hard_timeout_s_ > 0) ? hard_timeout_s_ - sec_since(start_) : 1 << 30;
    if (idle <= 0 || hard <= 0) {
        kill();
        return true;
    }
    return false;
}

// EOF on the output pipe: wait the grace period for the child to exit on
// its own; a daemon that merely closed stdout is still alive — terminate and
// reap its group so no unreaped child is ever marked Done (an orphan would
// never be reaped and would zombie once it finally exits).
void Job::reap_after_eof() {
    int status = 0;
    pid_t w = waitpid(pid_, &status, WNOHANG);
    for (int i = 0; w != pid_ && i < kEofReapGraceMs / 50; ++i) {
        if (kill_done_.load())
            break;
        usleep(50000);
        w = waitpid(pid_, &status, WNOHANG);
    }
    if (w != pid_) {
        begin_kill(); // signals the group (no-op if kill() already did)
        for (int i = 0; w != pid_ && i < 100; ++i) {
            usleep(20000);
            w = waitpid(pid_, &status, WNOHANG);
        }
    } else if (!kill_done_.load()) {
        // The shell exited on its own; reap any same-group descendants so a
        // background child cannot survive the job that spawned it.
        kill_process_group(pid_);
    }
    finalize(status, w == pid_, kill_done_.load());
}

void Job::append_output(const char* data, std::size_t n, bool touch) {
    std::scoped_lock lk(mtx_);
    if (output_.size() < kCap)
        output_.append(data, n);
    else if (!truncated_)
        truncated_ = true;
    if (touch)
        last_output_ = std::chrono::steady_clock::now();
}

void Job::reader_loop() {
    std::array<char, 4096> buf{};
    while (true) {
        ssize_t n = read(read_fd_, buf.data(), buf.size());
        if (n > 0) {
            append_output(buf.data(), static_cast<std::size_t>(n), /*touch=*/true);
            continue;
        }
        if (n == 0) { // EOF: the child closed the pipe.
            reap_after_eof();
            break;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            break;
        // No data yet: has the child exited? If so, drain remaining then stop.
        int status = 0;
        pid_t w = waitpid(pid_, &status, WNOHANG);
        if (w == pid_) {
            // Drain any final buffered bytes before publishing the outcome.
            ssize_t drained = 0;
            while ((drained = read(read_fd_, buf.data(), buf.size())) > 0)
                append_output(buf.data(), static_cast<std::size_t>(drained), /*touch=*/false);
            if (!kill_done_.load())
                kill_process_group(pid_);
            finalize(status, true, kill_done_.load());
            break;
        }
        usleep(20000);
    }
    close(read_fd_);
    read_fd_ = -1;
    {
        std::scoped_lock lk(mtx_);
        if (state_ == JobState::Running || state_ == JobState::Starting)
            state_ = JobState::Done;
    }
    if (on_complete_)
        on_complete_(info());
}

void Job::set_state(JobState s) {
    std::scoped_lock lk(mtx_);
    state_ = s;
}

long Job::sec_since(const std::chrono::steady_clock::time_point& tp) const {
    auto d = std::chrono::steady_clock::now() - tp;
    return static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(d).count());
}

// ---- JobService -----------------------------------------------------------

std::string JobService::start(const std::string& command, const std::string& cwd,
                              long hard_timeout_s, long idle_timeout_s, JobOrigin origin,
                              Job::Completion on_complete) {
    // Confine the working directory to the workspace: an unconfined cwd would
    // let the model root a background shell anywhere on disk.
    std::string dir = cwd.empty() ? Workspace::workspace_root() : cwd;
    std::string confined, err;
    if (!Workspace::confine(dir, confined, err))
        return ""; // empty id = error
    dir = confined;
    std::string id = std::to_string(++counter_);
    std::string spawn_err;
    auto job = Job::start(Job::Start{id, command, dir, hard_timeout_s, idle_timeout_s, &spawn_err,
                                     std::move(on_complete)});
    if (!job)
        return ""; // spawn failed; empty id signals error
    job->set_origin(std::move(origin));
    std::scoped_lock lk(mtx_);
    jobs_[id] = std::move(job);
    return id;
}

bool JobService::stop(const std::string& id) {
    std::shared_ptr<Job> job;
    {
        std::scoped_lock lk(mtx_);
        auto it = jobs_.find(id);
        if (it == jobs_.end())
            return false;
        job = it->second;
        jobs_.erase(it);
    }
    job->kill();
    return true;
}

void JobService::check_timeouts() {
    // Shared references: a concurrent stop() must not destroy a job while it
    // is being inspected after the lock is released.
    std::vector<std::shared_ptr<Job>> running;
    {
        std::scoped_lock lk(mtx_);
        for (auto& kv : jobs_)
            if (!kv.second->is_done())
                running.push_back(kv.second);
    }
    for (const auto& j : running)
        j->check_timeouts();
}

std::shared_ptr<Job> JobService::get(const std::string& id) {
    std::scoped_lock lk(mtx_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? nullptr : it->second;
}

std::string JobService::read_delta(const std::string& id) {
    std::scoped_lock lk(mtx_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? "" : it->second->read_delta();
}

std::string JobService::output(const std::string& id) const {
    std::scoped_lock lk(mtx_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? "" : it->second->output();
}

int JobService::exit_code(const std::string& id) const {
    std::scoped_lock lk(mtx_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? -1 : it->second->exit_code();
}

std::vector<JobInfo> JobService::list() const {
    std::vector<JobInfo> out;
    std::scoped_lock lk(mtx_);
    out.reserve(jobs_.size());
    for (auto& kv : jobs_)
        out.push_back(kv.second->info());
    return out;
}

int JobService::running_count() const {
    std::scoped_lock lk(mtx_);
    int n = 0;
    for (auto& kv : jobs_)
        if (!kv.second->is_done())
            ++n;
    return n;
}

int JobService::min_timeout_remaining() const {
    std::scoped_lock lk(mtx_);
    int best = -1;
    for (auto& kv : jobs_) {
        const Job* j = kv.second.get();
        if (j->is_done())
            continue;
        JobInfo i = j->info();
        int rem = i.remaining_hard_s;
        if (i.remaining_idle_s >= 0 && (rem < 0 || i.remaining_idle_s < rem))
            rem = i.remaining_idle_s;
        if (rem >= 0 && (best < 0 || rem < best))
            best = rem;
    }
    return best;
}

} // namespace agent
