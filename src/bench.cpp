// bench.cpp — SPSC ring 的延迟基准
//
// 题面给两个必跑场景：
//   A. 每 500ms 入一条，连推 600 条；统计单条入队-出队延迟
//   B. 每 500ms 入两条，连推 600 条
// 自己再加几个：
//   S. 单线程 push/pop 微基准（去掉跨核 cache 流量）
//   P. 跨核 1-deep ping-pong（rate-matched，无队列深度偏置）
//   C. 一次性入 600（看队列在塞满情况下的表现）
//   D. 10 条一波，无间隔
//   E. 每 100us 一条（介于 A 和 C 之间）

#include "spsc.hpp"
#include "msgs.hpp"
#include "timer.hpp"

#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <sys/mman.h>

using namespace spsc;

// ------------------------------------------------------------------
// 硬件配置：题面机器 i9-10980XE, 18C/1NUMA, HT off, isolcpus=9-17
//   默认 prod=9 cons=11 (隔一个核, 同 L3)
//   --prod N --cons M 覆盖命令行
// ------------------------------------------------------------------
static int PROD_CORE = 9;
static int CONS_CORE = 11;
static constexpr u64 MSG_N     = 600;
static constexpr u64 RING_CAP  = 1024;   // 比 600 大就够

// timestamp 数组开足 8192，给 P 场景的 4096 + warmup 留地方
static constexpr u64 TS_N = 8192;
alignas(64) static u64 g_tx[TS_N];   // producer 推之前打的点
alignas(64) static u64 g_rx[TS_N];   // consumer 拉之后打的点

// ------------------------------------------------------------------
// 输出
// ------------------------------------------------------------------
static void print(const char* name, const Stats& s) {
    printf("  [%s]\n", name);
    printf("    samples : %llu\n", (unsigned long long)s.n);
    printf("    min     : %llu ns\n", (unsigned long long)s.min_);
    printf("    p50     : %llu ns   <-- median\n", (unsigned long long)s.p50);
    printf("    p90     : %llu ns\n", (unsigned long long)s.p90);
    printf("    p95     : %llu ns\n", (unsigned long long)s.p95);
    printf("    p99     : %llu ns\n", (unsigned long long)s.p99);
    printf("    p99.9   : %llu ns\n", (unsigned long long)s.p999);
    printf("    max     : %llu ns\n", (unsigned long long)s.max_);
    printf("    mean    : %llu ns\n", (unsigned long long)s.mean_);
    printf("\n");
}

// ------------------------------------------------------------------
// Scenario 配置
// ------------------------------------------------------------------
struct Scn {
    const char* name;
    u64  total;       // 推几条
    u64  batch;       // 一波几条
    long gap_us;      // 每波之间睡多久
    bool prefetch;    // consumer 是否做长闲置 prefetch（只在 gap 大时有用）
};

// 给两个线程之间共享的小握手区
struct Sync {
    volatile bool start;
    volatile bool ready;
    volatile u64  popped;
    char _pad[64 - 1 - 1 - 8];
};

// ------------------------------------------------------------------
// Consumer 的两个版本：带 prefetch / 不带
// 编译期模板特化，让带分支的版本只用在长闲置场景，不污染 tight 路径。
// ------------------------------------------------------------------
template<bool DoPrefetch>
static void* consumer_tpl(Ring<Env>* r, Sync* sy, u64 total) {
    pin(CONS_CORE);
    sy->ready = true;                    // 我准备好了，producer 可以发了
    while(!sy->start) pause_();

    u64 n = 0;
    u64 idle = 0;
    Env tmp;
    while(n < total) {
        if(r->try_pop(tmp)) {
            g_rx[n] = rdtsc_raw();
            ++n;
            sy->popped = n;
            if constexpr(DoPrefetch) idle = 0;
        } else {
            if constexpr(DoPrefetch) {
                // 间隔 500ms 的场景下，cell payload 行会被 RCU / 后台
                // 活动驱逐出 L1d。这里每 256 个 spin 戳一下让它回 L1。
                // 前 256 个 spin 不做，避免 hot 切换瞬间多花钱。
                if(++idle > 256 && (idle & 0xff) == 0) r->warm();
            }
            pause_();
        }
    }
    return nullptr;
}
static void* consumer_pf  (void* a) {
    auto** args = (void**)a;
    return consumer_tpl<true >((Ring<Env>*)args[0], (Sync*)args[1], (u64)args[2]);
}
static void* consumer_nopf(void* a) {
    auto** args = (void**)a;
    return consumer_tpl<false>((Ring<Env>*)args[0], (Sync*)args[1], (u64)args[2]);
}

