#ifndef AMBER_TESTS_STRESS_SUPPORT_H
#define AMBER_TESTS_STRESS_SUPPORT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::stress {

struct ResourceSample {
    long rss_kb = -1;
    long peak_rss_kb = -1;
    long fd_count = -1;
    long thread_count = -1;
    std::uintmax_t scratch_bytes = 0;
};

struct Ceilings {
    long max_rss_mib = 256;
    long max_rss_growth_mib = 32;
    long max_fds = 128;
    long max_fd_growth = 16;
    long max_threads = 32;
    long max_thread_growth = 4;
    double max_latency_p99_ms = 2000.0;
    double max_latency_ms = 5000.0;
    double max_seconds = 45.0;
    long max_scratch_mib = 64;
    int steps = 12;
    int workers = 4;
};

struct LatencyStats {
    std::size_t count = 0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
};

struct Check {
    std::string name;
    std::string actual;
    std::string limit;
    bool ok = false;
};

struct HostFacts {
    bool memory_known = false;
    double memory_headroom_pct = -1.0;
    bool disk_known = false;
    std::uintmax_t disk_free_bytes = 0;
};

struct HostPolicy {
    double min_memory_pct = 30.0;
    unsigned long long min_disk_mib = 512;
    int max_steps = 200;
    int max_workers = 16;
    double max_seconds_limit = 300.0;
};

ResourceSample sample_resources(const std::string& scratch_dir);
HostFacts sample_host_facts(const std::string& scratch_dir);
bool evaluate_host_guard(const HostFacts& facts, const HostPolicy& policy, std::string* reason);
bool validate_ceilings(const Ceilings& ceilings, const HostPolicy& policy, std::string* error);
LatencyStats summarize_latencies(const std::vector<double>& samples_ms);
std::vector<Check> evaluate_ceilings(const ResourceSample& baseline,
                                     const ResourceSample& final_sample,
                                     const ResourceSample& peak, const Ceilings& ceilings,
                                     const LatencyStats& latency, double elapsed_seconds);
bool verdict_passed(const std::vector<Check>& checks);

long current_rss_kb();
long peak_rss_kb();
long current_threads();
int count_open_fds();
std::uintmax_t directory_bytes(const std::string& root);
double memory_headroom_pct();

} // namespace agent::stress

#endif // AMBER_TESTS_STRESS_SUPPORT_H
