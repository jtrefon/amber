#include "tests/stress_support.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace agent::stress {

namespace {

namespace fs = std::filesystem;

long maxrss_kb(const struct rusage& ru) noexcept {
#ifdef __APPLE__
    return static_cast<long>(ru.ru_maxrss / 1024);
#else
    return static_cast<long>(ru.ru_maxrss);
#endif
}

#ifdef __APPLE__
bool apple_task_info(mach_task_basic_info_data_t& info) noexcept {
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    return task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                     &count) == KERN_SUCCESS;
}
#endif

std::string format_number(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.1f", value);
    return buffer;
}

std::string format_mib(std::uintmax_t bytes) {
    return format_number(static_cast<double>(bytes) / (1024.0 * 1024.0)) + " MiB";
}

std::string format_kib(long kib) {
    return std::to_string(kib) + " KiB";
}

std::string format_actual_value(long value) {
    return value < 0 ? std::string("unavailable") : std::to_string(value);
}

void append_reason(std::string& out, const std::string& reason) {
    if (!out.empty())
        out += "; ";
    out += reason;
}

double percentile(const std::vector<double>& sorted, double p) {
    const auto n = sorted.size();
    auto index = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(n)));
    if (index == 0)
        index = 1;
    if (index > n)
        index = n;
    return sorted[index - 1];
}

Check make_check(std::string name, bool ok, std::string actual, std::string limit) {
    Check check;
    check.name = std::move(name);
    check.ok = ok;
    check.actual = std::move(actual);
    check.limit = std::move(limit);
    return check;
}

std::vector<Check> evaluate_resource_checks(const ResourceSample& baseline,
                                            const ResourceSample& final_sample,
                                            const ResourceSample& peak, const Ceilings& ceilings) {
    std::vector<Check> checks;
    const long rss_limit = ceilings.max_rss_mib * 1024;
    const long growth_limit = ceilings.max_rss_growth_mib * 1024;
    const std::string rss_limit_text = format_kib(rss_limit);
    const bool samples_present = baseline.rss_kb >= 0 && baseline.peak_rss_kb >= 0 &&
                                 baseline.fd_count >= 0 && baseline.thread_count >= 0 &&
                                 final_sample.rss_kb >= 0 && final_sample.peak_rss_kb >= 0 &&
                                 final_sample.fd_count >= 0 && final_sample.thread_count >= 0 &&
                                 peak.rss_kb >= 0 && peak.peak_rss_kb >= 0 &&
                                 peak.fd_count >= 0 && peak.thread_count >= 0;
    checks.push_back(make_check("samples", samples_present, samples_present ? "all present" : "unavailable",
                                "all required samples present"));

    const bool peak_rss_known =
        final_sample.peak_rss_kb >= 0 && peak.peak_rss_kb >= 0 && peak.rss_kb >= 0;
    const long peak_rss = peak_rss_known
                              ? std::max({final_sample.peak_rss_kb, peak.peak_rss_kb, peak.rss_kb})
                              : -1;
    checks.push_back(make_check("peak_rss", peak_rss_known && peak_rss <= rss_limit,
                                format_actual_value(peak_rss), "<= " + rss_limit_text));

    const bool rss_growth_known = baseline.rss_kb >= 0 && final_sample.rss_kb >= 0;
    const long rss_growth = rss_growth_known ? final_sample.rss_kb - baseline.rss_kb : -1;
    checks.push_back(make_check("rss_growth", rss_growth_known && rss_growth <= growth_limit,
                                format_actual_value(rss_growth), "<= " + format_kib(growth_limit)));

    const bool fd_known = final_sample.fd_count >= 0 && baseline.fd_count >= 0 && peak.fd_count >= 0;
    const long fd_growth = (final_sample.fd_count >= 0 && baseline.fd_count >= 0)
                               ? final_sample.fd_count - baseline.fd_count
                               : -1;
    checks.push_back(make_check("open_fds", fd_known && final_sample.fd_count <= ceilings.max_fds,
                                format_actual_value(final_sample.fd_count),
                                "<= " + std::to_string(ceilings.max_fds)));
    checks.push_back(make_check("fd_growth", fd_known && fd_growth <= ceilings.max_fd_growth,
                                format_actual_value(fd_growth),
                                "<= " + std::to_string(ceilings.max_fd_growth)));
    checks.push_back(make_check("peak_fds", fd_known && peak.fd_count <= ceilings.max_fds,
                                format_actual_value(peak.fd_count),
                                "<= " + std::to_string(ceilings.max_fds)));

    const bool thread_known = final_sample.thread_count >= 0 && baseline.thread_count >= 0 &&
                              peak.thread_count >= 0;
    const long thread_growth = (final_sample.thread_count >= 0 && baseline.thread_count >= 0)
                                   ? final_sample.thread_count - baseline.thread_count
                                   : -1;
    checks.push_back(make_check("threads", thread_known && final_sample.thread_count <= ceilings.max_threads,
                                format_actual_value(final_sample.thread_count),
                                "<= " + std::to_string(ceilings.max_threads)));
    checks.push_back(make_check("thread_growth", thread_known && thread_growth <= ceilings.max_thread_growth,
                                format_actual_value(thread_growth),
                                "<= " + std::to_string(ceilings.max_thread_growth)));
    checks.push_back(make_check("peak_threads", thread_known && peak.thread_count <= ceilings.max_threads,
                                format_actual_value(peak.thread_count),
                                "<= " + std::to_string(ceilings.max_threads)));
    return checks;
}

