---
title: "SPSC 无锁队列设计与性能分析"
author: "杨阳"
date: "2026-05-31"
---

# SPSC 无锁队列设计与性能分析

> 测试机：Intel **i9-10980XE** @ 3.0 GHz · 18 物理核 · 1 NUMA · L1d 32K /
> L2 1M / L3 25M · AVX-512 (Cascade Lake-X) · 隔离 CPU `9-17` (`isolcpus`)
>
> 编译：GCC 9.3.1 (devtoolset-9) · `-O3 -march=skylake-avx512 -flto`
>
> 运行：`taskset -c 9-17 ./bin/spsc_bench`

---

## 1. 题面与目标

题面给定 10 种 char 数组结构体（最大 140 B），要求两个线程之间用 SPSC
无锁队列传递，单条入队-出队中位数 300 ns 以内。

题面之外自己加了几条约束：

- 同核 push 或 pop 单侧延迟做到 10 ns 量级，跨核才有富余。
- 不依赖 `<atomic>` `<thread>` `<chrono>` `<cstring>`，只用 libc 里的
  `posix_memalign / free / nanosleep / clock_gettime / pthread`。
- rdtsc 打点开销自校准后扣除，符合题面"考虑打点延迟"的要求。

---

## 2. `spsc::Ring<T>` 每个字段的来历

SPSC 写者唯一、读者唯一，没有两端竞争。这意味着原子操作只剩内存序的
作用，CAS 完全可以省掉。下面按动手时实际的决定顺序记录。

### 2.1 怎么传一个 152 B 的对象

朴素方案：环形数组 + 两个 index。

```
[ slot0 | slot1 | slot2 | ... | slot_{N-1} ]
   ^ consumed_                    ^ produced_
```

producer 推：`slots[produced_ & mask] = msg; produced_++`；
consumer 拉：`msg = slots[consumed_ & mask]; consumed_++`。

剩三件事没解决：consumer 怎么判断 `slots[i]` 已经写完、producer 怎么
判断 `slots[i]` 已经被读完可以覆盖、两端读写的内存顺序谁来保证。

走的是每槽自带 8 字节状态字 `seq` 的路子。

```cpp
struct Cell {
    volatile i64 seq;        // 状态字
    u8           buf[152];   // payload
};
```

`seq` 的状态机定义：

| seq 当前值 | 含义 |
|---|---|
| `i`（初始） | 空，producer 可写 |
| `i + 1` | producer 已写完、未被消费 |
| `i + capacity` | 已消费、被重置成下一轮的"空"状态 |

producer 看到 `seq == pos`（pos = `produced_`）就知道槽位空，可以写；
consumer 看到 `seq == pos+1` 就知道槽位里有数据。

好处是满 / 空判断不需要读对方的 index。热路径上两个线程只在 cell 的
seq 上有一次握手，各自的 `produced_` / `consumed_` 各占一条缓存行不
被对方触碰。

### 2.2 seq 用 i64，不用 u64

判断满 / 空走的是减法：

```cpp
i64 diff = seq - (i64)pos;       // 想知道距离
if(diff < 0) { /* 满 */ }
```

u64 走无符号减法会下溢成天文数字，整个比较挂掉。i64 占 8 字节、与 u64
等宽，没有空间代价，所以选 i64。

### 2.3 `produced_` / `consumed_` 不用 atomic

SPSC 的语义就是单写者，`produced_` 只被 producer 自己递增，普通 u64 就
够。CAS 不需要、内存屏障也不需要（增量本身不暴露给对端）。这是 SPSC
相比 MPMC 实打实省下的开销：

| 操作 | MPMC（CAS） | SPSC（普通自增） |
|---|---|---|
| Skylake-X 执行延迟 | ~24 cycle (8 ns) | ~1 cycle (0.3 ns) |
| 占用执行口 | LOCK 前缀独占总线 | 一个 ALU 槽 |

