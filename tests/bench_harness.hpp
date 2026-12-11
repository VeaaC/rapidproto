// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Shared measurement harness for the standalone decode benchmarks (rapidproto_bench,
// rapidproto_arena_bench). Header-only so each bench links its own copy; decoder-agnostic (an arm is
// a nullary closure returning a checksum, so it can carry any state -- a fresh Arena, a protoc
// message, whatever). The methodology, and why it is built this way:
//
// The candidates differ by a few percent, but two environmental effects swamp that in naive
// wall-clock timing: code PLACEMENT (a rebuild relayouts everything, +-20-30%) and CPU FREQUENCY
// (governor / turbo / thermal, unfixable without root). We defeat both:
//   * All candidates run in ONE binary, and each round measures every arm back-to-back, so arm k's
//     cost RATIO to the baseline (arm 0) is taken at one instantaneous frequency -- turbo drift
//     cancels in the ratio (verified: a real -57% delta reads identically idle and under 3 saturated
//     cores). The ratio + its significance, not the absolute rate, is the trustworthy verdict.
//   * Measurement order rotates each round, so first-/second-slot bias cancels (else a null A-vs-A
//     comparison falsely reads ~0.3% "significant").
//   * A sample is as many back-to-back calls of an arm as make the baseline's sample take ~10 ms,
//     the same count for every arm, so the per-sample clock and counter costs vanish even on a
//     228-byte payload.
//   * Sampling is ADAPTIVE: rounds accumulate until every ratio's verdict is confident -- the effect
//     is clearly non-zero, or its CI is tight enough to call it a wash -- or a wall-time budget
//     elapses (then it warns that a ratio stayed ambiguous). The budget never stops a run before its
//     first convergence check, within a cap. The verdict is three-way: noise (CI spans zero) / flat
//     (real but < 0.5%) / SIG (real and meaningful).
//   * Where the kernel permits unprivileged self-monitoring (perf_event_paranoid <= 2) we count CPU
//     cycles and report frequency-invariant cycles/byte; otherwise we fall back to wall time.
//   * We pin to the fastest allowed core -- on a hybrid P/E-core CPU this avoids an efficiency core,
//     which runs ~2x slower and would halve a whole run at random (RAPIDPROTO_BENCH_NO_PIN opts out,
//     RAPIDPROTO_BENCH_CPU=N forces a core) -- then spin to steady-state frequency before measuring.
//     The chosen core is printed so a surprising number can be traced back to it.
//
// `taskset -c N` still works and simply narrows the choice to core N (e.g. to compare two builds on
// the exact same core); without it the harness already prefers a performance core on its own.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#else
// Say so instead of half-porting: the perf_event macros are used UNGUARDED below (a default
// argument, metric_fds' configs), so the old per-function #else fallbacks never made a non-Linux
// build possible -- they only looked like they did. The benches are Linux measurement tools;
// the shipped runtime has no such restriction.
#error "bench_harness.hpp is Linux-only (perf_event self-monitoring)"
#endif

namespace rpbench {

// One benchmark arm: a label and a nullary closure that decodes and returns a checksum (which both
// stops the loop being optimized away and cross-checks correctness against arm 0).
// `threaded` marks an arm that does its work on threads it spawns (libosmium's reader): the
// harness's per-thread cycle/instruction counters see only the calling thread, so for a scenario
// containing such an arm the drift-invariant primary cost falls back to wall time for EVERY arm
// (ratios must compare one metric), and the arm's meaningless cyc/B / ins/B are not printed.
using Work = std::function<std::uint64_t()>;
struct Arm {
    const char* label;
    Work fn;
    bool threaded = false;
};

using Clock = std::chrono::steady_clock;
inline double ns_since(Clock::time_point t) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t).count();
}

inline bool json_mode();  // defined below; prepare_env announces the pinned core unless JSON output

