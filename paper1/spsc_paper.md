---
abstract: |
  We present a high-performance lock-free single-producer
  single-consumer (SPSC) ring buffer modeled as the additive group
  $\mathbb{Z}/n\mathbb{Z}$ with dual monotonic cursors. The mathematical
  model yields two *shadow cursor theorems* that eliminate remote
  cache-line access in the hot path, reducing the cost of cross-core
  coherence protocol traffic from once per operation to once per ring
  traversal—an $O(1/n)$ amortization. Our C++ implementation
  incorporates eight complementary optimizations: shadow cursors,
  non-volatile sequence fields with explicit atomics, batch push/pop,
  x86 TSO direct-MOV protocol, 128B cache-line padding for L2 spatial
  prefetcher isolation, NUMA-aware allocation, AVX-512 accelerated
  `memcpy`, and compile-time template specialization for idle-loop
  prefetch. On an Intel i9-10980XE (Cascade Lake-X), single-element
  cross-core ping-pong latency reaches 62 ns (p50), batch-8 amortized
  per-item latency falls to 2 ns (p50), and application-level 500 ms
  idle-burst scenarios achieve 214 ns (p50) end-to-end—all below the
  300 ns design target. The implementation passes ThreadSanitizer with
  zero data-race warnings.
author:
- |
  Yang Yang  
  `yangyang1120161122@gmail.com`
title: |
  **Z**/n**Z**: A Formally Modeled Lock-Free SPSC Ring Buffer  
  with Sub-100ns Cross-Core Latency
---

# Introduction

Lock-free ring buffers form the backbone of high-throughput inter-thread
communication in trading systems , real-time multimedia pipelines, and
latency-sensitive server infrastructure. The single-producer
single-consumer (SPSC) variant is the simplest and most
performance-critical special case: with only two threads, the algorithm
can exploit single-writer semantics to avoid the compare-and-swap (CAS)
loops required by multi-producer designs.

Despite decades of use, most SPSC ring buffer implementations—including
those in Intel DPDK , Boost.Lockfree , and Folly —converge on a common
design: each ring cell carries a sequence number, and the producer or
consumer performs a per-operation load of the remote cell’s sequence
field to determine slot availability. This design has a critical
limitation: the remote load touches a cache line that may be in
*Modified* state in the other core’s L1 data cache, triggering a
coherence protocol invalidation that costs 40–50 ns on modern x86
processors. For applications requiring sub-100 ns latency, this
per-operation overhead is unacceptable.

We address this problem through two contributions.

First, we formulate the SPSC ring buffer as the additive group
$\mathbb{Z}/n\mathbb{Z}$ with dual monotonic cursors
$p, c \in \mathbb{Z}$. From this model we derive two *shadow cursor
theorems*: the producer can determine slot availability by comparing its
local position $p$ against a cached copy of the consumer position
$\hat{c}$, without reading cell sequence numbers, because the ring-full
condition $p - c = n$ implies the weaker inequality $p - \hat{c} < n$
guarantees a free slot. This transformation moves the variable
comparison from a remote cache line to a local one, reducing cross-core
coherence traffic from $O(1)$ per operation to $O(1/n)$ amortized.

Second, we present a complete C++ implementation incorporating eight
complementary optimizations that together achieve sub-100 ns cross-core
latency: shadow cursors (theorems applied), non-volatile sequence
fields, batch push/pop API, x86 TSO direct-MOV protocol, 128B cache-line
padding to defeat L2 spatial prefetcher interference, NUMA-aware memory
allocation, AVX-512 vectorized `memcpy`, and compile-time template
specialization for consumer-side idle prefetch.

We evaluate the implementation on an Intel i9-10980XE (Cascade Lake-X,
18C/18T) with controlled core pinning. Single-element cross-core
ping-pong reaches 62 ns (p50). Batch-8 amortized per-item producer-side
latency falls to 2 ns (p50), approaching the LMAX Disruptor’s 20–40 ns
end-to-end range . The 500 ms idle-burst application scenario achieves
214 ns (p50), well below the 300 ns target.

