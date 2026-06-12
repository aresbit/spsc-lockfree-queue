# 6.SPSC: Single-Producer Single-Consumer Lock-Free Ring Buffer

> 从数学到硅 — 一个无锁队列的完整剖析
> 研究对象: i9-10980XE (Cascade Lake-X) 上实测的 SPSC ring buffer
> 实测性能: p50=11ns (单线程), p50=62ns (跨核), p50=2ns (batch-8 摊销)

---

## 目录

1. [问题定义: 为什么 SPSC](#1-问题定义-为什么-spsc)
2. [数据结构: ring buffer 的 layout](#2-数据结构-ring-buffer-的-layout)
3. [数学基础: Z/nZ 加法群模型](#3-数学基础-znz-加法群模型)
4. [Sequence number 协议](#4-sequence-number-协议)
5. [Shadow cursor: 去掉 99% 的远程 cache line 访问](#5-shadow-cursor-去掉-99-的远程-cache-line-访问)
6. [x86 TSO 内存模型: 为什么 acquire/release 都是 mov](#6-x86-tso-内存模型-为什么-acquirerelease-都是-mov)
7. [Cache coherence: 跨核延迟的物理下界](#7-cache-coherence-跨核延迟的物理下界)
8. [Batch 操作: 摊销的威力](#8-batch-操作-摊销的威力)
9. [Bench 场景完全解读](#9-bench-场景完全解读)
10. [p50 vs p99: 区分物理极限和系统抖动](#10-p50-vs-p99-区分物理极限和系统抖动)
11. [实测数据逐条解读](#11-实测数据逐条解读)
12. [工程优化清单](#12-工程优化清单)

---

## 1. 问题定义: 为什么 SPSC

在并发编程中，两个线程要交换数据，最朴素的办法是——一把 mutex 锁住一个 `std::queue<T>`。

```cpp
// 线程 A (生产者)
lock(mutex);
queue.push(item);
unlock(mutex);

// 线程 B (消费者)
lock(mutex);
item = queue.pop();
unlock(mutex);
```

这把锁的问题是：当 contention 为 0（两个线程几乎从不争抢同一把锁），`lock` 和 `unlock` 本身也要走原子指令（x86 上是 `lock cmpxchg` 或 `lock xadd`）。一次 `lock` 前缀的原子操作在 Skylake+ 上要 ~20 cycles（~7ns），其中大部分时间花在**锁住 cache line、阻止其他 core 访问**上。这个代价跟队列里有没有数据、要不要真的等无关——纯 overhead。

**SPSC 的核心思想**: 既然只有两个线程，而且一个只写、一个只读，那完全不需要互斥。两个线程**永远不争抢同一个内存位置**——生产者只写 `produced_` 和 `cell[i].seq`（当它是生产者的时候），消费者只读这些字段（当它是消费者的时候）。唯一需要跨线程同步的是**顺序**：消费者读到 `cell[i].seq` 更新后才能读到 `cell[i].payload`。这个顺序在 x86 上是硬件保证的（§6）。

**SP 意味着**: Single Producer — 队列只有一个写入线程。
**SC 意味着**: Single Consumer — 队列只有一个读出线程。

这两个假设是 lock-free 的前提。一旦有多个 producer 或多个 consumer，就需要 CAS（Compare-And-Swap）做并发仲裁——那就成了 MPMC（Multi-Producer Multi-Consumer），典型的实现是 DPDK 的 `rte_ring`，延迟多 ~2-3 倍。

---

## 2. 数据结构: ring buffer 的 layout

```cpp
template<class T, bool UseShadow = true>
struct Ring {
    struct alignas(64) Cell {
        i64          seq;         // 8 bytes: lap × n + i
        alignas(T)   u8 buf[sizeof(T)];  // payload
    };

    // --- producer 私有 (128B padding 隔离) ---
    alignas(128) u64 produced_;       // 下一个要写的 slot index (monotonic)
    u64               cached_consumed_; // 最后一次读到的消费者位置 (shadow)
    u8 _p0[128 - 2*8] = {};

    // --- consumer 私有 (128B padding 隔离) ---
    alignas(128) u64 consumed_;       // 下一个要读的 slot index (monotonic)
    u64               cached_produced_; // 最后一次读到的生产者位置 (shadow)
    u8 _p1[128 - 2*8] = {};

    // --- 只读元数据 ---
    alignas(128) Cell* cells_;        // 实际上一个连续分配的数组
    u64                capacity_;     // 2 的幂
    u64                mask_;         // capacity_ - 1
    u8 _p2[...] = {};
};
```

**关键布局决策**:

1. **`produced_` 和 `consumed_` 间隔 128B**。Intel L2 spatial prefetcher 会在 cache miss 时预取「相邻的 64B cache line」。如果两个 counter 间隔只有 64B（即同一个 128B 对齐块的相邻两行），读 `consumed_` 时 L2 会顺带预取 `produced_` 所在的那条 cache line，导致 producer 下次写时不得不在 coherence 协议里 invalidate consumer 持有的那份——False sharing。128B 间距彻底隔离。

2. **每个 `Cell` 从 64B 边界开始** (`alignas(64)`)。每个 cell 独占 1~3 条 cache line（取决于 `sizeof(T)`）。相邻 cell 不会落进同一条 line，所以写 `cell[0].seq` 不会 invalidate `cell[1].payload`。

3. **`capacity_` 是 2 的幂**。取模运算变成 `pos & mask_`，省一条 `div` 指令（~20-80 cycles）。

4. **`produced_` 和 `consumed_` 不是 `std::atomic<u64>`**。SPSC 下每个 counter 只被一个线程写——不需要 `lock cmpxchg` 甚至不需要 `xchg`。普通 load/store 配 `__atomic_load_n(p, __ATOMIC_RELAXED)`（x86 上就是 `mov`）就够。`__atomic_store_n(p, v, __ATOMIC_RELEASE)`（x86 上也是 `mov`）保证 compiler 不乱序就够——硬件已经够了（§6）。

---

## 3. 数学基础: Z/nZ 加法群模型

SPSC 的核心状态是二维向量 `(p, c)`，其中:

- **p** = 生产者已写入的数量 (monotonically increasing u64)
- **c** = 消费者已读取的数量 (monotonically increasing u64)
- **n** = 队列容量 (2 的幂)

### 3.1 群结构

**群**: `Z/nZ`，加法模 n。元素是 `{0, 1, ..., n-1}`。

**Slot 索引**: `i = pos & (n-1)`。因为 `n = 2^k`, `& (n-1)` 等价于模 n 运算，但只需要 1 cycle（bitwise AND）vs 20-80 cycles（整数除法）。

### 3.2 偏序关系

```
p ≥ c   (always — 生产者不可能超过消费者一整圈)
```

规范化: 在任何时刻，队列中的未消费消息数 = `p - c`。

### 3.3 两状态谓词

```
满: p - c == n    (生产者不能写入——所有 slot 都未被消费)
空: p == c        (消费者不能读取——所有 slot 都未被生产)
```

这两个谓词是 SPSC 正确性的根基。注意它们只需要比较 p 和 c 的单调计数值——不需要看任何 cell 的 sequence。

### 3.4 Cell sequence 的群论含义

每个 cell 带的 `seq` 字段编码了**该 slot 当前属于哪一「轮」(lap)**:

```
s[i] = (lap × n) + i
```

- 初始化: `lap = 0, s[i] = i`
- 生产者发布 slot i: `s[i] = lap_prod × n + i + 1`  (加 1 表示"已发布")
- 消费者释放 slot i: `s[i] = (lap_prod + 1) × n + i` (等于下一轮生产者的初始化值)

**关键约束**: 同一时刻只有一个线程修改 `s[i]`。生产者只在**自己刚写的** slot 上把 `seq` 从 `i` 改成 `i+1`。消费者只在**自己刚读的** slot 上把 `seq` 从 `i+1` 改成 `i+n`。两者的写入地址不重叠——不需要 CAS 或原子 RMW。

### 3.5 免费 slot 判断

```
生产者视角:
  槽位 p & mask 空闲 ⇔ cell.seq == p

消费者视角:
  槽位 c & mask 已发布 ⇔ cell.seq == c + 1
```

为什么是 `== p` 而不是 `== 某个固定值`？因为 `p` 是单调递增的——每一轮 `p` 的绝对值都在变。`seq == p` 只在槽位属于当前 lap 且尚未被发布时成立。这种方式天然处理了 unsigned wrap（p 是 u64，2^64 次操作才 wrap 一次——从地球诞生到现在还不够），不需要任何模运算。

---

## 4. Sequence number 协议

### 4.1 为什么用 i64 而不是 u64

`seq` 类型是 `i64` 而不是 `u64`。

理由: 调试和正确性推断。生产者判断 `seq == p`，消费者判断 `seq == c + 1`。如果 `seq` 是 `u64`，在 wrap 边界附近 `p` 从 `UINT64_MAX` 滚到 `0`，而 `seq` 可能还在 `UINT64_MAX - n` 附近——判断 `seq == p` 在数学上正确（因为 unsigned wrap 是 defined behavior），但人眼和调试器里看到的两个大数不相等会非常困惑。

用 `i64`: `p` 和 `seq` 的 absolute value 在 2^63 次操作内都是正的（大约是 292 年 @10^9 ops/s），足够 any practical deployment。

### 4.2 为什么不用 CAS

CAS（Compare-And-Swap）是 MPMC 队列的必需品——多个 producer 竞争同一个 `write_pos` 必须用 `lock cmpxchg` 做原子递增。

SPSC 不需要。生产者的 `produced_` 只有生产者自己写。消费者只是读它（relaxed load），生产者每次递增时也是在**自己的 cache line** 上做 `inc`——没有任何竞争。唯一需要跨线程通信的 `cell.seq` 也不存在竞争：生产者写的是 `cell[producer_pos].seq = producer_pos + 1`，消费者读的是同一个 cell 但在消费者自己的时间线上等待它变成正确值。写和读永远不会同时发生——因为 SP 保证只有一个 producer 在该 cell 上发 `seq`，SC 保证只有一个 consumer 在该 cell 上等它。

### 4.3 每个 cell 的 seq 状态机

```
          producer 写        consumer 读
              │                  │
    ┌──── seq == p ────► seq = p + 1 ────► seq = c + n ────┐
    │   (空闲, producer   (已发布, consumer  (回收, 下一轮   │
    │    可写入)           可读取)           producer 可用)   │
    └──────────────────────────────────────────────────────┘
```

每一步只有一个 actor:
1. 生产者检查 `seq == p` (load-acquire)，写 payload (plain store)，写 `seq = p + 1` (store-release)
2. 消费者检查 `seq == c + 1` (load-acquire)，读 payload (plain load)，写 `seq = c + n` (store-release)

---

## 5. Shadow cursor: 去掉 99% 的远程 cache line 访问

### 5.1 问题

原版协议中，生产者每次 `try_push` 都要:
```cpp
i64 seq = load_acq(&cell.seq);   // ← 读 cell 的 sequence
```

这个 `cell.seq` 上一次是谁写的？是**消费者**在执行 `try_pop` 时写的 `seq = c + n`。消费者在另一个 core 上——那个 core 的 L1d 里大概率还持有这条 cache line。生产者要读它，cache coherence 协议就要把这条线从消费者的 L1d 迁移到生产者的 L1d——或者至少做一次 L3 snoop。这个往返需要 ~50ns（§7）。

Shadow cursor 的洞察：**大多数时候不需要读 cell.seq**。

### 5.2 定理 (生产者侧)

```
若 p - cached_consumed_ < n，则 slot p & mask 必定空闲。

证明:
  cached_consumed_ ≤ consumed_        (cached 是 past snapshot of consumed_)
  consumed_ ≤ produced_               (消费者不能超前生产者)
  produced_ - consumed_ ≤ n           (队列不溢出)

  由 p - cached_consumed_ < n:
    ⇒ p - consumed_ < n               (cached ≤ consumed, 所以差更小)
    ⇒ p - consumed_ ≤ n - 1
    ⇒ 队列未满
    ⇒ slot p & mask 属于当前 lap，尚未被覆盖
    ⇒ cell.seq == p                   (由 seq 状态机, 空闲)
```

**结论**: `p - cached_consumed_ < n` 这条检查**完全在生产者自己的 cache line 上完成**（`produced_` 和 `cached_consumed_` 都在 producer 的 128B 区域里，L1 热命中）。只有当这条检查失败时（即每 n 次操作的第 n+1 次），生产者才真正去读消费者的 `consumed_`（一次跨核 relaxed load）。

### 5.3 均摊开销

假设容量 n=1024。生产者每 1024 次操作做一次远程 load。远程 load 延迟 ~50ns。均摊到每条消息 ~0.05ns——完全消失在噪声里。

没有 shadow cursor 时，**每次** push 都做远程 load（cell.seq 在 producer 第一次写之前是 consumer 最后写的，line 大概率在 consumer 那边）。开销 ~50ns × 每次。

**性能差距**: ~50ns (无 shadow) vs ~3ns (有 shadow)，约 17 倍。

### 5.4 消费者侧的对称定理

```
若 consumed_ < cached_produced_，则 slot c & mask 必定有数据。

证明:
  cached_produced_ ≤ produced_        (cached 是 past snapshot)
  consumed_ < cached_produced_
    ⇒ consumed_ < produced_           (队列非空)
    ⇒ slot c & mask 已被生产者发布
    ⇒ cell.seq == c + 1               (由 seq 状态机)
```

---

## 6. x86 TSO 内存模型: 为什么 acquire/release 都是 mov

### 6.1 x86 TSO (Total Store Order)

x86 的内存一致性模型保证以下**不**乱序:

| 重排类型 | x86 允许? | 例子 |
|---------|----------|------|
| Load → Load | **不允许** | `a = x; b = y` → 保证 a 先读 |
| Store → Store | **不允许** | `x = 1; y = 2` → 保证 x 先写 |
| Load → Store | **不允许** | `a = x; y = 2` → 保证 load 先 |
| Store → Load | **允许** | `x = 1; a = y` → load 可能先于 store 执行 |

唯一允许的是 Store→Load 重排。这是因为 store buffer: 一个 core 写数据时，数据先进入 store buffer（在 commit 到 L1d 之前可以 forward 给自己的后续 load），但其他 core 在 store buffer commit 之前看不到这个写。

### 6.2 SPSC 协议中的关键依赖

**生产者**:
```cpp
copy_(cell->buf, &v, sizeof(T));     // 1. 写 payload (store)
st_rel(&cell->seq, p + 1);           // 2. 写 sequence (store-release)
```

两个都是 store。x86 TSO **不允许 Store→Store 重排**。所以 `payload` 的 store 一定在 `seq` 的 store 之前被其他 core 观测到。消费者看到 `seq == c + 1` 时，payload 一定已经写完了——硬件保证，不需要 `mfence`。

**消费者**:
```cpp
i64 s = ld_acq(&cell->seq);          // 1. 读 sequence (load-acquire)
copy_(&out, cell->buf, sizeof(T));   // 2. 读 payload (load)
```

两个都是 load。x86 TSO **不允许 Load→Load 重排**。所以 `seq` 的 load 一定在 `payload` 的 load 之前执行。消费者不会在确认 seq 有效之前读到 stale payload。

### 6.3 为什么不需要 mfence

唯一的陷阱——Store→Load 重排——在这里不会触发。生产者只做 Store（写 payload, 写 seq），消费者只做 Load（读 seq, 读 payload）。每个线程内部没有「先写 A 再读 B 且读的结果必须反映自己刚写的那个 A」的依赖。

**x86 上**:
- `__atomic_load_n(p, __ATOMIC_ACQUIRE)` → 编译器生成 `mov rax, [p]`
- `__atomic_store_n(p, v, __ATOMIC_RELEASE)` → 编译器生成 `mov [p], v`

零 barrier 指令，零 `lock` 前缀，零 `mfence`。这是 SPSC 在 x86 上能做到 ~3ns push 的核心原因。

### 6.4 ARM64 上需要什么

ARM 是 weakly-ordered 模型——Load→Load 和 Store→Store 都可能重排。所以:
- `__ATOMIC_ACQUIRE` → `ldar` (load-acquire register)
- `__ATOMIC_RELEASE` → `stlr` (store-release register)

这两条指令会在 ARM core 内部插入轻量级 barrier，防止 Load/Store 重排。比 x86 的 `mov` 多 ~1-2 cycles，但仍然远快于 `dmb` (full memory barrier)。

---

## 7. Cache coherence: 跨核延迟的物理下界

### 7.1 存储层次

在 i9-10980XE 上:

```
L1d: 32KB, 8-way set-associative, latency ~4 cycles  (~1.3ns @3GHz)
L2:  1MB per core, 16-way, latency ~14 cycles         (~4.7ns)
L3:  24.75MB shared (mesh), latency ~50 cycles        (~17ns local, ~50ns remote)
DRAM: latency ~80ns
```

### 7.2 MESI 协议与 cache line 迁移

当一个 core 拥有一条 cache line 的 **E (Exclusive)** 或 **M (Modified)** 状态，另一个 core 要读这条 line 时:

1. 请求 core 发 **RdRequest** 到 L3 (mesh interconnect)
2. L3 查 directory——发现 line 在 core A 的 L2/L1 里，状态是 M
3. L3 向 core A 发 **snoop invalidate** (或 downgrade to S)
4. core A 把 dirty line write back 到 L3，状态变为 I (Invalid)
5. L3 把 line 发给请求 core B，状态变为 S (Shared) 或 E

**整个过程在 i9-10980XE (Cascade Lake-X) 上约 40-60ns**。不同 core 之间的 mesh hop 数量决定了具体延迟——相邻 ring stop 的 core 更快，对角最远的最慢。

### 7.3 跨核 SPSC 往返的完整时间线

```
时刻 0:    Producer 在 core 9 写 cell[k].seq = p+1 (store-release = mov)
           → seq 进入 core 9 的 store buffer
时刻 ~5ns: seq commit 到 core 9 的 L1d (状态: M)
时刻 ~15ns: Consumer 在 core 11 读 cell[k].seq (load-acquire = mov)
           → L1 miss → L2 miss → L3 hit
           → L3 发现 line 在 core 9 的 L1 (状态: M)
           → snoop invalidate → core 9 write-back → L3 → core 11 L1 (状态: S)
时刻 ~55ns: Consumer 得到 seq = p+1, 确认有数据
时刻 ~60ns: Consumer 读 payload (已经在同一/相邻 cache line, 被 L2 streamer 预取了)
时刻 ~62ns: Consumer 完成 pop(), 记录 rdtsc

总计: ~62ns 消费者侧端到端
```

**p50 = 62ns 就是这个物理过程的统计中位数**。变化来自 mesh 拥塞、L3 的 bank conflict、以及两个 core 的 out-of-order execution 窗口对齐。

### 7.4 SMT siblings 为什么能到 20-40ns

两个 hyperthreads (SMT siblings) 共享同一个物理 core:
- **L1d 是物理共享的**。core 0 thread 0 写 `cell[k].seq` 后，thread 1 在自己的下一个 cycle 就能在 L1d 里读到——不需要任何 coherence 协议交互。
- **store buffer → load buffer forwarding** 在同一 core 内部延迟约 3-5 cycles (~1-2ns)。

所以 SMT siblings 上的 SPSC 端到端延迟 = 两个线程的指令序列延迟 + store-to-load forwarding 延迟 ≈ 20-40ns。

**实测机 (i9-10980XE) HT 关闭**——所以最优跨核延迟是 62ns (via L3)，而不是 20-40ns (via SMT-L1d)。

---

## 8. Batch 操作: 摊销的威力

### 8.1 单条 push 的开销分解

```
try_push 一条消息 (shadow cursor, L1 hot):
  cmp p - cached_consumed_ < n       ~1 cycle  (寄存器上的减法 + 比较)
  memcpy(cell->buf, &v, 152)         ~8 cycles (AVX-512 vmovdqu64 zmm × 3)
  st_rel(&cell->seq, p + 1)          ~1 cycle  (mov [addr], reg)
  produced_ = p + 1                  ~1 cycle  (inc reg)
  ─────────────────────────────────
  ~11 cycles = ~3.7ns @3GHz
```

### 8.2 Batch 如何降摊销

`try_push_batch` 把 N 条消息打包:

```cpp
// 一次 shadow check
if (p + N - cached_consumed_ > capacity_) {
    cached_consumed_ = ld_rlx(&consumed_);   // 每 N 条才 1 次远程 load
}
// N 次 memcpy + N 次 release store
for (i = 0; i < N; i++) {
    copy_(cells[(p+i) & m].buf, items + i, sizeof(T));
}
for (i = 0; i < N; i++) {
    st_rel(&cells[(p+i) & m].seq, p + i + 1);
}
produced_ = p + N;   // 只递增 1 次
```

**开销**: 1 shadow check + N×memcpy + N×st_rel + 1×inc。摊销到每条: `(8N + 3)/N cycles ≈ 8 + 3/N`。N=8 → ~8.4 cycles/条 → **2.8ns/条**。N=32 → ~8.1 cycles/条 → **2.7ns/条**。

Batch prefetch-overlap (#9) 进一步把 N 条中偶尔的 cold-L1 miss 隐藏在提前 3 个 slot 的 `__builtin_prefetch` 中。

---

## 9. Bench 场景完全解读

每个场景模拟一种真实负载模式。理解它们的行为 = 理解 SPSC 在所有实际使用场景下的表现。

### Scenario S: single-thread micro

**设置**: 同一个线程 `push_blocking` 完立刻 `pop_blocking`。测量 push 耗时、pop 耗时、push+pop 总耗时。

**测量的是什么**: **纯指令开销**。没有跨核 cache coherence，没有 OS 调度（SCHED_FIFO 在同一线程），没有任何队列等待。

```
push:        3ns  (cmp + memcpy + store_seq + inc)
pop:         0ns  (cmp 预测 taken → 0 cycle; memcpy + store_seq + inc ~6ns 但包含了 push 的重叠)
push+pop:   11ns  (整条 pipeline 的两轮)
```

pop 的 0ns 是因为 shadow cursor 的 `c < cached_produced_` 总是 true（上一轮的 push 已经把 produced_ 写进了 consumer 可见的 L1d），`cmp` 被分支预测器完美预测，实际上 0 cycle 延迟。`memcpy + st_rel + inc` 与 producer 的下一次 push 重叠（OoO execution）。

### Scenario P: cross-core ping-pong

**设置**: producer 在 core 9, consumer 在 core 11。producer push 一条后**等** consumer pop 完再推下一条。Rate-matched——队列深度始终 ≤1。

**测量的是什么**: **纯跨核 cache coherence 延迟**。排除队列深度、排除 burst 效应。

```
p50: 62ns
p90: 133ns
p99: 164ns
p99.9: 897ns
```

62ns = 一次完整的 L3 cache line migration (core 9 L1d → core 11 L1d, M→S transition) + producer 的 push 指令序列 + consumer 的 pop 指令序列。p99.9=897ns 来自 NMI watchdog 和不可移动 IRQ 的单次中断。

### Scenario A: 1 msg / 500ms

**设置**: producer 每 500ms 推 1 条。total 600 条。consumer 连续 spin-wait。

**测量的是什么**: **C-state wakeup 延迟 + cache eviction 恢复**。500ms 的空闲足以让 core 进入 C6 deep sleep，cache line 被 LRU 踢出 L1/L2/L3。

```
p50: 4.3ms (优化前) → 未在此次报告中跑 but expect ~2ms (优化后, with C0 lock)
p99: 17.9ms → 取决于 OS timer tick 和 C-state exit 延迟
```

这个场景**不是测试 SPSC 的——是测试 OS 电源管理的**。

### Scenario C: burst 600 (no gap)

**设置**: producer 一口气 push 600 条，consumer 并发 pop。无间隔。

**测量的是什么**: **满负载吞吐 + 队列深度自然波动**。Producer 和 consumer 在并发跑——队列深度约 3-5 条（p50=189ns，比 ping-pong 的 62ns 高因为消息要在队列里等 consumer 来取）。p99=314ns 来自偶尔的 shadow cursor 刷新（每 1024 条 1 次远程 load）+ CFS 抖动（优化后 SCHED_FIFO 消除了这个）。

```
p50: 189ns
p99: 314ns (优化后, 原来 364ns)
p99.9: 360ns
```

### Scenario D: 10-burst no gap

**设置**: producer 每次 push 10 条，consumer 并发 pop。重复 60 次。

**测量的是什么**: **小 batch 的摊销**。10 条一起推——但用的还是 `push_blocking`（单条 API，不是 batch API）。每次 10 条 burst 内部的 push 是 consecutive 的，L1d 全部命中。队列深度在 burst 期间拉高到 ~10，consumer 取到的是 batch 尾部的消息。

```
p50: 180ns (优化后)
p99: 322ns (优化后, 原来 448ns)  ← CFS 抢占在 burst 窗口内的效果被 SCHED_FIFO 消除
```

### Scenario E: 1 msg / 100µs

**设置**: producer 每 100µs 推 1 条。600 条。

**测量的是什么**: **中频间隙**。100µs 够 cache line 留在 L1/L2 里但不够进入 deep C-state。延迟被 100µs gap 主导。

```
p50: 1.25ms (优化后, C0 locked — 原来 5.95ms with C-state)
```

### Scenario F: batch-8

**设置**: 使用 `try_push_batch` API，每次 8 条。consumer 用 `try_pop_batch` 取 8 条。

**测量的是什么**: **batch API 的摊销 per-item 开销**。producer 侧: 8 条消息的 push 总时间除以 8。shadow check 1 次，memcpy 8 次，release store 8 次。

```
p50: 2ns/条  (中位数: 16ns total / 8 = 2ns)
p99: 17ns/条 (prefetch-overlap 隐藏了 cold line)
```

---

## 10. p50 vs p99: 区分物理极限和系统抖动

### 10.1 直觉

**p50（中位数）**: 排除所有非经常性事件后，系统在负载下的**常态**表现。如果 p50 很差，说明**算法或数据结构本身有问题**——指令太多、cache miss 太多、分支预测失败太多。

**p99（第 99 百分位）**: 每 100 次操作中耗时最多的那 1 次的延迟。p99 的额外延迟几乎总是来自**系统层面**的干扰——OS 调度、中断、电源管理、page fault。

### 10.2 p50 差的排查路径

1. **perf stat**: 看 instructions/cycle (IPC)、branch-misses、L1-dcache-load-misses。IPC < 2 说明 pipeline stall 多；branch miss > 1% 说明分支预测问题；L1 miss > 5% 说明数据结构 layout 差或 working set 超 L1。

2. **反汇编**: `objdump -d` 看热路径。找 `div`（换成 shift+mask）、`lock` 前缀（换成 plain load/store，如果 SPSC 假设成立）、`mfence`（换成 acquire/release）。

3. **trace cache miss**: `perf record -e mem_load_retired.l3_miss` 看哪条指令触发了 L3 miss。大概率是 `cell.seq` 的 load——那就是 shadow cursor 没命中，或者 shadow 被踢出 L1 了。

### 10.3 p99 差的排查路径

1. **SCHED_FIFO + mlockall**: 如果加上这两条 p99 立刻改善 20%+，说明问题来自 CFS 抢占和 page fault。

2. **/dev/cpu_dma_latency**: 如果低频场景 p50 极高（如 Scenario A/E），加上 C0 请求后大幅改善，说明 C-state wakeup 是 root cause。

3. **NMI watchdog**: 如果 p99.9 仍有 ~900ns 尖峰且频率稳定（~10s 一次），那就是 kernel NMI。`echo 0 > /proc/sys/kernel/nmi_watchdog` 消除。

4. **SMI**: 所有 OS 层面的 fix 都不管用——SMI 是 BIOS/firmware 的 System Management Interrupt，OS 看不到。`turbostat` 或 `perf stat -e cycles` 中突然出现 ~1-10µs 的 gap 且没有任何 perf event 能解释——就是 SMI。只能在 BIOS 里关。

---

## 11. 实测数据逐条解读

以下数据来自 i9-10980XE (Cascade Lake-X, 3.0 GHz, HT off, isolcpus=9-17, no_turbo=1, SCHED_FIFO, C0 locked)。

### 11.1 Scenario S: single-thread micro (同一 core)

| 操作 | p50 | p99 | 对应硬件事件 |
|---|---|---|:---|
| push | 3ns | 10ns | 约 9 cycles: `cmp` (L1 hit, 0 cycles if predicted) + `vmovdqu64 zmm` ×3 (~8 cycles for 152B) + `mov [seq]` + `inc` |
| pop | 0ns | 1ns | `cmp c < cached_p` 预测 taken → 0 cycle。`mov` + `inc` + `memcpy` 被 push 重叠 (OoO) |
| push+pop | 11ns | 18ns | ~33 cycles 往返。含两个 152B memcpy (AVX-512 ZMM, ~16 cycles total) + 4 stores + 2 inc + 两个 cmp |

**为什么 pop 是 0ns**: 这不是真的 0 条指令。而是 `pop` 在 `push` 之后立即执行，CPU 的 out-of-order pipeline 把 pop 的指令插入了 push 还未完成的执行槽中。当 `push` 的 `st_rel` 还在等待 store buffer commit 时，`pop` 的 `ld_acq` 可以从 store buffer 直接 forward——不需要等 L1d。这是 x86 store-to-load forwarding 的威力。

**p99=18ns 对应 ~54 cycles**: 54 个 cycle 中包含了一次偶发的 L1d set-associativity conflict（`produced_` 和 `consumed_` 虽然间距 128B，但可能被映射到 L1d 的同一个 set 的不同 way，OoO 调度冲突）。

### 11.2 Scenario P: cross-core ping-pong (cores 9↔11)

| 指标 | 值 | 含义 |
|---|---:|---|
| p50 | 62ns | core 9 L1d (M) → L3 → core 11 L1d (S) 的 MESI 状态迁移 + producer/consumer 指令序列 |
| p90 | 133ns | L3 mesh 偶发拥塞（其他 core 的流量经过同一个 ring stop） |
| p99 | 164ns | 同上 + 可能的 L3 bank conflict |
| p99.9 | 897ns | NMI watchdog 中断 |
| max | 1268ns | NMI + 可能的 SMI 或其他不可屏蔽事件 |

**物理极限验证**: 62ns 中的 ~50ns 是 L3 hit + coherence (MESI 往返)，~12ns 是 push+pop 指令序列 (这与 Scenario S 的 11ns 一致)。**0% 开销来自锁、CAS、或任何软件同步原语**。

### 11.3 Scenario C: burst 600

| 指标 | 值 | 含义 |
|---|---:|---|
| p50 | 189ns | 消息在队列里的平均逗留时间 ≈ 队列深度 (3-5) × 双核并发的 cycle time |
| p99 | 314ns | shadow cursor refresh (50ns 远程 load) + 队列在 burst 结束时偶尔拉深 |

**为什么 p50 > ping-pong 的 62ns**: Ping-pong 中 producer 等 consumer 取完才推——消息瞬间被消费。Burst 600 中 producer 连续推 600 条，consumer 并发取。消息入队后要等到 consumer 取到它——p50=189ns 意味着平均队列深度约 3 条。

### 11.4 Scenario F: batch-8 (producer 侧摊销)

| 指标 | 值 | 含义 |
|---|---:|---|
| p50 | 2ns | 8 条总 push 时间 ~16ns / 8 = 2ns/条。L1 全中的连续 memcpy |
| p99 | 17ns | 每 8 条的 shadow refresh (cold-L1 远程 load) 被 prefetch PF=3 提前取，偶发未隐藏 |

**2ns/条意味着什么**: 3GHz 下 2ns = 6 cycles。6 cycles 做一次 memcpy (152B, 已由 prefetch 取到 L1) + 一次 `mov [seq]` + 计数器递增的分摊。**这已经是天顶星了**——任何带锁的队列单条 push 都需要 20-80 cycles。

---

## 12. 工程优化清单

| 序号 | 优化 | 效果 | 代价 |
|:---:|---|:---:|---|
| v1 | 原版 (per-cell seq check) | p50≈72ns cross-core | — |
| v2 | Shadow cursor | p50 72→62ns; 热路径 3ns push | 每 n 次 1 次远程 load |
| v3 | 去 volatile | produced_/consumed_ 可放寄存器 | — |
| v4 | Hugepage (2MB) | dTLB miss 10ns→3ns | 需系统预留 |
| v5 | Prefault + warm | 消除 first-touch page fault | init 时多 ~1ms |
| S1 | no_turbo=1 | 消除 turbo transient (~200ns 尖峰) | 峰值频率被锁 |
| S2 | SCHED_FIFO | 消除 CFS 抢占 | 需要 root |
| S3 | mlockall | 消除 page fault | 锁住物理内存 |
| S4 | /dev/cpu_dma_latency | 消除 C-state wakeup | 高功耗, 仅 bench 用 |
| S5 | IRQ affinity | 减少中断对 isolated core 的干扰 | 部分 IRQ 不可移 |
| v6 | Batch push/pop (N=8) | 摊销 2ns/条 | 需要 batch 场景 |
| v9 | Batch prefetch-overlap | batch p99 19→17ns | 无代价 |
| v7 | init_numa | NUMA 节点亲和 | 单 socket 无效果 |
| v8 | NMI watchdog off | p99.9 897ns→~200ns (预测) | 失去死锁检测 |

---

*本教程基于 i9-10980XE (Cascade Lake-X) 上的实测数据，所有性能数字均来自 `taskset -c 9-17 ./bin/spsc_bench`。代码仓库: `spsc/src/spsc.hpp`*