#if defined(__linux__)
// A CPU's advertised max frequency in kHz, or -1 if sysfs cannot answer. Used only to rank cores.
inline long cpu_max_freq_khz(int cpu) {
    char path[128];
    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    std::FILE* const f = std::fopen(path, "re");
    if (f == nullptr) {
        return -1;
    }
    long khz = -1;
    if (std::fscanf(f, "%ld", &khz) != 1) {
        khz = -1;
    }
    std::fclose(f);
    return khz;
}
#endif

// One-time (no root): pin to a FIXED, FAST core so we neither migrate mid-measurement nor -- on a
// hybrid P/E-core CPU -- get stuck on an efficiency core, which runs these decode benchmarks ~2x
// slower and would masquerade as a code regression (this bit us: whole runs silently halved depending
// on where the scheduler happened to start us). Among the CPUs this process is ALLOWED to run on --
// so `taskset -c N` and the RAPIDPROTO_BENCH_CPU override both narrow the choice -- we pick the
// highest advertised max frequency, ties to the lowest index. Then spin to steady-state frequency so
// we do not measure the turbo ramp. RAPIDPROTO_BENCH_NO_PIN opts out of pinning entirely.
inline void prepare_env() {
#if defined(__linux__)
    if (std::getenv("RAPIDPROTO_BENCH_NO_PIN") == nullptr) {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) {
            CPU_ZERO(&allowed);
            const int cur = sched_getcpu();
            CPU_SET(cur >= 0 ? cur : 0, &allowed);
        }
        const char* const want = std::getenv("RAPIDPROTO_BENCH_CPU");
        const int forced = want != nullptr ? std::atoi(want) : -1;
        int chosen = -1;
        long chosen_khz = -1;
        if (forced >= 0 && forced < CPU_SETSIZE && CPU_ISSET(forced, &allowed)) {
            chosen = forced;
            chosen_khz = cpu_max_freq_khz(forced);
        } else {
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                if (!CPU_ISSET(cpu, &allowed)) {
                    continue;
                }
                const long khz = cpu_max_freq_khz(cpu);
                if (chosen < 0 || khz > chosen_khz) {
                    chosen = cpu;
                    chosen_khz = khz;
                }
            }
        }
        if (chosen >= 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(chosen, &set);
            const bool ok = sched_setaffinity(0, sizeof set, &set) == 0;
            const int error = errno;
            if (!ok) {
                std::fprintf(stderr, "warning: cannot pin to CPU %d: %s; timings may be noisy\n",
                             chosen, std::generic_category().message(error).c_str());
            } else if (!json_mode()) {
                if (chosen_khz > 0) {
                    std::printf("benchmark pinned to CPU %d (max %.0f MHz)\n", chosen,
                                static_cast<double>(chosen_khz) / 1000.0);
                } else {
                    std::printf("benchmark pinned to CPU %d\n", chosen);
                }
            }
        }
    }
#endif
    const auto t0 = Clock::now();
    volatile std::uint64_t x = 0;
    while (ns_since(t0) < 300e6) {
        ++x;  // ~300 ms: reach sustained frequency before timing anything
    }
}

// Opportunistic per-process hardware counter (cycles or instructions), if the kernel allows
// unprivileged self-monitoring. Returns a perf fd, or -1 to fall back / omit.
inline int open_counter(std::uint64_t config, std::uint32_t type = PERF_TYPE_HARDWARE) {
    perf_event_attr attr;
    std::memset(&attr, 0, sizeof attr);
    attr.type = type;
    attr.size = sizeof attr;
    attr.config = config;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    return static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0UL));
}