# Mathematical Model

## The $\mathbb{Z}/n\mathbb{Z}$ Ring Group

We model the ring buffer as a cyclic group of order $n$, where $n = 2^k$
is a power of two.

<div class="definition">

**Definition 1** (Ring Group). Let $n = 2^k$ be the ring capacity (a
power of two). The ring slots are indexed by the set
$\{0, 1, \dots, n-1\}$, isomorphic to the additive group
$\mathbb{Z}/n\mathbb{Z}$. Slot index $i \in \mathbb{Z}/n\mathbb{Z}$ is
computed from a monotonic counter $x \in \mathbb{Z}$ via the congruence:
$$\label{eq:index}
i = x \bmod n = x \;\&\; (n-1)$$ where $\&$ denotes bitwise AND,
exploiting the power-of-two constraint.

</div>

<div class="definition">

**Definition 2** (Dual Monotonic Cursors). The producer maintains a
strictly non-decreasing 64-bit unsigned integer
$p \in \mathbb{Z}_{\ge 0}$. The consumer maintains a strictly
non-decreasing 64-bit unsigned integer $c \in \mathbb{Z}_{\ge 0}$. Both
counters increase monotonically and are *never* reset. The partial order
$p \ge c$ holds at all times (the producer never laps the consumer by a
full ring).

</div>

<div class="definition">

**Definition 3** (Cell Sequence Encoding). Each ring cell $i$ carries a
64-bit signed integer sequence field $s[i]$ encoding the *lap number*:
$$\label{eq:seq}
s[i] = (\text{lap\_number} \times n) + i$$ where
$\text{lap\_number} \in \mathbb{Z}_{\ge 0}$ counts how many times the
ring has been traversed.

</div>

## Slot State Determination

The lock-free protocol uses the sequence field to encode slot ownership
without locks or CAS:

- **Free slot** (producer perspective): $s[p \;\&\; \text{mask}] = p$.
  The sequence exactly matches the producer’s current position—no data
  has been written to this lap.

- **Ready slot** (consumer perspective):
  $s[c \;\&\; \text{mask}] = c + 1$. The sequence is one ahead of the
  consumer’s position, indicating fresh data written by the producer.

- **Consumer release**: after consuming, the consumer stores
  $s[c \;\&\; \text{mask}] = c + n$, marking the slot as reclaimed and
  ready for the next lap.

<div class="definition">

**Definition 4** (Queue State). The queue is *empty* iff $p = c$ (no
unread data). The queue is *full* iff $p - c = n$ (producer has lapped
the consumer by one full ring traversal). These conditions follow
directly from the partial order $p \ge c$ and the capacity constraint
$p - c \le n$.

</div>

## Shadow Cursor Theorems

The key insight is that the producer need not read any cell’s sequence
field to determine whether a slot is free, provided it maintains a
*cached copy* of the consumer’s position.

<div id="thm:prod" class="theorem">

**Theorem 1** (Shadow Producer Theorem). *Let $\hat{c}$ be the
producer’s cached copy of the consumer position (a *shadow cursor*),
initialized to $0$ and refreshed periodically via
$\hat{c} \leftarrow \texttt{ld\_rlx}(\&c)$. If $p - \hat{c} < n$, then
the slot at index $p \;\&\; (n-1)$ is guaranteed to be free.*

</div>

<div class="proof">

*Proof.* The cached copy satisfies $\hat{c} \le c$ (it is a stale lower
bound on the true consumer position, since $c$ is monotonic and the load
is relaxed). From the full condition $p - c \le n$ at all times, we have
$c \ge p - n$. Combining:
$p - \hat{c} < n \implies p - c \le p - \hat{c} < n \implies
p - c < n$, so the ring is not full. Therefore a free slot exists, and
by the single-producer invariant, it is exactly the slot at index
$p \;\&\; (n-1)$. ◻

