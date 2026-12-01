#pragma once
// Repeated-measurement harness for run_experiments.
//
// Every configuration is executed once as a discarded warm-up, then `runs`
// more times. We report median / min / max / stddev of the wall time; the
// headline throughput is derived from the MEDIAN, never from a single run.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#include <fstream>
#include <thread>

struct RunStats {
    size_t runs = 0;
    double median = 0, min = 0, max = 0, mean = 0, stddev = 0;

    double cv_pct() const { return mean > 0 ? 100.0 * stddev / mean : 0.0; }
};

inline RunStats summarize(std::vector<double> v) {
    RunStats s;
    s.runs = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    s.min = v.front();
    s.max = v.back();
    s.median = (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
    double sum = 0;
    for (double x : v) sum += x;
    s.mean = sum / n;
    double sq = 0;
    for (double x : v) sq += (x - s.mean) * (x - s.mean);
    s.stddev = n > 1 ? std::sqrt(sq / (n - 1)) : 0.0;  // sample stddev
    return s;
}

// fn() must perform one full measurement and return elapsed milliseconds.
// Setup/teardown that should not be timed belongs outside the timed region
// inside fn (fn does its own timing).
template <typename F>
RunStats measure(int runs, F&& fn) {
    (void)fn();  // warm-up: page faults, caches, branch predictors, CPU clocks
    std::vector<double> times;
    times.reserve(runs);
    for (int r = 0; r < runs; r++) times.push_back(fn());
    return summarize(std::move(times));
}

using BenchClock = std::chrono::steady_clock;

inline double elapsed_ms(BenchClock::time_point a, BenchClock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

// Smallest non-zero step observed between consecutive clock reads. On Apple
// Silicon this is one tick of the 24 MHz system counter (~41.67 ns), so any
// per-message latency below ~2 ticks is quantization, not a measurement.
inline double observed_clock_resolution_ns() {
    using namespace std::chrono;
    int64_t best = INT64_MAX;
    for (int i = 0; i < 200000; i++) {
        auto a = BenchClock::now();
        auto b = BenchClock::now();
        while (b == a) b = BenchClock::now();
        int64_t d = duration_cast<nanoseconds>(b - a).count();
        if (d > 0 && d < best) best = d;
    }
    return static_cast<double>(best);
}

// ---------- platform description for the report header ----------

inline std::string cpu_brand() {
#if defined(__APPLE__)
    char buf[256] = {};
    size_t len = sizeof(buf);
    if (sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0) return buf;
#elif defined(__linux__)
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("model name", 0) == 0) {
            auto p = line.find(':');
            if (p != std::string::npos) return line.substr(p + 2);
        }
    }
#endif
    return "unknown";
}

// "6P + 6E" on Apple Silicon; empty string elsewhere.
inline std::string core_topology() {
#if defined(__APPLE__)
    auto get = [](const char* name) -> int {
        int v = 0;
        size_t len = sizeof(v);
        return sysctlbyname(name, &v, &len, nullptr, 0) == 0 ? v : -1;
    };
    int p = get("hw.perflevel0.physicalcpu");
    int e = get("hw.perflevel1.physicalcpu");
    if (p > 0 && e > 0) return std::to_string(p) + "P + " + std::to_string(e) + "E";
    if (p > 0) return std::to_string(p) + " cores";
#endif
    return "";
}