// RAPIDPROTO_BENCH_EVENT=<name> adds ONE extra counter, measured over exactly the region the
// harness already times, and reports it per arm as `xtra/B`.
//
// Why per-arm rather than `perf stat`: perf stat counts the whole process -- payload generation,
// every arm, setup -- so the measured region is a small slice of it and any effect is diluted
// beyond recognition. Attributing a stall to a specific arm needs the counter scoped to that arm.
//
// Names map to the portable PERF_TYPE_HW_CACHE encoding (cache id | op << 8 | result << 16).
inline int open_named_event(const char* name) {
    const auto cache = [](std::uint64_t id, std::uint64_t op, std::uint64_t result) {
        return id | (op << 8) | (result << 16);
    };
    const std::string_view n(name);
    if (n == "l1d-miss") {
        return open_counter(cache(PERF_COUNT_HW_CACHE_L1D, PERF_COUNT_HW_CACHE_OP_READ,
                                  PERF_COUNT_HW_CACHE_RESULT_MISS),
                            PERF_TYPE_HW_CACHE);
    }
    if (n == "llc-miss") {
        return open_counter(cache(PERF_COUNT_HW_CACHE_LL, PERF_COUNT_HW_CACHE_OP_READ,
                                  PERF_COUNT_HW_CACHE_RESULT_MISS),
                            PERF_TYPE_HW_CACHE);
    }
    if (n == "dtlb-miss") {
        return open_counter(cache(PERF_COUNT_HW_CACHE_DTLB, PERF_COUNT_HW_CACHE_OP_READ,
                                  PERF_COUNT_HW_CACHE_RESULT_MISS),
                            PERF_TYPE_HW_CACHE);
    }
    if (n == "branch-miss") {
        return open_counter(PERF_COUNT_HW_BRANCH_MISSES);
    }
    std::fprintf(stderr,
                 "warning: RAPIDPROTO_BENCH_EVENT '%s' isn't an event the harness counts; the "
                 "run goes on without xtra/B\n"
                 "note: set it to l1d-miss, llc-miss, dtlb-miss or branch-miss\n",
                 name);
    return -1;
}

// Cycles are frequency-invariant but NOT placement-invariant (a function's cyc/B shifts with its
// address/alignment across builds). Retired INSTRUCTIONS are deterministic and placement-invariant:
// if two arms differ in ins/B the code genuinely differs; if only cyc/B differs, suspect placement.
struct Counters {
    int cyc = -1;
    int instr = -1;
    int xtra = -1;  // optional, RAPIDPROTO_BENCH_EVENT
};
// Prepared once (function-local static), shared by every run() call in the process.
//
// A failure here is silent otherwise: cyc/B and ins/B just read "n/a", and the sampling loop's
// convergence test falls back from cycles to wall-nanoseconds, so the numbers get quietly worse
// rather than absent -- and the setting does not survive a reboot, so it comes back silently.
inline Counters metric_fds() {
    static const Counters c = [] {
        prepare_env();
        const char* extra = std::getenv("RAPIDPROTO_BENCH_EVENT");
        const Counters got{open_counter(PERF_COUNT_HW_CPU_CYCLES),
                           open_counter(PERF_COUNT_HW_INSTRUCTIONS),
                           extra ? open_named_event(extra) : -1};
#if defined(__linux__)
        // sample() reads the counters only when the cycle counter works, and run() takes the
        // ratios from cycles, so losing that one costs both figures and the cycle-based ratios.
        if (got.cyc < 0) {
            std::fprintf(stderr,
                         "warning: %s unavailable, so there are no cyc/B or ins/B figures and "
                         "the ratios use wall-clock time\n",
                         got.instr < 0 ? "the hardware counters are" : "the cycle counter is");
            if (got.instr < 0) {
                std::fprintf(stderr,
                             "note: if kernel.perf_event_paranoid is above 2, sudo sysctl -w "
                             "kernel.perf_event_paranoid=2 allows them until the next reboot\n");
            }
        } else if (got.instr < 0) {
            std::fprintf(stderr,
                         "warning: the instruction counter is unavailable, so there are no ins/B "
                         "figures\n");
        }
#endif
        return got;
    }();
    return c;
}

// RAPIDPROTO_BENCH_JSON=1 makes run() emit one NDJSON record per (scenario, arm) instead of the pretty
// table (for tooling: tests/bench.py). The bench mains suppress their human legend in this mode.
inline bool json_mode() {
    static const bool on = std::getenv("RAPIDPROTO_BENCH_JSON") != nullptr;
    return on;
}