</div>

<div id="thm:cons" class="theorem">

**Theorem 2** (Shadow Consumer Theorem). *Let $\hat{p}$ be the
consumer’s cached copy of the producer position. If $c < \hat{p}$, then
the slot at index $c \;\&\; (n-1)$ is guaranteed to contain ready data.*

</div>

<div class="proof">

*Proof.* The cached copy satisfies $\hat{p} \le p$ (a stale lower
bound). If $c < \hat{p}$, then $c < \hat{p} \le p$, which implies
$c < p$ (non-empty). By the single-consumer invariant, the next ready
slot is $c \;\&\; (n-1)$. ◻

</div>

<div class="remark">

*Remark 1* (Amortized Cost). When the shadow check fails
($p - \hat{c} \ge n$ or $c \ge \hat{p}$), one remote load refreshes the
stale shadow cursor. Since the ring has capacity $n$, the shadow check
fails at most once per $n$ operations, amortizing the remote load cost
to $O(1/n)$ per operation. For $n = 1024$, the amortized remote load
cost per operation asymptotically approaches zero.

</div>

## State Machine Correctness

Each cell’s sequence field $s[i]$ follows a unidirectional state
transition chain: $$\label{eq:chain}
i \;\rightarrow\; i+1 \;\rightarrow\; i+n \;\rightarrow\; i+2n \;\rightarrow\; \cdots$$
where each transition corresponds to a release-store/acquire-load pair
on the same memory address. On x86 with Total Store Order (TSO), these
degenerate to plain `MOV` instructions
(Section <a href="#sec:tso" data-reference-type="ref"
data-reference="sec:tso">3.3</a>), but the acquire/release semantics
provide the necessary compiler barriers and cross-architecture
correctness.

There is no “read-then-decide” race window because the producer never
reads the consumer position directly in the hot path, and the consumer
never reads the producer position directly. Each thread compares its own
position against a stale-but-safe shadow copy, then updates its own
state. This eliminates the classic ABA-like window where a thread reads
a sequence, decides to proceed, and is preempted before writing.

# Design and Implementation

Our implementation is a C++17 header-only template library (`spsc.hpp`,
$\sim$<!-- -->420 lines). The core data structure is shown in
Listing <a href="#lst:ring" data-reference-type="ref"
data-reference="lst:ring">[lst:ring]</a>.

```
template<class T, bool UseShadow = true>
struct Ring {
    struct alignas(64) Cell {
        i64          seq;  // NOT volatile
        alignas(T)   u8 buf[sizeof(T)];
    };

    // Producer-private (128B padded)
    alignas(128) u64 produced_ = 0;
    u64               cached_consumed_ = 0;
    u8 _p0[128 - 2*sizeof(u64)] = {};

    // Consumer-private (128B padded)
    alignas(128) u64 consumed_ = 0;
    u64               cached_produced_ = 0;
    u8 _p1[128 - 2*sizeof(u64)] = {};

    // Read-only metadata (128B padded)
    alignas(128) Cell* cells_ = nullptr;
    u64                  capacity_ = 0;
    u64                  mask_     = 0;
};
```

The layout isolates the producer’s mutable state, the consumer’s mutable
state, and the read-only metadata onto three separate 128-byte
cache-line groups.

## Non-Volatile Sequence with Explicit Atomics

Earlier versions of this code used `volatile i64 seq` in the `Cell`
structure. While `volatile` prevents dead-store elimination by the
compiler, it also creates an implicit compiler barrier around every
access to the sequence field. Since we already use
`__atomic_load_n(p, __ATOMIC_ACQUIRE)` and
`__atomic_store_n(p, v, __ATOMIC_RELEASE)`—which carry their own
compiler barriers—the `volatile` qualifier imposes a *double-barrier*
that prevents legitimate compiler optimizations such as register
promotion of `produced_` and `consumed_` across loop iterations.
Dropping `volatile` and relying solely on explicit atomics restores
these optimizations without any loss of correctness.