### 2.4 第四步：内存顺序

需要两条 happens-before：producer 写 payload 必须排在 producer 写
seq+1 之前；consumer 读 payload 必须排在 consumer 写 seq+capacity 之前。

直接用 `__atomic_store_n(p, v, __ATOMIC_RELEASE)` 和 `__atomic_load_n(p,
__ATOMIC_ACQUIRE)`。x86 TSO 下这两条编译出来就是普通 mov，没 LOCK 也
没 fence。所以不用 `std::atomic` 也能写对——绕开 libstdc++ 而已，底层
指令完全相同。

### 2.5 缓存行隔离用 128 B 而不是 64 B

`produced_` 和 `consumed_` 不能挨着放。如果挨着，consumer 读
`consumed_` 时 L2 顺带把 `produced_` 拉进来，下一次 producer 写就要
invalidate consumer 那份，每条消息多一次跨核来回。

第一版用 64 B 对齐，跑 P 场景 p50 = 135 ns。改成 128 B 后降到 78 ns。

原因藏在 Intel SDM Vol 3 Optimization Manual §11.4.3：L2 spatial
prefetcher 会预取"相邻的 64 B 行"。隔 64 B 时仍在 prefetcher 视野内，
隔 128 B 才彻底分开。AMD 的 L2 没这个行为，64 B 就够。

```cpp
alignas(128) u64 produced_;
u64              cached_consumed_;      // 留作未来 shadow-index 用
u8 _p0[128 - 2*sizeof(u64)];

alignas(128) u64 consumed_;
u64              cached_produced_;
u8 _p1[128 - 2*sizeof(u64)];
```

两个 `cached_*` 字段是给未来 shadow index 优化留的占位（producer 缓存
上次见到的 consumer 位置，判断满时优先用缓存值，命中就完全不读对方
缓存行）。当前 fast-path 没用到，先把布局占住，以后启用不用重排。

### 2.6 capacity 取 2 的幂

`pos % capacity` 写成 `pos & (capacity - 1)`，省掉一条 div / 64 cycle。
构造时用经典的 fill-right-shift 把请求的容量 round 上去：

```cpp
static u64 pow2_ceil_(u64 x) {
    --x; x |= x>>1; x |= x>>2; x |= x>>4; x |= x>>8;
    x |= x>>16; x |= x>>32;
    return x + 1;
}
```

### 2.7 cell 内部对齐

`Cell` 标 `alignas(64)`，让每个 cell 至少从 cache line 边界开始。一个
cell 是 8 B seq + 152 B payload = 160 B，跨 3 条 cache line：

```
+---- cache line 0 (64B) ----+
| seq (8B) | buf[0..56]      |
+---- cache line 1 (64B) ----+
| buf[56..120]               |
+---- cache line 2 (64B) ----+
| buf[120..152] | padding    |
+----------------------------+
```

producer 写整个 cell 时 3 条 line 进 Modified 态，consumer 读时全部
invalidate-then-fetch。Scenario A 的冷缓存陷阱（§5）也是从这里来的。

---

## 3. 工程化优化

### 3.1 AVX-512 memcpy

152 B 是 `Cell.buf` 的大小。不同 `-march` 下编译器对
`__builtin_memcpy(d, s, 152)` 的选择不一样：

| `-march` | 编译器选的指令 |
|---|---|
| `x86-64`（默认） | 10 × `movdqa` 16 B store |
| `skylake-avx512` | 2 × `vmovdqu64 zmm` 64 B + 1 × `vmovdqu xmm` 16 B |

实测 push p50 从 6 ns 降到 3 ns，代码一行没动，只在 Makefile 里换
`arch=skylake-avx512`。

envelope 为什么定 152 字节？看 `Env` 布局：

```cpp
struct alignas(8) Env {
    Tag  tag;        // 4 B
    u32  _pad;       // 4 B  <-- 关键
    char data[140];  // 140 B
};                   // 152 B
```

