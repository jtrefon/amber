#include "tests/stress_support.h"
#include "tests/test_util.h"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

agent::stress::ResourceSample sample(long rss, long peak, long fds, long threads,
                                     std::uintmax_t scratch) {
    agent::stress::ResourceSample s;
    s.rss_kb = rss;
    s.peak_rss_kb = peak;
    s.fd_count = fds;
    s.thread_count = threads;
    s.scratch_bytes = scratch;
    return s;
}

const agent::stress::Check* find_check(const std::vector<agent::stress::Check>& checks,
                                       const std::string& name) {
    for (const auto& check : checks)
        if (check.name == name)
            return &check;
    return nullptr;
}

std::vector<agent::stress::Check> clean_checks() {
    const auto base = sample(60000, 65000, 12, 1, 0);
    const auto final_sample = sample(61000, 66000, 13, 1, 1024);
    const auto peak = sample(62000, 66000, 14, 5, 2048);
    agent::stress::LatencyStats latency;
    latency.count = 10;
    latency.p50_ms = 5.0;
    latency.p99_ms = 20.0;
    latency.max_ms = 30.0;
    agent::stress::Ceilings ceilings;
    return agent::stress::evaluate_ceilings(base, final_sample, peak, ceilings, latency, 2.0);
}

std::string temp_dir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("amber_stress_test_" + name);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir.string();
}

void write_bytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

} // namespace

TEST(stress_host_guard_accepts_safe_host_and_boundaries) {
    agent::stress::HostPolicy policy;
    agent::stress::HostFacts facts;
    facts.memory_known = true;
    facts.memory_headroom_pct = 30.0;
    facts.disk_known = true;
    facts.disk_free_bytes = 512ull * 1024ull * 1024ull;
    std::string reason;
    ASSERT_TRUE(agent::stress::evaluate_host_guard(facts, policy, &reason));
    ASSERT_TRUE(reason.empty());
    // The reason pointer is optional on the success path.
    ASSERT_TRUE(agent::stress::evaluate_host_guard(facts, policy, nullptr));

    facts.memory_headroom_pct = 50.0;
    facts.disk_free_bytes = 2ull * 1024ull * 1024ull * 1024ull;
    ASSERT_TRUE(agent::stress::evaluate_host_guard(facts, policy, &reason));
}

TEST(stress_host_guard_refuses_low_memory_and_low_disk) {
    agent::stress::HostPolicy policy;
    agent::stress::HostFacts facts;
    facts.memory_known = true;
    facts.memory_headroom_pct = 29.9;
    facts.disk_known = true;
    facts.disk_free_bytes = 2ull * 1024ull * 1024ull * 1024ull;
    std::string reason;
    ASSERT_FALSE(agent::stress::evaluate_host_guard(facts, policy, &reason));
    ASSERT_TRUE(reason.find("memory") != std::string::npos);
    ASSERT_FALSE(agent::stress::evaluate_host_guard(facts, policy, nullptr));

    facts.memory_headroom_pct = 60.0;
    facts.disk_free_bytes = 511ull * 1024ull * 1024ull;
    ASSERT_FALSE(agent::stress::evaluate_host_guard(facts, policy, &reason));
    ASSERT_TRUE(reason.find("disk") != std::string::npos);
}

TEST(stress_host_guard_fails_closed_on_unknown_facts) {
    agent::stress::HostPolicy policy;
    agent::stress::HostFacts facts;
    facts.memory_known = true;
    facts.memory_headroom_pct = 80.0;
    facts.disk_known = true;
    facts.disk_free_bytes = 1024ull * 1024ull * 1024ull;
    facts.memory_known = false;
    std::string reason;
    ASSERT_FALSE(agent::stress::evaluate_host_guard(facts, policy, &reason));
    ASSERT_TRUE(reason.find("memory") != std::string::npos);

    facts.memory_known = true;
    facts.memory_headroom_pct = 80.0;
    facts.disk_known = false;
    ASSERT_FALSE(agent::stress::evaluate_host_guard(facts, policy, &reason));
    ASSERT_TRUE(reason.find("disk") != std::string::npos);
}

TEST(stress_ceilings_accept_bounded_run) {
    const auto checks = clean_checks();
    ASSERT_TRUE(agent::stress::verdict_passed(checks));
    for (const auto& check : checks)
        ASSERT_TRUE(check.ok);
}