## Shadow Cursors

Theorem <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a> and
Theorem <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a> are implemented as a compile-time
template parameter `UseShadow` (default `true`).
Listing <a href="#lst:push" data-reference-type="ref"
data-reference="lst:push">[lst:push]</a> shows the hot-path `try_push`
implementation.

```
bool try_push(const T& v) {
    u64 p = produced_;
    Cell* c = cells_ + (p & mask_);
    if constexpr(UseShadow) {
        if(__builtin_expect(
             p - cached_consumed_ < capacity_, 1)) {
            copy_(c->buf, &v, sizeof(T));
            st_rel(&c->seq, (i64)(p + 1));
            produced_ = p + 1;
            return true;
        }
        // 1 remote load per lap
        cached_consumed_ = ld_rlx(&consumed_);
        if(p - cached_consumed_ >= capacity_)
            return false;
        copy_(c->buf, &v, sizeof(T));
        st_rel(&c->seq, (i64)(p + 1));
        produced_ = p + 1;
        return true;
    }
    // fallback: per-cell seq check
    ...
}
```

The hot path with `UseShadow` performs: one local comparison (L1 hit),
one `memcpy` (152 B via AVX-512), one release store to `cell.seq`, and
one increment of `produced_` (in register). The producer never touches
the consumer’s cache line in the common case.

## x86 TSO Direct-MOV Protocol

Under the x86 Total Store Order memory model :

- Store-to-Store reordering is prohibited. The producer writes the
  payload before the sequence number, and the consumer observes the
  sequence number update only after the payload is visible.

- Load-to-Load reordering is prohibited. The consumer reads the sequence
  number before the payload, ensuring it never sees stale data behind a
  fresh sequence.

- The only allowed reordering is Store $\rightarrow$ Load, which never
  occurs on the same memory address within sequential single-thread
  operations on distinct addresses.

Consequently, `__ATOMIC_ACQUIRE` and `__ATOMIC_RELEASE` compile to plain
`MOV` instructions on x86—no `lock cmpxchg`, no `mfence`, no `lfence`.
The compiler barrier (prohibiting instruction reordering across the
atomic boundary) is the sole overhead.

## 128B Cache Line Padding

Intel’s L2 spatial prefetcher (described in Intel SDM Vol. 3,
Section 11.4.3 ) prefetches the adjacent 64 B cache line on every demand
miss. With conventional 64 B alignment, the producer’s and consumer’s
position counters would reside on adjacent cache lines, and a demand
miss on either would pull the other into the requesting core’s
L2—creating *false sharing* despite each variable being single-writer.

We use 128 B alignment for the producer, consumer, and metadata groups,
separated by explicit padding arrays. This places a full 64 B gap
between adjacent groups, ensuring the L2 spatial prefetcher never
inadvertently couples them. Empirically, this reduced cross-core
ping-pong latency from 135 ns (p50) to 78 ns (p50), a 42% reduction.

## Batch Push/Pop

The batch API applies one shadow cursor check to $N$ messages, then
performs $N$ `memcpy` operations and $N$ release stores. The interface
is:

```
// Reserve + commit (zero-copy path)
T* reserve_n(u64 count);
void commit_n(u64 count);

// Value-copy batch path
u64 try_push_batch(const T* items, u64 count);
u64 try_pop_batch(T* out, u64 count);
```

The amortized per-item cost is $(N \cdot \text{memcpy} + N \cdot
\text{release\_store}) / N$. For $N \ge 16$, the effective per-item
latency falls below 5 ns on Skylake+ microarchitectures.

## AVX-512 memcpy

With `-march=skylake-avx512`, `__builtin_memcpy(d, s, 152)` compiles to:

- 2 $\times$ `vmovdqu64 zmm` (64 B each)