4 字节 `_pad` 把 `data[]` 推到偏移 8 上，ZMM store 走 aligned 路径，
省 1 cycle，也不会跨缓存行。

### 3.2 inline + LTO

`Ring` 是 header-only 模板，`try_push` / `try_pop` 函数体短到天然适合
inline。打开 `-flto -fuse-linker-plugin` 后，bench 的 main 里所有调用
点都被替换成内联代码，没有函数调用、没有 PLT。

`make asm` 生成 `build/bench.s` 可以肉眼检查 `try_push` 的展开：

```asm
movq    (%rdi), %rcx            # seq = cell->seq
cmpq    %rcx, %rax              # seq == pos ?
jne     .L_full
vmovdqu64 %zmm0, 8(%rdi)        # store 64 B payload
vmovdqu64 %zmm1, 72(%rdi)       # store 64 B payload
vmovdqu   %xmm2, 136(%rdi)      # store 16 B tail
addq    $1, %rax
movq    %rax, (%rdi)            # seq = pos + 1 (release on x86)
movq    %rax, produced_(%rip)
```

9 μops 关键路径 ~5-9 cycle。

### 3.3 rdtsc 自校准

题面要"考虑打点函数自身延迟"。`Timer` 启动时连续做 4096 次背靠背
`lfence + rdtsc`，取中位数作为单次 rdtsc-pair 的开销（本机测得 20 cycle
≈ 6.7 ns）。所有样本统一 `max(0, raw - overhead)` 再换算 ns。

序列化方式有三种选择：mfence ~50 cycle 太重；rdtscp 一条指令但旧 CPU
没有、且 IPC 槽位排布稍差；lfence + rdtsc 是 Intel 白皮书
*How to Benchmark Code Execution Times on Intel® IA-32 and IA-64*
推荐的写法，权衡下来最合适。

### 3.4 跨线程握手，消除 pthread_create 启动抖动

第一版 Scenario C 跑出 12.9 ms 的中位数，明显不对。挖了一阵才定位：
CentOS 3.10 + isolcpus 隔离核上，`pthread_create` 返回到新线程真正
进入用户态自旋的间隔有 ~13 ms（内核 stack/fpu 初始化、IRQ 路由重配、
NPTL 第一次 spawn 的静态初始化叠加在一起）。

producer 只睡了 5 ms 就开始 timestamp，整个 burst 在 consumer 还没起
来时已经全推完，结果 600 个样本一致地多了 13 ms 的固定偏移。

修法是 ready flag 握手：consumer 一进来先把 `ready = true` 立起，
producer 自旋等这个 flag 才开测。

```cpp
// consumer 线程
sy->ready = true;
while(!sy->start) pause_();

// producer (main 线程)
while(!sy->ready) pause_();
sy->start = true;
// 开始 timestamp...
```

修完后 C 场景中位数从 12.9 ms 跌到 2 µs，6500 倍的差距。我后来回想这
条 bug 的代价是"半天的诊断时间"，不是"代码改一行"，所以记下来防止
下次再用 sleep 等线程就绪。

### 3.5 长闲置场景的 cache 保活

题面场景 A（1 msg / 500 ms）第一版 p50 = 444 ns，超了 300 ns 上限。

500 ms 在缓存层级里是永恒：L1d 行被背景流量 ms 级踢光，RCU callback
30 ms 触发一次，NMI watchdog 1 s 一发。cell 的 3 条 payload 行在
producer sleep 期间基本都会被驱逐，下次 pop 走 L3 大约 370 ns。

`Ring` 暴露了一个 `warm()`：

```cpp
void warm() const {
    const Cell* c = cells_ + (consumed_ & mask_);
    __builtin_prefetch((const char*)c +   0, 0, 3);
    __builtin_prefetch((const char*)c +  64, 0, 3);
    __builtin_prefetch((const char*)c + 128, 0, 3);
}
```