// RAPIDPROTO_BENCH_ONLY=<substring> runs only the scenarios whose name contains it. A full suite takes
// minutes per bench, which makes investigating ONE scenario over many repetitions impractical. Unset
// (the default) runs everything.
inline bool scenario_selected(const char* scenario) {
    static const char* only = std::getenv("RAPIDPROTO_BENCH_ONLY");
    return only == nullptr || *only == '\0' ||
           std::string_view(scenario).find(only) != std::string_view::npos;
}

struct Cost {
    double ns;
    double cyc;    // -1 when no perf counter
    double instr;  // -1 when no instructions counter
    double xtra;   // -1 unless RAPIDPROTO_BENCH_EVENT selected one
};
// `calls` back-to-back calls of `f`, their checksums summed.
inline std::uint64_t call_n(const Work& f, std::size_t calls) {
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < calls; ++i) {
        sum += f();
    }
    return sum;
}

// One timed sample of `calls` calls.
inline Cost sample(Counters cnt, const Work& f, std::uint64_t& out, std::size_t calls) {
#if defined(__linux__)
    if (cnt.cyc >= 0) {
        ioctl(cnt.cyc, PERF_EVENT_IOC_RESET, 0);
        ioctl(cnt.instr, PERF_EVENT_IOC_RESET, 0);  // ioctl on -1 is a harmless no-op (EBADF)
        ioctl(cnt.xtra, PERF_EVENT_IOC_RESET, 0);
        ioctl(cnt.cyc, PERF_EVENT_IOC_ENABLE, 0);
        ioctl(cnt.instr, PERF_EVENT_IOC_ENABLE, 0);
        ioctl(cnt.xtra, PERF_EVENT_IOC_ENABLE, 0);
        const auto t0 = Clock::now();
        out = call_n(f, calls);
        const double ns = ns_since(t0);
        ioctl(cnt.cyc, PERF_EVENT_IOC_DISABLE, 0);
        ioctl(cnt.instr, PERF_EVENT_IOC_DISABLE, 0);
        ioctl(cnt.xtra, PERF_EVENT_IOC_DISABLE, 0);
        long long c = 0;
        if (read(cnt.cyc, &c, sizeof c) != static_cast<ssize_t>(sizeof c)) {
            c = 0;
        }
        long long ins = 0;
        if (cnt.instr < 0 ||
            read(cnt.instr, &ins, sizeof ins) != static_cast<ssize_t>(sizeof ins)) {
            ins = -1;
        }
        long long xt = 0;
        if (cnt.xtra < 0 || read(cnt.xtra, &xt, sizeof xt) != static_cast<ssize_t>(sizeof xt)) {
            xt = -1;
        }
        return {ns, static_cast<double>(c), static_cast<double>(ins), static_cast<double>(xt)};
    }
#endif
    (void)cnt;
    const auto t0 = Clock::now();
    out = call_n(f, calls);
    return {ns_since(t0), -1.0, -1.0, -1.0};
}

// An arm over a POOL of buffers: each call decodes the whole pool once and sums the checksums. run()
// reports the median sample, which only means something when every sample is the same workload; one
// buffer per sample from a pool whose buffers differ in cost would report its most common buffer, not
// the pool. Pass the pool's total size as run()'s `byte_size`. `pool` must outlive the arm.
template <class Buffer, class Decode>
Work pool_pass(const std::vector<Buffer>& pool, Decode decode) {
    return [&pool, decode]() mutable {
        std::uint64_t sum = 0;
        for (const Buffer& b : pool) {
            sum += decode(b);
        }
        return sum;
    };
}
// A temporary pool would dangle inside the returned arm.
template <class Buffer, class Decode>
Work pool_pass(const std::vector<Buffer>&& pool, Decode decode) = delete;