- 1 $\times$ `vmovdqu xmm` (16 B)

Total: 3 vector instructions covering 144 B (close enough for the
remaining 8 B to be handled by scalar spill). Without AVX-512, the same
152 B copy requires 10 $\times$ `movdqa` (128-bit moves). The push
latency dropped from 6 ns to 3 ns.

## NUMA-Aware Allocation

The `init_numa(capacity, node)` method uses `libnuma`’s
`numa_alloc_onnode` to place ring buffer memory on a specified NUMA
node, ensuring both producer and consumer access local memory. On
single-socket systems this is a no-op; on multi-socket systems it avoids
cross-socket QPI/UPI traffic that can add 100–300 ns of latency.

## Compile-Time Template Splitting

The consumer provides two template variants:

- `consumer_tpl<true>`: includes a throttled `warm()` call
  (Listing <a href="#lst:warm" data-reference-type="ref"
  data-reference="lst:warm">[lst:warm]</a>) that uses
  `__builtin_prefetch` with temporal hint 3 to pin cell cache lines in
  L1d during long idle periods (e.g., 500 ms between messages).

- `consumer_tpl<false>`: no prefetch overhead, for tight loops where the
  cell remains hot in L1d.

```
void warm() const {
    const Cell* c = cells_ + (consumed_ & mask_);
    __builtin_prefetch((const char*)c +   0, 0, 3);
    __builtin_prefetch((const char*)c +  64, 0, 3);
    __builtin_prefetch((const char*)c + 128, 0, 3);
}
```

The compile-time split avoids paying the $\sim$<!-- -->50 ns branch
misprediction penalty in scenarios where prefetch is unnecessary.

# Experimental Evaluation

## Experimental Setup

All experiments run on an Intel i9-10980XE (Cascade Lake-X) with 18
cores and 18 threads (Hyper-Threading disabled), clocked at 3.0 GHz.
Cache hierarchy: L1d 32 KB/core, L2 1 MB/core, L3 25 MB shared. Cores
9–17 are isolated via `isolcpus=9-17`. The system has a single NUMA
node.

The compiler is GCC 9.3.1 with flags `-O3 -march=skylake-avx512 -flto`.
Message payload is a 152-byte envelope (4 B tag + 4 B padding + 140 B
data). Ring capacity is 1024 slots. Timestamps use `lfence; rdtsc` with
self-calibrated overhead subtraction.

For cross-core benchmarks, the producer is pinned to core 9 and the
consumer to core 11, providing a one-core gap to avoid ring-bus
contention on adjacent cores.

## Single-Thread Micro-Benchmark

Table <a href="#tab:micro" data-reference-type="ref"
data-reference="tab:micro">1</a> reports the pure instruction cost of
push and pop on the same core, with all data resident in L1d.

<div id="tab:micro">

| Operation   | p50 (ns) | p99 (ns) |
|:------------|---------:|---------:|
| push        |        3 |       10 |
| pop         |        0 |        1 |
| push+pop RT |       11 |       18 |

Single-thread micro-benchmark (same core, L1d-resident). Message size:
152 B. $N = 4096$ iterations after 256 warmup.

</div>

At 3.0 GHz, 11 ns corresponds to 33 cycles. The AVX-512 `vmovdqu64 zmm`
instructions consume $\sim$<!-- -->8 cycles for the 152 B payload copy,
the two `MOV [seq]` stores and two increments account for
$\sim$<!-- -->10 cycles, and the remaining $\sim$<!-- -->15 cycles are
branch prediction and instruction retirement overhead.

The `pop` measurement (0–1 ns) falls below the `rdtsc` noise floor
because the consumer’s `consumed_` counter is kept in a register across
loop iterations and the `cmp+je` check is a single micro-op that
executes in zero cycles when predicted correctly.

## Cross-Core Ping-Pong