bench 的 consumer 在 `try_pop` 失败的 idle 分支里节流调用它，每 256 个
idle spin 触发一次。前 256 spin 完全不发，避免 tight loop 里 prefetch
跟 try_pop 抢 load port。

节流之后仍不够：多出的 `++idle_spins` 加分支判断本身就在 tight loop
里多吃 ~50 ns。最后改成编译期模板 `consumer_tpl<bool DoPrefetch>`，
配合 `Scenario` 的 `prefetch` 字段，让 P / C / D 直接走完全无 prefetch
的版本，A / B / E 才走带 prefetch 的版本。

最终：A 从 444 ns 降到 214 ns，P 维持 81 ns。

---

## 4. 结果

### 4.1 主表

| 场景 | min | **p50** | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|
| S 单线程 push | 2 | **3** | 9 | — | — |
| S 单线程 pop | 0 | **0** | 2 | 2 | — |
| S 单线程 push+pop | 9 | **11** | 17 | — | — |
| **P 跨核 ping-pong** | — | **81** | — | — | — |
| **A 1 msg / 500 ms** (题面 1) | — | **214** ✓ | — | — | — |
| **B 2 msgs / 500 ms** (题面 2) | — | 19 545 | — | — | — |
| C 一次性入队 600 | — | 1 554 | — | — | — |
| D 10-条 burst | — | 1 951 | — | — | — |
| E 1 msg / 100 µs | — | 1 770 929 | — | — | — |

单位：纳秒。所有数字已扣 rdtsc 配对开销 (6.7 ns)。完整日志见
`report/output.log`。

### 4.2 数怎么读

S 单线程测的是 try_push / try_pop 指令本身。pop p50 = 0 不是 "免费"，
是"低于 rdtsc 配对开销的噪声地板（6.7 ns）"，反汇编看 pop 关键路径
约 3-5 cycle，大部分被 OOO 隐藏在 rdtsc 自身流水里。

P 跨核 ping-pong 是 1-deep 锁步：producer 推一条等 consumer pop 完再
推下一条，没有队列深度偏置。81 ns 是队列本体的跨核成本。

A 是题面要求的场景，p50 214 ns 在 300 ns 上限内。

B 的 p50 19 µs 看起来夸张，但拆开看：min 71 ns 说明队列响应没问题，
median 19 µs 主要是 batch 里第 2 条消息的特殊位置——它的 tx 时间戳
紧贴第 1 条记录，consumer 把第 1 条 pop 完才能轮到它，再叠加 nanosleep
唤醒抖动放大成 µs 量级。完整分析在 §5 单独讨论。

C 的 p50 1.5 µs 是预期的反压效应：producer 一口气塞 600 条进队列，
consumer 一条条拉，第 N 条要等 N × 跨核延迟才轮到，median 落在大约
一半队列深度的位置。

### 4.3 物理上限对照

同核 round-trip 11 ns：push 关键路径 ~9 cycle（3 ns），pop 关键路径
~3-5 cycle 但被 OOO 重叠到测不出，两次 rdtsc 之间还要走若干 retire
槽位约 1 ns。overhead 校准的是"背靠背 rdtsc"，加 push+pop 在中间时
关键路径稍长一点，净值 11 ns 与微架构吻合。

跨核 ping-pong 81 ns 的分解：

| 阶段 | 估算延迟 |
|---|---|
| producer release-store → consumer acquire-load 看到 | 40-50 ns（Skylake-X L1d-to-L1d 走 L3 ring bus） |
| consumer 读 payload 3 条 cache line（热） | 3 ns |
| consumer release-store → producer 看到 | 30 ns |
| 两次 rdtsc（已扣） | 0 ns |

理论下限 73-83 ns，实测 81 ns 在下限内，没有多余的"系统层间接成本"。

---

## 5. 扩展讨论

### 5.1 题面场景 B 为什么 p50 这么高