std::vector<Check> evaluate_pathology_checks(const ResourceSample& final_sample,
                                             const ResourceSample& peak, const Ceilings& ceilings,
                                             const LatencyStats& latency, double elapsed_seconds) {
    std::vector<Check> checks;
    const bool latency_known = latency.count > 0;
    checks.push_back(make_check("latency_p99", latency_known && latency.p99_ms <= ceilings.max_latency_p99_ms,
                                latency_known ? format_number(latency.p99_ms) + " ms" : "no samples",
                                "<= " + format_number(ceilings.max_latency_p99_ms) + " ms"));
    checks.push_back(make_check("latency_max", latency_known && latency.max_ms <= ceilings.max_latency_ms,
                                latency_known ? format_number(latency.max_ms) + " ms" : "no samples",
                                "<= " + format_number(ceilings.max_latency_ms) + " ms"));
    checks.push_back(make_check("duration", elapsed_seconds >= 0.0 && elapsed_seconds <= ceilings.max_seconds,
                                format_number(elapsed_seconds) + " s",
                                "<= " + format_number(ceilings.max_seconds) + " s"));
    const std::uintmax_t scratch_limit =
        static_cast<std::uintmax_t>(ceilings.max_scratch_mib) * 1024ull * 1024ull;
    const std::uintmax_t scratch_peak = std::max(final_sample.scratch_bytes, peak.scratch_bytes);
    checks.push_back(make_check("scratch_bytes", scratch_peak <= scratch_limit, format_mib(scratch_peak),
                                "<= " + format_mib(scratch_limit)));
    return checks;
}

} // namespace

long current_rss_kb() {
#ifdef __APPLE__
    mach_task_basic_info_data_t info{};
    if (!apple_task_info(info))
        return -1;
    return static_cast<long>(info.resident_size / 1024);
#else
    std::ifstream in("/proc/self/statm");
    long long total = 0;
    long long resident = 0;
    if (!(in >> total >> resident))
        return -1;
    const long page = ::sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return -1;
    return static_cast<long>((resident * page) / 1024);
#endif
}

long peak_rss_kb() {
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        return -1;
    return maxrss_kb(ru);
}

long current_threads() {
#ifdef __APPLE__
    struct proc_taskinfo info {};
    const int got = proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &info, sizeof(info));
    if (got != static_cast<int>(sizeof(info)))
        return -1;
    return static_cast<long>(info.pti_threadnum);
#else
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("Threads:", 0) != 0)
            continue;
        std::istringstream rest(line.substr(8));
        long threads = -1;
        if (rest >> threads)
            return threads;
        return -1;
    }
    return -1;
#endif
}

int count_open_fds() {
#ifdef __APPLE__
    const char* path = "/dev/fd";
#else
    const char* path = "/proc/self/fd";
#endif
    DIR* dir = ::opendir(path);
    if (!dir)
        return -1;
    int count = 0;
    while (struct dirent* entry = ::readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
            continue;
        ++count;
    }
    ::closedir(dir);
    return count;
}

std::uintmax_t directory_bytes(const std::string& root) {
    std::uintmax_t total = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        std::error_code entry_ec;
        const fs::file_status status = it->symlink_status(entry_ec);
        if (!entry_ec && fs::is_regular_file(status)) {
            const std::uintmax_t size = it->file_size(entry_ec);
            if (!entry_ec)
                total += size;
        }
        it.increment(ec);
    }
    return total;
}

double memory_headroom_pct() {
#ifdef __APPLE__
    int level = 0;
    std::size_t size = sizeof(level);
    if (sysctlbyname("kern.memorystatus_level", &level, &size, nullptr, 0) != 0)
        return -1.0;
    return static_cast<double>(level);
#else
    std::ifstream in("/proc/meminfo");
    if (!in)
        return -1.0;
    unsigned long long total = 0;
    unsigned long long available = 0;
    bool saw_available = false;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream parts(line);
        std::string key;
        unsigned long long value = 0;
        if (!(parts >> key >> value))
            continue;
        if (key == "MemTotal:")
            total = value;
        else if (key == "MemAvailable:") {
            available = value;
            saw_available = true;
        }
    }
    if (total == 0 || !saw_available)
        return -1.0;
    return std::min(100.0, static_cast<double>(available) * 100.0 / static_cast<double>(total));
#endif
}