TEST(stress_ceilings_flag_rss_growth_and_peak) {
    auto base = sample(60000, 65000, 12, 1, 0);
    auto final_sample = sample(100000, 105000, 12, 1, 0); // +40 MiB growth
    auto peak = sample(100000, 105000, 12, 1, 0);
    agent::stress::Ceilings ceilings;
    agent::stress::LatencyStats latency;
    latency.count = 1;
    latency.p50_ms = 1;
    latency.p99_ms = 1;
    latency.max_ms = 1;
    auto checks = agent::stress::evaluate_ceilings(base, final_sample, peak, ceilings, latency, 1);
    ASSERT_FALSE(agent::stress::verdict_passed(checks));
    const auto* growth = find_check(checks, "rss_growth");
    ASSERT_TRUE(growth != nullptr);
    ASSERT_FALSE(growth->ok);

    final_sample = sample(60000, 60000, 12, 1, 0);
    peak = sample(60000, 400000, 12, 1, 0); // peak over 256 MiB ceiling
    checks = agent::stress::evaluate_ceilings(base, final_sample, peak, ceilings, latency, 1);
    const auto* peak_check = find_check(checks, "peak_rss");
    ASSERT_TRUE(peak_check != nullptr);
    ASSERT_FALSE(peak_check->ok);
}

TEST(stress_ceilings_flag_fd_and_thread_leaks) {
    const auto base = sample(60000, 65000, 12, 1, 0);
    agent::stress::LatencyStats latency;
    latency.count = 1;
    latency.p99_ms = 1;
    latency.max_ms = 1;
    agent::stress::Ceilings ceilings;

    auto final_fd = sample(61000, 65000, 40, 1, 0); // +28 fds
    auto checks =
        agent::stress::evaluate_ceilings(base, final_fd, final_fd, ceilings, latency, 1);
    const auto* fd_growth = find_check(checks, "fd_growth");
    ASSERT_TRUE(fd_growth != nullptr);
    ASSERT_FALSE(fd_growth->ok);

    auto final_threads = sample(61000, 65000, 12, 9, 0); // +8 threads
    checks =
        agent::stress::evaluate_ceilings(base, final_threads, final_threads, ceilings, latency, 1);
    const auto* thread_growth = find_check(checks, "thread_growth");
    ASSERT_TRUE(thread_growth != nullptr);
    ASSERT_FALSE(thread_growth->ok);

    auto peak_threads = sample(61000, 65000, 12, 1, 0);
    peak_threads.thread_count = 40;
    checks = agent::stress::evaluate_ceilings(base, base, peak_threads, ceilings, latency, 1);
    const auto* peak_thread_check = find_check(checks, "peak_threads");
    ASSERT_TRUE(peak_thread_check != nullptr);
    ASSERT_FALSE(peak_thread_check->ok);
}

TEST(stress_ceilings_flag_latency_duration_scratch_and_missing_samples) {
    const auto base = sample(60000, 65000, 12, 1, 0);
    const auto final_sample = sample(61000, 65000, 12, 1, 0);
    agent::stress::Ceilings ceilings;
    agent::stress::LatencyStats latency;
    latency.count = 10;
    latency.p50_ms = 5;
    latency.p99_ms = 2500; // over 2000 ms p99 ceiling
    latency.max_ms = 3000;
    auto checks =
        agent::stress::evaluate_ceilings(base, final_sample, base, ceilings, latency, 1);
    ASSERT_FALSE(find_check(checks, "latency_p99")->ok);
    ASSERT_TRUE(find_check(checks, "latency_max")->ok);

    latency.p99_ms = 10;
    latency.max_ms = 6000;
    checks = agent::stress::evaluate_ceilings(base, final_sample, base, ceilings, latency, 1);
    ASSERT_FALSE(find_check(checks, "latency_max")->ok);

    latency.max_ms = 10;
    checks = agent::stress::evaluate_ceilings(base, final_sample, base, ceilings, latency, 46.0);
    ASSERT_FALSE(find_check(checks, "duration")->ok);

    auto big_scratch = final_sample;
    big_scratch.scratch_bytes = 65ull * 1024ull * 1024ull;
    checks = agent::stress::evaluate_ceilings(base, big_scratch, base, ceilings, latency, 1);
    ASSERT_FALSE(find_check(checks, "scratch_bytes")->ok);

    auto missing = sample(-1, -1, -1, -1, 0);
    checks = agent::stress::evaluate_ceilings(missing, missing, missing, ceilings, latency, 1);
    ASSERT_FALSE(agent::stress::verdict_passed(checks));
    ASSERT_TRUE(find_check(checks, "samples") != nullptr);
    ASSERT_FALSE(find_check(checks, "samples")->ok);

    agent::stress::LatencyStats none;
    checks = agent::stress::evaluate_ceilings(base, final_sample, base, ceilings, none, 1);
    ASSERT_FALSE(find_check(checks, "latency_p99")->ok);
}