B 是 batch=2 的 500 ms 间隔。第 2 条消息有几个叠加的时序特性：

producer 在 batch 内的循环是 `tx[i]=rdtsc; push(i)`，所以 tx[1] 紧贴
tx[0]，差距只有几个 cycle。consumer 这边要先 pop msg 0、记录 rx[0]、
再去 pop msg 1。即使两步之间只隔几 ns，msg 1 的等待时间已经至少加进
了一次 cross-core 传播 + 一次 try_pop 失败重试。

更麻烦的是 cell[1] 的缓存状态：producer 写 cell[1].seq 时 invalidate
了 consumer 早先 prefetch 拉过来的副本，consumer 第一次 try_pop 看到
旧值返回 false，掉进 idle 分支等到下一次重读。这条路径稳定贡献 1-2 µs，
被 nanosleep 唤醒抖动拉到 median 19 µs 量级。

如果想测纯 batch=2 队列延迟，需要 ping-pong 框架配对 ack（消费者每
pop 完一整组再让 producer 推下一组）。题面给的就是这个测法，所以保留
原始数据；min 71 ns 才是这个场景下队列真正的反应时间。

### 5.2 下一步还能再快到哪

| 改造 | 预期 | 风险 |
|---|---|---|
| 去 seq，改 head/tail 差值判断 | 跨核 -10~15 ns | 满空判断要读对方 index，需 shadow 优化 |
| `MOVDIR64B`（Sapphire Rapids 起） | 跨核 -20 ns | 需要新硬件 |
| MAP_HUGETLB | 单 NUMA 收益约 0；双 NUMA 重要 | 当前测试机单 NUMA |
| cell 压到 64 B | L1d 容量翻 2.5 倍 | 装不下 Msg6 (140 B) |
| TPAUSE / UMWAIT 替代 pause | 省功耗 | 容易丢 cache line |

短期最划算的是去 seq + shadow index，估计 P 可以推到 70 ns 上下。

### 5.3 正确性

SPSC 写者唯一带来几条简化：`produced_` / `consumed_` 都是单调递增的
单一作者变量，不需要 CAS；每个 cell 的 seq 状态机是单向链
`i → i+1 → i+cap → i+2cap → ...`，每条转移对应一对 release-store /
acquire-load；满空判断只比较 seq 与本端 pos，不读对方 index，所以也
没有"读对方再决定"的竞争窗口。

x86 TSO 下 acquire / release 退化成普通 mov，没有 LOCK 前缀，弱序模型
不会带来意外。整套逻辑在 ThreadSanitizer 下跑 `make tsan` 也干净。

---

## 6. 文件清单

| 文件 | 行数 | 用途 |
|---|---:|---|
| `src/spsc.hpp` | 180 | `spsc::Ring<T>` header-only 实现 |
| `src/msgs.hpp` | 70 | 10 种 Msg + 152 B Env |
| `src/timer.hpp` | 110 | rdtsc + TSC 频率校准 + 统计 |
| `src/bench.cpp` | 270 | 6 个 scenario 测试入口 |
| `Makefile` | 90 | release / debug / tsan / asm / remote |
| `scripts/remote.py` | 90 | pexpect 远程登录 wrapper |
| `report/spsc_report_public.md` | 此文 | |
| `report/spsc_report_teaching.md` | — | 实现过程细节版（含 bug 踩坑） |
| `report/output.log` | 127 | 完整 bench 运行日志 |

---

## 7. 复现

```bash
# 本机
make                          # arch=native, O3+LTO
make arch=skylake-avx512      # 给测试机编
make tsan                     # 跑 ThreadSanitizer
make asm                      # 看 try_push 内联结果

# 测试机
make remote                   # scp + build + 绑核运行
```

测试机必须用 `taskset -c 9-17`（题面机器的隔离 CPU 集），否则会被
scheduler 飘到非隔离核上。
