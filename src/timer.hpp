// timer.hpp — rdtsc 包装 + TSC 频率自校准 + 简易统计
// 题面要"统计指标时考虑打点函数自身延迟"，所以这里自校准 rdtsc-pair
// 的开销，从每个样本里减掉。
#pragma once
#include "spsc.hpp"
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

namespace spsc {

// lfence + rdtsc：Intel 白皮书推荐的"low overhead serializing rdtsc"
// 比 mfence (50 cycle) 便宜，又比裸 rdtsc 准确。
static inline u64 rdtsc_s() {
#if defined(__x86_64__)
    unsigned lo, hi;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((u64)hi << 32) | lo;
#else
    return 0;
#endif
}

// 裸 rdtsc，无 fence；只在 calibration 时图快用一下。
static inline u64 rdtsc_raw() {
#if defined(__x86_64__)
    unsigned lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
#else
    return 0;
#endif
}

// 绑核
static inline int pin(int cpu) {
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s);
    return pthread_setaffinity_np(pthread_self(), sizeof(s), &s);
}

// 统计 —— 就用最朴素的排序求百分位
struct Stats {
    u64 n, min_, max_, mean_;
    u64 p50, p90, p95, p99, p999;
};

static int cmp_u64_(const void* a, const void* b) {
    u64 x = *(const u64*)a, y = *(const u64*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static inline Stats summarize(u64* xs, u64 n) {
    Stats s{};
    s.n = n;
    if(!n) return s;
    qsort(xs, n, sizeof(u64), cmp_u64_);
    s.min_ = xs[0];
    s.max_ = xs[n-1];
    u64 pct[5] = {50, 90, 95, 99, 999};
    u64 idx[5];
    for(int i = 0; i < 4; ++i) idx[i] = (u64)(n * pct[i] / 100);
    idx[4] = (u64)(n * 999 / 1000); if(idx[4] >= n) idx[4] = n - 1;
    s.p50 = xs[idx[0]];
    s.p90 = xs[idx[1]];
    s.p95 = xs[idx[2]];
    s.p99 = xs[idx[3]];
    s.p999 = xs[idx[4]];
    u64 sum = 0;
    for(u64 i = 0; i < n; ++i) sum += xs[i];
    s.mean_ = sum / n;
    return s;
}

// 自校准 rdtsc-pair 开销 + 测 TSC 频率
struct Timer {
    u64    freq_hz   = 3'000'000'000ULL;
    double ns_per_c  = 1.0 / 3.0;
    u64    overhead  = 0;

    Timer() { cal_freq_(); cal_overhead_(); }

    u64 cycles_to_ns(u64 c) const { return (u64)((double)c * ns_per_c); }
    u64 minus_overhead(u64 raw) const { return raw > overhead ? raw - overhead : 0; }
    u64 to_ns(u64 raw) const { return cycles_to_ns(minus_overhead(raw)); }

private:
    // TSC 频率：拿 100ms 的 CLOCK_MONOTONIC 时长跨度去除以 TSC tick 数
    // 量。跑 5 轮取最大，避开偶尔的 slow tick。
    void cal_freq_() {
        const long target_ns = 100'000'000;
        u64 best = 0;
        for(int r = 0; r < 5; ++r) {
            timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            u64 c0 = rdtsc_raw();
            for(;;) {
                clock_gettime(CLOCK_MONOTONIC, &t1);
                long d = (t1.tv_sec - t0.tv_sec) * 1'000'000'000L
                       + (t1.tv_nsec - t0.tv_nsec);
                if(d >= target_ns) break;
            }
            u64 c1 = rdtsc_raw();
            long d = (t1.tv_sec - t0.tv_sec) * 1'000'000'000L
                   + (t1.tv_nsec - t0.tv_nsec);
            if(d > 0) {
                u64 f = (u64)((double)(c1 - c0) * 1e9 / (double)d);
                if(f > best) best = f;
            }
        }
        freq_hz  = best ? best : 3'000'000'000ULL;
        ns_per_c = 1e9 / (double)freq_hz;
    }

    // 背靠背的 lfence+rdtsc 两次，差值就是单 pair 的开销。取中位避坏样本。
    void cal_overhead_() {
        const int N = 4096;
        u64 buf[N];
        for(int i = 0; i < N; ++i) {
            u64 a = rdtsc_s();
            __asm__ __volatile__("" ::: "memory");
            u64 b = rdtsc_s();
            buf[i] = b - a;
        }
        qsort(buf, N, sizeof(u64), cmp_u64_);
        overhead = buf[N/2];
    }
};

} // namespace spsc