// ------------------------------------------------------------------
// 跑一个 Scenario
// ------------------------------------------------------------------
static void run(Ring<Env>& r, Env* msgs, const Scn& cfg, const Timer& tm) {
    printf("=== %s ===\n", cfg.name);

    // 清队列
    Env junk;
    while(r.try_pop(junk)) {}
    memset(g_tx, 0, sizeof(u64) * cfg.total);
    memset(g_rx, 0, sizeof(u64) * cfg.total);

    Sync sy{};
    void* args[3] = { &r, &sy, (void*)cfg.total };

    pthread_t th;
    pthread_create(&th, nullptr,
                   cfg.prefetch ? consumer_pf : consumer_nopf, args);

    pin(PROD_CORE);

    // 等 consumer 真的进入 spin loop 再开测
    // 不等的话 pthread_create 到 first spin 在这台 CentOS 7 上要 ~13ms
    // 一致地加到每个样本上 → 第一版 p50 看起来 12ms+，吃了大亏
    while(!sy.ready) pause_();
    sy.start = true;

    u64 sent = 0;
    while(sent < cfg.total) {
        u64 end = sent + cfg.batch;
        if(end > cfg.total) end = cfg.total;
        for(u64 i = sent; i < end; ++i) {
            g_tx[i] = rdtsc_raw();
            r.push_blocking(msgs[i]);
        }
        sent = end;
        if(cfg.gap_us > 0 && sent < cfg.total) {
            timespec ts{ cfg.gap_us / 1'000'000,
                        (cfg.gap_us % 1'000'000) * 1000 };
            nanosleep(&ts, nullptr);
        }
    }

    pthread_join(th, nullptr);

    // 算延迟 ns。丢第一条（warmup）。
    static u64 ns[TS_N];
    u64 drop = cfg.total > 8 ? 1 : 0;
    u64 m = cfg.total - drop;
    for(u64 i = 0; i < m; ++i) {
        u64 a = g_tx[i + drop], b = g_rx[i + drop];
        u64 c = b > a ? b - a : 0;
        ns[i] = tm.to_ns(c);
    }
    print(cfg.name, summarize(ns, m));

    // checksum 防 dead store
    u64 cs = 0;
    for(u64 i = 0; i < cfg.total; ++i) cs = checksum(msgs[i], cs);
    printf("  checksum: 0x%016llx\n\n", (unsigned long long)cs);
}

// ------------------------------------------------------------------
// 单线程 micro：同一个线程 push 完立刻 pop
// 测的是 try_push / try_pop 自身指令成本，**不含跨核流量**
// ------------------------------------------------------------------
static void run_micro(Ring<Env>& r, Env* msgs, const Timer& tm) {
    printf("=== Scenario S: single-thread micro ===\n");
    pin(PROD_CORE);

    const int N = 4096;
    static u64 a_ns[N], b_ns[N], rt_ns[N];
    Env out;

    // warm cache
    for(int i = 0; i < 256; ++i) {
        (void)r.try_push(msgs[i % MSG_N]);
        (void)r.try_pop(out);
    }

    for(int i = 0; i < N; ++i) {
        u64 t0 = rdtsc_s();
        r.push_blocking(msgs[i % MSG_N]);
        u64 t1 = rdtsc_s();
        r.pop_blocking(out);
        u64 t2 = rdtsc_s();
        a_ns[i]  = tm.to_ns(t1 - t0);
        b_ns[i]  = tm.to_ns(t2 - t1);
        rt_ns[i] = tm.to_ns(t2 - t0);
    }
    print("push", summarize(a_ns, N));
    print("pop",  summarize(b_ns, N));
    print("push+pop", summarize(rt_ns, N));
}

// ------------------------------------------------------------------
// 跨核 ping-pong：producer 推一条等 consumer pop 完再推下一条
// rate-matched，没有队列深度偏置，看的是裸跨核延迟
// ------------------------------------------------------------------
struct PpArgs { Ring<Env>* r; Sync* s; u64 total; };
static void* pingpong_cons(void* a) {
    auto* p = (PpArgs*)a;
    pin(CONS_CORE);
    p->s->ready = true;
    while(!p->s->start) pause_();
    u64 n = 0; Env tmp;
    while(n < p->total) {
        if(p->r->try_pop(tmp)) {
            g_rx[n] = rdtsc_raw();
            ++n;
            p->s->popped = n;
        } else {
            pause_();   // tight loop, 不做 prefetch
        }
    }
    return nullptr;
}

static void run_pp(Ring<Env>& r, Env* msgs, const Timer& tm, u64 N = 4096) {
    printf("=== Scenario P: cross-core ping-pong ===\n");
    Env junk; while(r.try_pop(junk)) {}

    const u64 WARMUP = 256;
    const u64 total  = N + WARMUP;
    Sync sy{};
    PpArgs args{&r, &sy, total};

    pthread_t th;
    pthread_create(&th, nullptr, pingpong_cons, &args);

    pin(PROD_CORE);
    while(!sy.ready) pause_();
    sy.start = true;

    for(u64 i = 0; i < total; ++i) {
        g_tx[i] = rdtsc_raw();
        r.push_blocking(msgs[i % MSG_N]);
        while(sy.popped <= i) pause_();
    }
    pthread_join(th, nullptr);

    static u64 ns[8192];
    for(u64 i = 0; i < N; ++i) {
        u64 a = g_tx[i + WARMUP], b = g_rx[i + WARMUP];
        u64 c = b > a ? b - a : 0;
        ns[i] = tm.to_ns(c);
    }
    print("ping-pong", summarize(ns, N));
}