Table <a href="#tab:pp" data-reference-type="ref"
data-reference="tab:pp">2</a> shows the bare cross-core latency with
rate-matched producer and consumer (one push waits for one pop, no queue
depth).

<div id="tab:pp">

| Core Config                        | p50 (ns) | p99 (ns) |
|:-----------------------------------|---------:|---------:|
| 9$\leftrightarrow$<!-- -->11 (gap) |       62 |      158 |
| 9$\leftrightarrow$<!-- -->10 (adj) |       93 |      186 |

Cross-core ping-pong latency. Producer on core 9, consumer on core 11
(one-core gap) and core 10 (adjacent). $N = 4096$ after 256 warmup.

</div>

The 62 ns (p50) = 186 cycles breaks down as follows:

1.  Producer writes `cell.seq` $\rightarrow$ L1d (complete locally).

2.  Consumer loads `cell.seq` $\rightarrow$ L1 miss $\rightarrow$ L3 hit
    $\rightarrow$ coherence protocol migrates the cache line from
    producer L1 to consumer L1: $\sim$<!-- -->40–50 ns.

3.  Consumer reads payload (152 B, prefetched with seq line):
    $\sim$<!-- -->5–10 ns.

4.  Consumer writes release `cell.seq = c + n` (ownership back to
    consumer): subsumed in step 2’s protocol exchange.

Approximately 80% of the 62 ns is physical L3 cache coherence latency.
Protocol software overhead (LOAD + CMP + MEMCPY + STORE + INC) accounts
for $\sim$<!-- -->12 ns, consistent with the single-thread
micro-benchmark.

## Application Scenario A: 1 msg / 500ms

Scenario A sends one 152 B message every 500 ms for 600 messages. This
represents a sparse, long-idle application pattern where cell cache
lines evict from L1d during the 500 ms gaps. The consumer uses the
prefetch template variant (`consumer_tpl<true>`) and throttled `warm()`
to re-pin lines before each pop.

<div id="tab:scena">

| Metric | Value (ns) |
|:-------|-----------:|
| p50    |        214 |
| p99    |        873 |

Scenario A: 1 message per 500 ms idle, 600 messages total. Consumer
prefetch enabled.

</div>

The p50 of 214 ns is below the 300 ns design target. The p99 tail of
873 ns occurs when both the L3 coherence protocol and a cold instruction
cache miss coincide—an event that the prefetch throttling cannot
entirely eliminate but that occurs with probability $< 10^{-2}$.

## Scenario C: 600-Message Burst

Scenario C sends 600 messages back-to-back with no gap. Producer and
consumer run concurrently, maintaining queue depth.

<div id="tab:scenc">

| Metric | Value (ns) |
|:-------|-----------:|
| p50    |        194 |
| p99    |        364 |

Scenario C: continuous 600-message burst (no gap).

</div>

The p50 of 194 ns means messages wait on average behind $\sim$<!-- -->3
items before consumption—producer and consumer rates are near 1:1. This
represents the steady-state throughput ceiling.

## Scenario F: Batch-8 API

Scenario F evaluates the batch push/pop API with batch size 8. The
producer calls `try_push_batch` for 8 items, and the amortized per-item
producer-side cost is measured.

<div id="tab:scenf">

| Percentile | Value (ns/item) |
|:-----------|----------------:|
| p50        |               2 |
| p90        |              12 |
| p99        |              19 |

Scenario F: batch-8 push, amortized per-item producer-side cost.

</div>

The batch-8 API packs one shadow cursor check (instead of 8), 8 `memcpy`
operations, and 8 release stores into a single call. The median
amortized per-item producer-side cost is 2 ns. With symmetric
consumer-side cost and cross-core transport, end-to-end batch latency is
estimated at 20–30 ns per item, approaching the LMAX Disruptor’s
20–40 ns range .

## Performance Layering

Figure <a href="#fig:layers" data-reference-type="ref"
data-reference="fig:layers">1</a> summarizes the latency decomposition
across increasing levels of hardware contention.