ResourceSample sample_resources(const std::string& scratch_dir) {
    ResourceSample sample;
    sample.rss_kb = current_rss_kb();
    sample.peak_rss_kb = peak_rss_kb();
    sample.fd_count = count_open_fds();
    sample.thread_count = current_threads();
    sample.scratch_bytes = directory_bytes(scratch_dir);
    return sample;
}

HostFacts sample_host_facts(const std::string& scratch_dir) {
    HostFacts facts;
    facts.memory_headroom_pct = memory_headroom_pct();
    facts.memory_known = facts.memory_headroom_pct >= 0.0;
    struct statvfs stat {};
    if (statvfs(scratch_dir.c_str(), &stat) == 0) {
        facts.disk_known = true;
        facts.disk_free_bytes =
            static_cast<std::uintmax_t>(stat.f_bavail) * static_cast<std::uintmax_t>(stat.f_frsize);
    }
    return facts;
}

bool evaluate_host_guard(const HostFacts& facts, const HostPolicy& policy, std::string* reason) {
    std::string why;
    if (!facts.memory_known) {
        append_reason(why, "memory headroom unavailable (fail closed)");
    } else if (facts.memory_headroom_pct < policy.min_memory_pct) {
        append_reason(why, "memory headroom " + format_number(facts.memory_headroom_pct) + "% < " +
                               format_number(policy.min_memory_pct) + "%");
    }
    const std::uintmax_t min_disk =
        static_cast<std::uintmax_t>(policy.min_disk_mib) * 1024ull * 1024ull;
    if (!facts.disk_known) {
        append_reason(why, "disk free space unavailable (fail closed)");
    } else if (facts.disk_free_bytes < min_disk) {
        append_reason(why, "disk free " + format_mib(facts.disk_free_bytes) + " < " +
                               format_mib(min_disk));
    }
    if (reason)
        *reason = why;
    return why.empty();
}

bool validate_ceilings(const Ceilings& ceilings, const HostPolicy& policy, std::string* error) {
    std::string why;
    auto fail = [&](const std::string& field, const std::string& rule) {
        if (!why.empty())
            why += "; ";
        why += field + " " + rule;
    };
    if (ceilings.steps < 1 || ceilings.steps > policy.max_steps)
        fail("steps", "must be in 1.." + std::to_string(policy.max_steps));
    if (ceilings.workers < 1 || ceilings.workers > policy.max_workers)
        fail("workers", "must be in 1.." + std::to_string(policy.max_workers));
    if (!(ceilings.max_seconds > 0.0) || ceilings.max_seconds > policy.max_seconds_limit)
        fail("max_seconds", "must be in (0, " + format_number(policy.max_seconds_limit) + "]");
    if (ceilings.max_rss_mib <= 0)
        fail("max_rss_mib", "must be positive");
    if (ceilings.max_rss_growth_mib < 0)
        fail("max_rss_growth_mib", "must be non-negative");
    if (ceilings.max_fds <= 0)
        fail("max_fds", "must be positive");
    if (ceilings.max_fd_growth < 0)
        fail("max_fd_growth", "must be non-negative");
    if (ceilings.max_threads <= 0)
        fail("max_threads", "must be positive");
    if (ceilings.max_thread_growth < 0)
        fail("max_thread_growth", "must be non-negative");
    if (!(ceilings.max_latency_p99_ms > 0.0))
        fail("max_latency_p99_ms", "must be positive");
    if (!(ceilings.max_latency_ms > 0.0))
        fail("max_latency_ms", "must be positive");
    if (ceilings.max_scratch_mib <= 0)
        fail("max_scratch_mib", "must be positive");
    if (error)
        *error = why;
    return why.empty();
}

LatencyStats summarize_latencies(const std::vector<double>& samples_ms) {
    LatencyStats stats;
    stats.count = samples_ms.size();
    if (samples_ms.empty())
        return stats;
    std::vector<double> sorted = samples_ms;
    std::sort(sorted.begin(), sorted.end());
    stats.p50_ms = percentile(sorted, 50.0);
    stats.p99_ms = percentile(sorted, 99.0);
    stats.max_ms = sorted.back();
    return stats;
}

std::vector<Check> evaluate_ceilings(const ResourceSample& baseline,
                                     const ResourceSample& final_sample,
                                     const ResourceSample& peak, const Ceilings& ceilings,
                                     const LatencyStats& latency, double elapsed_seconds) {
    std::vector<Check> checks = evaluate_resource_checks(baseline, final_sample, peak, ceilings);
    std::vector<Check> pathology =
        evaluate_pathology_checks(final_sample, peak, ceilings, latency, elapsed_seconds);
    checks.insert(checks.end(), pathology.begin(), pathology.end());
    return checks;
}

bool verdict_passed(const std::vector<Check>& checks) {
    if (checks.empty())
        return false;
    for (const auto& check : checks)
        if (!check.ok)
            return false;
    return true;
}

} // namespace agent::stress