// ------------------------------------------------------------------
static bool has(int ac, char** av, const char* f) {
    for(int i = 1; i < ac; ++i) if(strcmp(av[i], f) == 0) return true;
    return false;
}

int main(int ac, char** av) {
    bool quick = has(ac, av, "--quick");
    for (int i = 1; i < ac; ++i) {
        if (!strcmp(av[i], "--prod") && i + 1 < ac) PROD_CORE = atoi(av[++i]);
        if (!strcmp(av[i], "--cons") && i + 1 < ac) CONS_CORE = atoi(av[++i]);
        if (!strcmp(av[i], "--quiet")) quick = true;
    }

    // -- p99 measurement hygiene (Tier 3) --
    { sched_param sp{ .sched_priority = 90 };
      pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp); }
    mlockall(MCL_CURRENT | MCL_FUTURE);
    int dma_fd = ::open("/dev/cpu_dma_latency", O_WRONLY);
    if(dma_fd >= 0) { u32 v = 0; (void)::write(dma_fd, &v, 4); }

    printf("==== SPSC bench (spsc::Ring<T, UseShadow=true>) ====\n");
    printf("Env size       : %lu B\n", sizeof(Env));
    printf("Ring capacity  : %llu\n", (unsigned long long)RING_CAP);
    printf("Producer / Cons: cpu %d / %d\n\n", PROD_CORE, CONS_CORE);

    Timer tm;
    printf("TSC freq       : %llu Hz (%.2f GHz)\n",
           (unsigned long long)tm.freq_hz, tm.freq_hz / 1e9);
    printf("rdtsc overhead : %llu cyc (%.1f ns)\n\n",
           (unsigned long long)tm.overhead, tm.overhead * tm.ns_per_c);

    Env* msgs = (Env*)aligned_alloc(64, sizeof(Env) * MSG_N);
    gen_msgs(msgs, MSG_N);
    Ring<Env> r(RING_CAP);

    run_micro(r, msgs, tm);
    run_pp   (r, msgs, tm);

    if(!quick) {
        Scn a{"Scenario A: 1 msg / 500ms",  MSG_N, 1, 500'000, true};  run(r, msgs, a, tm);
        Scn b{"Scenario B: 2 msgs / 500ms", MSG_N, 2, 500'000, true};  run(r, msgs, b, tm);
    }
    Scn c{"Scenario C: burst 600 (no gap)", MSG_N, MSG_N, 0,    false}; run(r, msgs, c, tm);
    Scn d{"Scenario D: 10-burst no gap",    MSG_N, 10,   0,     false}; run(r, msgs, d, tm);
    Scn e{"Scenario E: 1 msg / 100us",      MSG_N, 1,    100,   true};  run(r, msgs, e, tm);

    // === Batch API (new in v2) ===
    {
        printf("=== Scenario F: batch-8 push/pop (shadow cursor) ===\n");
        static u64 b_ns[MSG_N];
        Env b_buf[128];
        Sync sy{};

        struct Bp { Ring<Env>* r; Sync* s; u64 n; Env* buf; };
        auto bcons = [](void* a) -> void* {
            auto* p = (Bp*)a;
            pin(CONS_CORE); p->s->ready = true;
            while(!p->s->start) pause_();
            u64 rx = 0;
            while(rx < p->n) {
                u64 got = p->r->try_pop_batch(p->buf, 8);
                if(!got) continue;
                u64 t = rdtsc_raw();
                for(u64 j = 0; j < got; ++j) g_rx[rx + j] = t;
                rx += got;
            }
            return nullptr;
        };
        Bp bpa{&r, &sy, MSG_N, b_buf};
        pthread_t th;
        pthread_create(&th, nullptr, bcons, &bpa);

        pin(PROD_CORE);
        while(!sy.ready) pause_(); sy.start = true;
        for(u64 i = 0; i < MSG_N; i += 8) {
            u64 n = 8 < (MSG_N - i) ? 8 : (MSG_N - i);
            u64 t0 = rdtsc_raw();
            while(r.try_push_batch(msgs + i, n) != n) pause_();
            u64 t1 = rdtsc_raw();
            for(u64 j = 0; j < n; ++j) g_tx[i + j] = t0;
            u64 am = (t1 - t0 + n - 1) / n;
            b_ns[i / 8] = tm.to_ns(am);
        }
        pthread_join(th, nullptr);
        print("batch-8 push amortised (producer-side)", summarize(b_ns, MSG_N / 8));
    }

    free(msgs);
    printf("==== done ====\n");
    return 0;
}