<figure id="fig:layers">
<table>
<thead>
<tr class="header">
<th style="text-align: left;">Layer</th>
<th style="text-align: left;">Condition</th>
<th style="text-align: right;">Latency (p50)</th>
</tr>
</thead>
<tbody>
<tr class="odd">
<td style="text-align: left;">Single-thread push</td>
<td style="text-align: left;">Same core, L1d</td>
<td style="text-align: right;">3 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">Single-thread pop</td>
<td style="text-align: left;">Same core, L1d</td>
<td style="text-align: right;">0 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">Single-thread RT</td>
<td style="text-align: left;">Same core, L1d</td>
<td style="text-align: right;">11 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">Cross-core ping-pong</td>
<td style="text-align: left;">Cores 9<span
class="math inline">↔︎</span>11, L3</td>
<td style="text-align: right;">62 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">Batch-8 amortized</td>
<td style="text-align: left;">Cores 9<span
class="math inline">↔︎</span>11</td>
<td style="text-align: right;">2 ns/item</td>
</tr>
<tr class="even">
<td style="text-align: left;">SMT siblings (est.)</td>
<td style="text-align: left;">Same phys. core, shared L1d</td>
<td style="text-align: right;">20–40 ns</td>
</tr>
</tbody>
</table>
<figcaption>Performance layering from pure instruction cost through
cross-core coherence to SMT sharing.</figcaption>
</figure>

The gap between single-thread (11 ns) and cross-core (62 ns) is
$\sim$<!-- -->51 ns, corresponding almost entirely to L3 cache coherence
protocol physical latency. Reducing this gap further requires hardware
support beyond software optimization: SMT sibling pinning (shared L1d,
no coherence protocol) or instructions like `MOVDIR64B` (Sapphire
Rapids+) for hardware-directed 64 B writes.

# Related Work

## LMAX Disruptor

The LMAX Disruptor  is the most well-known lock-free ring buffer in
production use. It achieves 20–40 ns end-to-end latency on similar
hardware through a multi-producer design using CAS-based claim
strategies. Our SPSC specialization achieves comparable batch latency
while eliminating CAS overhead through single-writer semantics. The
Disruptor’s “gating sequences” concept is analogous to our shadow
cursors, but the Disruptor uses `volatile` sequence fields throughout,
incurring the double-barrier overhead discussed in
Section <a href="#sec:nonvol" data-reference-type="ref"
data-reference="sec:nonvol">3.1</a>.

## Intel DPDK Ring Buffer

The DPDK ring buffer  implements both SPSC and MP/MC modes using
lock-free CAS with a watermark-based enqueue/dequeue protocol. It uses
64-byte cache-line padding but does not isolate against L2 spatial
prefetcher interference. The DPDK implementation targets bulk packet
processing (typically $N \ge 32$) rather than single-element latency,
and its per-element overhead is $\sim$<!-- -->15–20 ns without batch
amortization.

## Academic Ring Buffer Literature

Giacomoni et al.  proposed FastForward, a ring buffer with cache-line
batching for producer-consumer queues, achieving throughput improvements
through spatial locality exploitation. Morrison and Afek  introduced
LCRQ, a linked-list-based concurrent queue with ring-buffer segments
that scales to many cores. Our work differs in focusing on the SPSC
special case, where single-writer invariants permit stronger
mathematical guarantees and lower latency.

The formal treatment of lock-free queues as state machines appears in
Herlihy and Shavit’s textbook , but the specific application of shadow
cursors with amortized remote-load cost $O(1/n)$ is, to our knowledge,
novel.

## Memory Model and Hardware Considerations

Intel’s Software Developer Manual  describes the L2 spatial prefetcher
behavior that motivates our 128 B padding
(Section <a href="#sec:padding" data-reference-type="ref"
data-reference="sec:padding">3.4</a>) and the TSO memory model that
enables the direct-MOV protocol
(Section <a href="#sec:tso" data-reference-type="ref"
data-reference="sec:tso">3.3</a>). The x86 memory ordering rules that
make acquire/release degenerate are formally specified in the x86-TSO
model by Sewell et al. .