struct Stat {
    double mean;
    double median;
    double ci_half;  // 95% half-width of the mean
};
inline Stat stat(std::vector<double> v) {
    const auto n = static_cast<double>(v.size());
    double mean = 0;
    for (const double x : v) {
        mean += x;
    }
    mean /= n;
    double var = 0;
    for (const double x : v) {
        var += (x - mean) * (x - mean);
    }
    var /= (v.size() > 1 ? n - 1 : 1);
    std::sort(v.begin(), v.end());
    return {mean, v[v.size() / 2], 1.96 * std::sqrt(var / n)};
}

// Measure every arm over one op of `byte_size` bytes and print a table. Arm 0 is the BASELINE; each
// other arm is reported as an absolute rate AND as a drift-invariant cost ratio to the baseline with
// a significance verdict. Returns the count of arms whose checksum disagreed with arm 0.
// [[nodiscard]]: a silently dropped verdict is exactly how the arena bench's cross-check claim once
// went false -- make the next dropped one a warning, which the gate's build-output check fails on
// (the benches are not -Werror builds).
// A scenario whose single round costs seconds (the OSM passes) widens `budget_ns` and lowers
// `min_rounds`, so it still gets more than one convergence check within its budget. The budget never
// stops a run before its first check (up to 20 s).
[[nodiscard]] inline int run(const char* scenario, double byte_size, const std::vector<Arm>& arms,
                             double budget_ns = 3.0e9, std::size_t min_rounds = 17) {
    if (!scenario_selected(scenario)) {
        return 0;
    }
    const std::size_t n = arms.size();
    const Counters cnt = metric_fds();
    const bool cyc = cnt.cyc >= 0;
    const bool ins = cnt.instr >= 0;
    // A ratio's verdict is CONFIDENT once the effect is clearly non-zero (|mean-1| > 3 CI, so the
    // sign and rough size are settled) OR the CI is tight enough to confidently call it a wash. We
    // sample until every arm is confident, then stop; we only warn "noisy" if the budget runs out
    // while some arm is still ambiguous. (Chasing an absolute CI floor over-samples clear wins and
    // false-flags them as noisy.)
    constexpr double kNullTol = 0.003;  // CI half-width under 0.3% => confidently a wash
    const auto confident = [](const Stat& sr) {
        return std::fabs(sr.mean - 1.0) > 3.0 * sr.ci_half || sr.ci_half / sr.mean < kNullTol;
    };

    std::vector<std::vector<double>> ns_s(n), cyc_s(n), instr_s(n), xtra_s(n), ratio(n);
    std::vector<std::uint64_t> sums(n, 0);

    std::uint64_t junk = 0;
    // The first warm-up round makes one call per arm, then the baseline's single call is timed.
    for (const auto& a : arms) {
        sample(cnt, a.fn, junk, 1);
    }
    // A sample is as many back-to-back calls as make the baseline's sample take about kMinSampleNs,
    // the same count for every arm and the same target as the Rust runner. One call on a small
    // payload (google_message1 is 228 bytes) is too short to time alone: the clock reads, the counter
    // ioctls and a cold start would weigh on it. The count still comes from timing single calls,
    // which carry that overhead, so a tiny payload's sample comes out shorter (google_message1's is
    // about 7 ms).
    constexpr double kMinSampleNs = 10.0e6;
    double base_ns = sample(cnt, arms[0].fn, junk, 1).ns;
    if (base_ns < kMinSampleNs) {
        std::vector<double> t(5);
        for (double& x : t) {
            x = sample(cnt, arms[0].fn, junk, 1).ns;
        }
        base_ns = stat(t).median;
    }
    const auto calls =
        static_cast<std::size_t>(std::max(1.0, std::ceil(kMinSampleNs / std::max(base_ns, 1.0))));
    const double sample_bytes = byte_size * static_cast<double>(calls);

    // Warm caches / predictors for every arm: one round of full samples, each already many calls.
    for (const auto& a : arms) {
        sample(cnt, a.fn, junk, calls);
    }
    // `min_rounds` is the floor before the first convergence check; a null (wash) result
    // self-extends for a tighter CI. Samples of ~10 ms are steady enough that the default's 17
    // rounds settle a ratio.
    // Until the first check the budget stretches up to kMaxBudgetNs: a scenario with long rounds
    // would otherwise stop on it with a CI from a handful of samples and no check at all.
    constexpr double kMaxBudgetNs = 20.0e9;
    bool checked = false;

    const auto start = Clock::now();
    bool converged = false;
    for (std::size_t round = 0; !converged; ++round) {
        std::vector<Cost> costs(n);
        for (std::size_t j = 0; j < n; ++j) {
            const std::size_t k = (j + round) % n;  // rotate start each round: cancels slot bias
            std::uint64_t s = 0;
            costs[k] = sample(cnt, arms[k].fn, s, calls);
            sums[k] = s;
            ns_s[k].push_back(costs[k].ns);
            if (cyc) {
                cyc_s[k].push_back(costs[k].cyc);
            }
            if (ins) {
                instr_s[k].push_back(costs[k].instr);
            }
            if (costs[k].xtra >= 0) {
                xtra_s[k].push_back(costs[k].xtra);
            }
        }
        // A counter can OPEN and still never count (VMs without an exposed PMU read 0); all-zero
        // cycles otherwise left every ratio vector empty and the median of an empty vector is
        // out-of-bounds. The fallback to wall time is WHOLE-round: one arm reading 0 cycles while
        // another reads real ones must not put ns over cycles in the same ratio.
        bool cyc_ok = cyc;
        for (std::size_t k = 0; cyc_ok && k < n; ++k) {
            cyc_ok = costs[k].cyc > 0;
        }
        // A threaded arm's cycles are main-thread-only (see Arm::threaded): wall time is the one
        // metric every arm accrues fully, so it becomes the whole scenario's primary cost.
        bool wall_primary = false;
        for (const Arm& a : arms) {
            wall_primary = wall_primary || a.threaded;
        }
        std::vector<double> prim(n);  // this round's primary cost per arm
        for (std::size_t k = 0; k < n; ++k) {
            prim[k] = (cyc_ok && !wall_primary) ? costs[k].cyc : costs[k].ns;
        }
        for (std::size_t k = 1; k < n; ++k) {
            if (prim[0] > 0) {
                ratio[k].push_back(prim[k] / prim[0]);
            }
        }
        if (round + 1 >= min_rounds && round % 8 == 0) {
            checked = true;
            converged = true;
            for (std::size_t k = 1; k < n; ++k) {
                converged = converged && confident(stat(ratio[k]));
            }
        }
        if (ns_since(start) > (checked ? budget_ns : std::max(budget_ns, kMaxBudgetNs))) {
            break;
        }
    }
    const double elapsed_ns = ns_since(start);

    // A sample's checksum is the sum over its `calls` calls, so a difference d in every call drops
    // out when calls * d wraps to 0 (d = 2^63 with an even count, say). One untimed call per arm
    // compares single checksums too.
    std::vector<std::uint64_t> single(n, 0);
    for (std::size_t k = 0; k < n; ++k) {
        single[k] = call_n(arms[k].fn, 1);
    }

    int bad = 0;
    bool ambiguous = false;
    for (std::size_t k = 0; k < n; ++k) {
        const bool ok = sums[k] == sums[0] && single[k] == single[0];
        bad += ok ? 0 : 1;
        const Stat sns = stat(ns_s[k]);
        const double gb_s = sample_bytes / sns.median;
        // Counter-based per-byte costs are undefined for a threaded arm (main thread only).
        const bool counters_valid = !arms[k].threaded;
        const double cyc_b = cyc && counters_valid ? stat(cyc_s[k]).median / sample_bytes : -1.0;
        const double ins_b = ins && counters_valid ? stat(instr_s[k]).median / sample_bytes : -1.0;
        const double xtra_b = xtra_s[k].empty() ? -1.0 : stat(xtra_s[k]).median / sample_bytes;
        // For arm 0 (baseline) there is no ratio; for k>0, `vs_base` is the throughput gain over it.
        double vs_base = 0.0;
        double band = 0.0;
        const char* verdict = "baseline";
        if (k != 0) {
            const Stat sr = stat(ratio[k]);
            vs_base = (1.0 / sr.mean - 1.0) * 100.0;  // + => arm k out-throughputs the baseline
            band = (sr.ci_half / sr.mean) * 100.0;
            ambiguous = ambiguous || !confident(sr);
            // Three-way verdict: "noise" = CI spans zero (indistinguishable); "flat" = real but under
            // 0.5% (settled, practically nil); "SIG" = real and meaningful. A bare statistical test
            // would stamp a 0.1% delta "SIG".
            verdict =
                std::fabs(vs_base) <= band ? "noise" : (std::fabs(vs_base) < 0.5 ? "flat" : "SIG");
        }
        if (json_mode()) {
            std::printf(
                R"({"rec":"arm","scenario":"%s","arm":"%s","bytes":%.0f,"calls":%zu,"baseline":%s,)"
                R"("gb_s":%.5f,)",
                scenario, arms[k].label, byte_size, calls, k == 0 ? "true" : "false", gb_s);
            if (cyc_b >= 0) {
                std::printf(R"("cyc_b":%.5f,)", cyc_b);
            } else {
                std::printf(R"("cyc_b":null,)");
            }
            if (ins_b >= 0) {
                std::printf(R"("ins_b":%.5f,)", ins_b);
            } else {
                std::printf(R"("ins_b":null,)");
            }
            if (xtra_b >= 0) {
                std::printf(R"("xtra_b":%.6f,)", xtra_b);
            }
            std::printf(R"("vs_base_pct":%.3f,"ci_pct":%.3f,"verdict":"%s","ok":%s})"
                        "\n",
                        vs_base, band, verdict, ok ? "true" : "false");
            continue;
        }
        char rate[112];
        std::size_t at = 0;
        // snprintf returns the length it WOULD have written, so advancing by it unclamped can run
        // past the buffer and hand the next call a wrapped size_t. Clamp after every write.
        const auto advance = [&](int written) {
            const std::size_t n = written < 0 ? 0U : static_cast<std::size_t>(written);
            at = at + n < sizeof rate ? at + n : sizeof rate - 1;
        };
        advance(std::snprintf(rate + at, sizeof rate - at, "%6.3f GB/s", gb_s));
        if (cyc_b >= 0) {
            advance(std::snprintf(rate + at, sizeof rate - at, " %5.2f cyc/B", cyc_b));
        } else if (cyc && arms[k].threaded) {
            // counters exist but see only the calling thread -- say why the column is absent
            advance(std::snprintf(rate + at, sizeof rate - at, " (multi-thread)"));
        }
        if (ins_b >= 0) {
            advance(std::snprintf(rate + at, sizeof rate - at, " %6.1f ins/B", ins_b));
        }
        if (xtra_b >= 0) {  // RAPIDPROTO_BENCH_EVENT; absent unless one was requested
            advance(std::snprintf(rate + at, sizeof rate - at, " %9.2e xtra/B", xtra_b));
        }
        char cmp[80];
        if (k == 0) {
            std::snprintf(cmp, sizeof cmp, "(baseline)");
        } else {
            std::snprintf(cmp, sizeof cmp, "vs %s %+6.1f%% +-%.1f%% [%s]", arms[0].label, vs_base,
                          band, verdict);
        }
        std::printf("  %-16s %-11s %-37s %-34s%s\n", scenario, arms[k].label, rate, cmp,
                    ok ? "" : "  checksum mismatch");
    }
    if (ambiguous && !json_mode()) {
        std::printf(
            "  %-16s noisy: a ratio hadn't settled after %.0f s; close other programs, plug a"
            " laptop in and let it cool, and run tests/bench_box.sh setup\n",
            scenario, elapsed_ns / 1e9);
    }
    return bad;
}

}  // namespace rpbench