TEST(stress_ceilings_validate_bounds_and_refuse_unbounded_values) {
    agent::stress::HostPolicy policy;
    agent::stress::Ceilings ceilings;
    std::string error;
    ASSERT_TRUE(agent::stress::validate_ceilings(ceilings, policy, &error));
    ASSERT_TRUE(error.empty());

    auto expect_error = [&](const agent::stress::Ceilings& bad, const std::string& field) {
        std::string why;
        ASSERT_FALSE(agent::stress::validate_ceilings(bad, policy, &why));
        ASSERT_TRUE(why.find(field) != std::string::npos);
    };
    auto bad = ceilings;
    bad.steps = 0;
    expect_error(bad, "steps");
    bad = ceilings;
    bad.steps = 201;
    expect_error(bad, "steps");
    bad = ceilings;
    bad.workers = 0;
    expect_error(bad, "workers");
    bad = ceilings;
    bad.workers = 17;
    expect_error(bad, "workers");
    bad = ceilings;
    bad.max_seconds = 0;
    expect_error(bad, "max_seconds");
    bad = ceilings;
    bad.max_seconds = 301;
    expect_error(bad, "max_seconds");
    bad = ceilings;
    bad.max_rss_mib = 0;
    expect_error(bad, "max_rss_mib");
    bad = ceilings;
    bad.max_rss_growth_mib = -1;
    expect_error(bad, "max_rss_growth_mib");
    bad = ceilings;
    bad.max_fds = 0;
    expect_error(bad, "max_fds");
    bad = ceilings;
    bad.max_fd_growth = -1;
    expect_error(bad, "max_fd_growth");
    bad = ceilings;
    bad.max_threads = 0;
    expect_error(bad, "max_threads");
    bad = ceilings;
    bad.max_thread_growth = -1;
    expect_error(bad, "max_thread_growth");
    bad = ceilings;
    bad.max_latency_p99_ms = 0;
    expect_error(bad, "max_latency_p99_ms");
    bad = ceilings;
    bad.max_latency_ms = 0;
    expect_error(bad, "max_latency_ms");
    bad = ceilings;
    bad.max_scratch_mib = 0;
    expect_error(bad, "max_scratch_mib");
    bad = ceilings;
    bad.steps = 0;
    ASSERT_FALSE(agent::stress::validate_ceilings(bad, policy, nullptr));
}

TEST(stress_latency_summary_orders_and_bounds_samples) {
    const auto stats = agent::stress::summarize_latencies({4.0, 1.0, 3.0, 2.0, 100.0});
    ASSERT_EQ(stats.count, 5u);
    ASSERT(std::fabs(stats.p50_ms - 3.0) < 0.0001);
    ASSERT(std::fabs(stats.p99_ms - 100.0) < 0.0001);
    ASSERT(std::fabs(stats.max_ms - 100.0) < 0.0001);

    const auto empty = agent::stress::summarize_latencies({});
    ASSERT_EQ(empty.count, 0u);
    ASSERT_EQ(empty.p50_ms, 0.0);
    ASSERT_EQ(empty.p99_ms, 0.0);
    ASSERT_EQ(empty.max_ms, 0.0);
}

TEST(stress_sampler_reports_rss_fds_threads_and_scratch) {
    const std::string dir = temp_dir("sampler");
    write_bytes(dir + "/payload.bin", std::string(123, 'x'));

    const auto sample = agent::stress::sample_resources(dir);
    ASSERT(sample.rss_kb > 0);
    ASSERT(sample.peak_rss_kb > 0);
    ASSERT(sample.fd_count > 0);
    ASSERT(sample.thread_count >= 1);
    ASSERT(sample.scratch_bytes >= 123u);
    ASSERT(agent::stress::directory_bytes(dir) >= 123u);
    ASSERT(agent::stress::current_rss_kb() > 0);
    ASSERT(agent::stress::peak_rss_kb() > 0);
    ASSERT(agent::stress::current_threads() >= 1);
    ASSERT(agent::stress::count_open_fds() > 0);

    const agent::stress::HostFacts facts = agent::stress::sample_host_facts(dir);
    ASSERT_TRUE(facts.disk_known);
    ASSERT(facts.disk_free_bytes > 0);
    ASSERT_TRUE(facts.memory_known);
    ASSERT(facts.memory_headroom_pct >= 0.0);
    fs::remove_all(dir);
}

TEST(stress_sampler_tracks_an_open_fd_and_a_live_thread) {
    const std::string dir = temp_dir("live");
    const std::string path = dir + "/fd.txt";
    write_bytes(path, "x");

    const int before_fd = agent::stress::count_open_fds();
    const int fd = ::open(path.c_str(), O_RDONLY);
    ASSERT(fd >= 0);
    const int during_fd = agent::stress::count_open_fds();
    ::close(fd);
    ASSERT(during_fd > before_fd);

    const long before_threads = agent::stress::current_threads();
    std::mutex mtx;
    std::condition_variable cv;
    bool started = false;
    bool stop = false;
    std::thread worker([&] {
        std::unique_lock<std::mutex> lock(mtx);
        started = true;
        cv.notify_all();
        cv.wait(lock, [&] { return stop; });
    });
    {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [&] { return started; });
    }
    const long during_threads = agent::stress::current_threads();
    {
        std::scoped_lock lock(mtx);
        stop = true;
    }
    cv.notify_all();
    worker.join();
    ASSERT(during_threads > before_threads);
    fs::remove_all(dir);
}