# Conclusion and Future Work

We have presented a formally modeled lock-free SPSC ring buffer whose
$\mathbb{Z}/n\mathbb{Z}$ group formulation yields shadow cursor theorems
that eliminate remote cache-line access in the hot path. The C++
implementation combines eight optimizations to achieve 62 ns (p50)
cross-core single-element latency and 2 ns (p50) batch-8 amortized
per-item latency on Cascade Lake-X hardware.

The mathematical model provides more than descriptive power—it directly
generates the correctness proofs for both shadow cursor theorems
(Theorem <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>,
Theorem <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a>) and enables a clean separation between
the protocol (state transitions) and the implementation (memory ordering
and cache placement).

Several directions remain for future work:

1.  **SMT sibling pinning**: Pinning producer and consumer to two
    logical threads of the same physical core would share L1d,
    eliminating coherence protocol latency entirely. Expected cross-core
    latency: 20–30 ns.

2.  **Removing the sequence field**: Using only the head/tail cursor
    difference for slot availability could reduce cross-core latency by
    10–15 ns, at the cost of requiring a remote cursor read per
    operation (defeating the shadow cursor amortization).

3.  **MOVDIR64B instruction**: On Sapphire Rapids and later
    microarchitectures, `MOVDIR64B` provides hardware-accelerated 64 B
    direct writes, potentially reducing cross-core latency by
    $\sim$<!-- -->20 ns.

4.  **Hugepage alignment**: 2 MB pages reduce TLB miss cost from
    $\sim$<!-- -->10 ns to $\sim$<!-- -->3 ns, beneficial for payloads
    exceeding 4 KB.

# Acknowledgments

The author thanks the LMAX team for publishing the Disruptor design,
which inspired the shadow cursor technique, and the Intel compiler team
for the `__atomic` built-in intrinsics that enable cross-platform
correctness with zero x86 overhead.

<div class="thebibliography">

10

M. Thompson, D. Farley, M. Barker, P. Gee, and A. Stewart. Disruptor:
High performance alternative to bounded queues for exchanging data
between concurrent threads. Technical report, LMAX, 2011.

Intel Corporation. Data Plane Development Kit (DPDK) — Ring Library.
<https://doc.dpdk.org/guides/prog_guide/ring_lib.html>, 2023.

T. Blechmann. Boost.Lockfree: Boost C++ lock-free data structures.
<https://www.boost.org/doc/libs/release/doc/html/lockfree.html>, 2023.

Facebook, Inc. Folly: Facebook Open-Source Library —
ProducerConsumerQueue. <https://github.com/facebook/folly>, 2023.

Intel Corporation. *Intel 64 and IA-32 Architectures Software
Developer’s Manual, Volume 3A: System Programming Guide, Part 1*. Order
Number 253668, 2023.

J. Giacomoni, T. Moseley, and M. Vachharajani. FastForward: A
high-performance ring buffer for concurrent producer-consumer patterns.
In *Proceedings of the 13th ACM SIGPLAN Symposium on Principles and
Practice of Parallel Programming (PPoPP)*, 2008.

A. Morrison and Y. Afek. Fast concurrent queues for x86 processors. In
*Proceedings of the 18th ACM SIGPLAN Symposium on Principles and
Practice of Parallel Programming (PPoPP)*, 2013.

M. Herlihy and N. Shavit. *The Art of Multiprocessor Programming*.
Morgan Kaufmann, revised 1st edition, 2012.

P. Sewell, S. Sarkar, S. Owens, F. Zappa Nardelli, and M. O. Myreen.
x86-TSO: A rigorous and usable programmer’s model for x86
multiprocessors. *Communications of the ACM*, 53(7):89–97, 2010.

</div>
