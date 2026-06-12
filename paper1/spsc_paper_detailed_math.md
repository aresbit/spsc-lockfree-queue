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

We begin by building the mathematical model from first principles. Every
definition is motivated by a concrete engineering concern, and every
theorem is proved step by step. Readers unfamiliar with abstract algebra
should not be intimidated: the “$\mathbb{Z}/n\mathbb{Z}$ additive group”
is simply the formal name for “clock arithmetic”—the math you already
know from reading an analog clock, where 11 + 2 = 1 (mod 12).

## Why a Mathematical Model?

A lock-free ring buffer is a concurrent data structure. Its correctness
depends on subtle ordering relationships between two threads that never
explicitly synchronize. Bugs in such code manifest as data corruption
that occurs once per million operations—impossible to debug with print
statements. A mathematical model lets us *prove* correctness before
writing code, and the proofs directly suggest optimizations (the shadow
cursor theorems in
Section <a href="#sec:shadow" data-reference-type="ref"
data-reference="sec:shadow">2.7</a>).

We model three things:

1.  **Space**: the ring itself, as a finite cyclic set.

2.  **Progress**: the producer’s and consumer’s positions, as
    monotonically increasing counters.

3.  **Ownership**: a per-cell state machine encoding whose turn it is to
    access each slot.

## The Ring as $\mathbb{Z}/n\mathbb{Z}$

### What is $\mathbb{Z}/n\mathbb{Z}$?

Consider an analog clock with $n$ hours marked $0, 1, 2, \dots, n-1$.
When the hour hand moves past $n-1$, it wraps to $0$. Mathematically, we
say the clock face is the set $\mathbb{Z}/n\mathbb{Z}$ (pronounced “Z
mod n Z”), meaning the integers modulo $n$.

Addition works modulo $n$: if you are at position $5$ on an $n = 8$
clock and advance by $6$ steps, you end up at
$(5 + 6) \bmod 8 = 11 \bmod 8 = 3$.

Our ring buffer is exactly this: an array of $n$ slots, indexed $0$
through $n-1$, that we traverse circularly.

### Why Must $n$ be a Power of Two?

We require $n = 2^k$ for some integer $k \ge 1$. This is not a
fundamental mathematical requirement—the group $\mathbb{Z}/n\mathbb{Z}$
works for any $n$—but an engineering one. When $n = 2^k$, the modulo
operation $x \bmod n$ is equivalent to the bitwise AND operation
$x \;\&\; (n-1)$:

$$\label{eq:bitmask}
x \bmod 2^k = x \;\&\; (2^k - 1)$$

**Why this matters**: A CPU integer division instruction (`div`) takes
30–90 cycles on modern x86. A bitwise AND (`and`) takes 1 cycle. For a
data structure whose entire purpose is to go fast, saving 29–89 cycles
per operation is essential.

<div class="example">

*Example 1* ($n=8$, $k=3$). $n-1 = 7 = 0111_2$ (binary). For any $x$:
$$\begin{aligned}
x = 0  \;(0000_2) &\implies x \;\&\; 7 = 0 \;(0000_2) = 0 \bmod 8 = 0 \\
x = 5  \;(0101_2) &\implies x \;\&\; 7 = 5 \;(0101_2) = 5 \bmod 8 = 5 \\
x = 8  \;(1000_2) &\implies x \;\&\; 7 = 0 \;(0000_2) = 8 \bmod 8 = 0 \\
x = 13 \;(1101_2) &\implies x \;\&\; 7 = 5 \;(0101_2) = 13 \bmod 8 = 5
\end{aligned}$$ The bitwise AND with $2^k - 1$ extracts the lower $k$
bits, which is exactly the remainder modulo $2^k$.

</div>

<div id="def:capacity" class="definition">

**Definition 1** (Ring Capacity and Mask). Let $n = 2^k$ be the ring
capacity (number of slots). Define the bitmask
$\textit{mask} = n - 1 = 2^k - 1$. For any integer $x$, the slot index
is: $$\text{slot}(x) = x \bmod n = x \;\&\; \textit{mask}$$

</div>

## Dual Monotonic Cursors

Instead of maintaining “head” and “tail” indices that wrap around (and
thus require careful disambiguation of full vs. empty states), we use
two 64-bit unsigned counters that *never wrap in practice* ($2^{64}$
operations at one per nanosecond would take 585 years).

<div id="def:cursors" class="definition">

**Definition 2** (Producer and Consumer Positions). The **producer
position** $p \in \mathbb{Z}_{\ge 0}$ is the number of elements the
producer has *attempted* to write (successfully or not). It increments
by 1 after each successful push.

The **consumer position** $c \in \mathbb{Z}_{\ge 0}$ is the number of
elements the consumer has *successfully* read. It increments by 1 after
each successful pop.

Both counters start at 0 and are strictly non-decreasing (monotonic).
They are *never* reset.

</div>

<div id="def:partial" class="definition">

**Definition 3** (The Partial Order $p \ge c$). At all times, $p \ge c$.
The producer cannot have pushed fewer items than the consumer has
popped. Equivalently, $p - c$ is the number of items currently in the
queue.

</div>

<div class="example">

*Example 2* (Concrete cursor values). Suppose $n = 8$. Initially
$p = 0$, $c = 0$ (empty queue). After 3 pushes: $p = 3$, $c = 0$. Queue
has $3 - 0 = 3$ items. After 2 pops: $p = 3$, $c = 2$. Queue has
$3 - 2 = 1$ item.

The slot indices used by these operations are: $$\begin{aligned}
\text{Push 0: } &\text{slot}(0) = 0 \;\&\; 7 = 0 \\
\text{Push 1: } &\text{slot}(1) = 1 \;\&\; 7 = 1 \\
\text{Push 2: } &\text{slot}(2) = 2 \;\&\; 7 = 2 \\
\text{Pop 0:  } &\text{slot}(0) = 0 \;\&\; 7 = 0 \quad\text{(reads from slot 0)} \\
\text{Pop 1:  } &\text{slot}(1) = 1 \;\&\; 7 = 1 \quad\text{(reads from slot 1)}
\end{aligned}$$ Notice that after pushing item 2, the producer wrote to
slot $2 \bmod 8 = 2$. After $p$ reaches 8, the producer wraps: item 8
goes to slot $8 \bmod 8 = 0$, overwriting the same physical slot as item
0—but item 0 was already consumed, so this is safe.

</div>

<div id="def:queue_state" class="definition">

**Definition 4** (Queue State via Cursor Difference). The queue is
**empty** iff $p = c$ (no unread data).

The queue is **full** iff $p - c = n$ (the producer has lapped the
consumer by exactly one full ring traversal).

The intermediate states satisfy $0 \le p - c \le n$.

</div>

**Why this works**: Since $p$ and $c$ are monotonic counters that never
wrap, the difference $p - c$ is always well-defined as an unsigned
quantity (no ambiguous “empty or full?” problem that plagues head/tail
index designs). The condition $p - c = n$ means the producer has written
exactly $n$ more items than the consumer has read—every slot is
occupied.

## The Per-Cell Sequence Number

If we only had $p$ and $c$, the producer would need to read $c$ to check
whether the ring is full, and the consumer would need to read $p$ to
check whether the ring is empty. Both reads cross core boundaries and
trigger cache coherence traffic. Instead, we introduce a per-cell
**sequence number** that encodes ownership locally.

<div id="def:cell" class="definition">

**Definition 5** (Cell Structure). Each ring cell at physical index
$i \in \{0, \dots, n-1\}$ contains:

- `seq`: a 64-bit signed integer (why signed: see
  Remark <a href="#rem:signed" data-reference-type="ref"
  data-reference="rem:signed">1</a>).

- `buf`: the payload storage (aligned to the payload type’s alignment).

</div>

<div id="def:seq_encoding" class="definition">

**Definition 6** (Sequence Encoding). The sequence field encodes a
**global position** in the infinite sequence of operations. For a cell
at physical index $i$, after it has been through $L$ complete
producer-consumer cycles, its sequence value is:
$$s[i] = L \times n + i$$ where $L \in \mathbb{Z}_{\ge 0}$ is the **lap
number**—how many times the producer has completed a full traversal of
the ring.

**Initial state**: $s[i] = 0 \times n + i = i$. This means “the cell is
free for the producer to write at lap 0, position $i$.”

</div>

<div class="example">

*Example 3* (Sequence values for $n = 8$, step by step). Let’s trace the
first 12 operations on an $n = 8$ ring. We’ll show which cell gets
written, and how its sequence number changes.

**Initial state** (all cells free):

<div class="center">

|   Index $i$   |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:-------------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| $s[i]$ (init) |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |

</div>

**Producer pushes item \#0**:

- Producer position $p = 0$. Target slot:
  $\text{slot}(0) = 0 \;\&\; 7 = 0$.

- Check: $s[0] = 0$, which equals $p = 0$. Cell is free! Write.

- After writing payload, set $s[0] = p + 1 = 1$ (meaning “item \#0 ready
  for consumer at position 0”).

- $p \leftarrow 1$.

**Producer pushes items \#1 through \#7 similarly**:

- Push \#1: $p=1$, slot 1, $s[1]=1$ matches $\checkmark$, set $s[1]=2$,
  $p \leftarrow 2$.

- Push \#2: $p=2$, slot 2, $s[2]=2$ matches $\checkmark$, set $s[2]=3$,
  $p \leftarrow 3$.

- …

- Push \#7: $p=7$, slot 7, $s[7]=7$ matches $\checkmark$, set $s[7]=8$,
  $p \leftarrow 8$.

State after 8 pushes (ring full):

<div class="center">

| Index $i$ |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:---------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
|  $s[i]$   |  1  |  2  |  3  |  4  |  5  |  6  |  7  |  8  |

</div>

Note: each $s[i]$ now equals the “ready” marker
$p_{\text{at\_write}} + 1$. $p = 8$, $c = 0$, $p - c = 8 = n$ (full).

**Consumer pops items \#0 through \#7**:

- Pop \#0: $c=0$, slot $0 \;\&\; 7 = 0$. Check: $s[0] = 1$, equals
  $c + 1 = 1$. Ready! Read payload.

- After reading, set $s[0] = c + n = 0 + 8 = 8$ (“cell reclaimed for lap
  1, producer position 8”).

- $c \leftarrow 1$.

- Pop \#1: $c=1$, slot 1, $s[1]=2 = c+1 \checkmark$, set $s[1]=1+8=9$,
  $c \leftarrow 2$.

- …

- Pop \#7: $c=7$, slot 7, $s[7]=8 = c+1 \checkmark$, set $s[7]=7+8=15$,
  $c \leftarrow 8$.

State after 8 pops (ring empty again):

<div class="center">

| Index $i$ |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:---------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
|  $s[i]$   |  8  |  9  | 10  | 11  | 12  | 13  | 14  | 15  |

</div>

Now $p = 8$, $c = 8$, $p - c = 0$ (empty).

**Producer pushes item \#8 (lap 1 begins)**:

- $p = 8$. Target slot: $8 \;\&\; 7 = 0$ (same physical slot as item
  \#0!).

- Check: $s[0] = 8$, equals $p = 8$. Free! (The cell was reclaimed by
  the consumer at $c=0$, setting $s[0] = 0 + 8 = 8$, which is exactly
  what the producer expects at position 8.)

- Write payload, set $s[0] = 8 + 1 = 9$, $p \leftarrow 9$.

This example shows the fundamental insight: the sequence number encodes
*both* the physical slot index *and* the lap number in a single integer.
The producer checks $s[\text{slot}(p)] = p$ (do the lap numbers match?)
and the consumer checks $s[\text{slot}(c)] = c + 1$ (did the producer
advance the sequence by exactly 1?).

</div>

## The State Machine

Each cell’s sequence field is governed by a deterministic state machine
with three states per lap cycle:

<div id="def:transitions" class="definition">

**Definition 7** (Cell State Transitions). For a cell at physical index
$i$, starting at lap $L$, the sequence evolves as:
$$\underbrace{Ln + i}_{\text{Free (producer can write)}}
\;\xrightarrow{\text{producer writes}}\;
\underbrace{Ln + i + 1}_{\text{Ready (consumer can read)}}
\;\xrightarrow{\text{consumer reads}}\;
\underbrace{Ln + i + n}_{\text{Done (back to free, lap $L+1$)}}$$

In more compact form, the unidirectional chain is:
$$i \;\rightarrow\; i+1 \;\rightarrow\; i+n \;\rightarrow\; i+2n \;\rightarrow\;
i+2n+1 \;\rightarrow\; \cdots$$

</div>

<div class="example">

*Example 4* (Full lap cycle for slot 0, $n=8$). $$\begin{aligned}
\text{Lap 0, Free:  } & s[0] = 0      & \text{(initial, $L=0$, $i=0$: $0 \times 8 + 0 = 0$)} \\
\text{Lap 0, Ready: } & s[0] = 1      & \text{(producer wrote item \#0: $0 \times 8 + 0 + 1 = 1$)} \\
\text{Lap 1, Free:  } & s[0] = 8      & \text{(consumer read item \#0: $0 \times 8 + 0 + 8 = 8$)} \\
\text{Lap 1, Ready: } & s[0] = 9      & \text{(producer wrote item \#8: $1 \times 8 + 0 + 1 = 9$)} \\
\text{Lap 2, Free:  } & s[0] = 16     & \text{(consumer read item \#8: $1 \times 8 + 0 + 8 = 16$)} \\
&\;\;\vdots &
\end{aligned}$$ Notice the pattern: Free states are multiples of 8
($0, 8, 16, \dots$); Ready states are one more than the producer’s
position at write time ($1, 9, 17, \dots$).

</div>

## The Lock-Free Protocol

With the sequence encoding defined, the producer and consumer protocols
are straightforward.

### Producer Protocol

1.  Read own position: $p \leftarrow \textit{produced\_}$.

2.  Compute target slot: $i = p \;\&\; (n-1)$.

3.  **Check**: load $s[i]$ with acquire semantics. If $s[i] = p$, the
    slot is free (lap numbers match). Otherwise, the ring is full—return
    false.

4.  **Write**: copy payload into $\textit{cells}[i].\textit{buf}$.

5.  **Publish**: store $s[i] = p + 1$ with release semantics. This
    signals the consumer that the data is ready.

6.  Advance: $\textit{produced\_} \leftarrow p + 1$.

### Consumer Protocol

1.  Read own position: $c \leftarrow \textit{consumed\_}$.

2.  Compute target slot: $i = c \;\&\; (n-1)$.

3.  **Check**: load $s[i]$ with acquire semantics. If $s[i] = c + 1$,
    the slot contains ready data. Otherwise, the ring is empty—return
    false.

4.  **Read**: copy payload from $\textit{cells}[i].\textit{buf}$ to
    output.

5.  **Reclaim**: store $s[i] = c + n$ with release semantics. This
    signals the producer that the slot is free for the next lap.

6.  Advance: $\textit{consumed\_} \leftarrow c + 1$.

<div id="rem:signed" class="remark">

*Remark 1* (Why i64 (signed) for seq). The sequence field is `i64`
(signed 64-bit integer), not `u64`. The consumer’s check is
$s[i] = c + 1$. Under two’s complement arithmetic (used by all modern
CPUs), `u64` unsigned subtraction wraps: if somehow $s[i] < c + 1$ due
to a bug, $(s[i] - c - 1)$ would underflow to an enormous positive
number. With `i64`, the same expression becomes a negative number, which
is immediately recognizable as an error condition in a debugger. Both
types occupy 8 bytes, so there is no space cost. For the producer, the
check $s[i] - p$ being negative (when full) is also naturally expressed
with signed arithmetic.

</div>

## Shadow Cursor Theorems

The protocol above requires the producer to load $s[\text{slot}(p)]$ on
every push and the consumer to load $s[\text{slot}(c)]$ on every pop.
When the producer and consumer run on different cores, these loads
access cache lines that may be in the remote core’s L1d in Modified
state, triggering cross-core coherence traffic (~40–50 ns per load on
Cascade Lake-X).

The key insight—which we formalize as two theorems—is that the producer
already knows whether the ring is full without reading any cell’s
sequence, *provided it has a recent-enough estimate of the consumer’s
position*.

<div id="def:shadow" class="definition">

**Definition 8** (Shadow Cursors). Let $\hat{c}$ be the producer’s
**shadow cursor**: a cached copy of the consumer position $c$, stored on
the producer’s private cache line and updated periodically via a relaxed
(non-synchronizing) load of the consumer’s *consumed\_* variable.

Let $\hat{p}$ be the consumer’s **shadow cursor**: a cached copy of the
producer position $p$, stored on the consumer’s private cache line and
updated analogously.

Both shadows satisfy: $$\begin{aligned}
\hat{c} &\le c \quad\text{(shadow lags behind or equals true consumer position)} \label{eq:chat_le_c} \\
\hat{p} &\le p \quad\text{(shadow lags behind or equals true producer position)} \label{eq:phat_le_p}
\end{aligned}$$ These inequalities hold because the true cursors are
monotonic (they only increase) and the shadow loads are relaxed (they
may return a stale value from before the most recent increment, but
never a future value).

</div>

<div id="thm:prod" class="theorem">

**Theorem 1** (Producer Shadow Theorem). *If the producer’s shadow
cursor satisfies $p - \hat{c} < n$, then the slot at index
$\text{slot}(p) = p \;\&\; (n-1)$ is guaranteed to be free. The producer
can proceed to write without loading any cell’s sequence field.*

</div>

<div class="proof">

*Proof.* We prove this by chaining three inequalities.

**Step 1 — Relate shadow to true cursor.** From the monotonicity of $c$
(Definition <a href="#def:cursors" data-reference-type="ref"
data-reference="def:cursors">2</a>) and the relaxed load semantics
(Definition <a href="#def:shadow" data-reference-type="ref"
data-reference="def:shadow">8</a>), we have: $$\hat{c} \le c$$ This
means the shadow is a *lower bound* on the true consumer position. The
consumer may have advanced further than $\hat{c}$ since the last
refresh, but it definitely has not advanced less.

**Step 2 — Relate the shadow condition to the true difference.** We are
given the hypothesis: $p - \hat{c} < n$. Since $\hat{c} \le c$, the
quantity $c - \hat{c}$ is non-negative. Therefore: $$\begin{aligned}
p - c &= p - \hat{c} - (c - \hat{c}) \nonumber \\
      &\le p - \hat{c} \nonumber \\
      &< n \label{eq:step2}
\end{aligned}$$ The inequality transitions from $p - \hat{c}$ to $p - c$
by *subtracting* a non-negative quantity $(c - \hat{c})$, which can only
make the left-hand side smaller (or keep it the same if $c = \hat{c}$).
Since we already know $p - \hat{c} < n$, we conclude $p - c < n$.

**Step 3 — Apply the queue state definition.** From
Definition <a href="#def:queue_state" data-reference-type="ref"
data-reference="def:queue_state">4</a>, the ring is full exactly when
$p - c = n$. Since we have proved $p - c < n$, the ring is **not full**.
Therefore at least one slot is free.

**Step 4 — Identify which slot.** Because the producer is the only
writer (SPSC), and the producer always writes slots in order (slot 0, 1,
2, …, $n-1$, 0, 1, …), the next slot the producer would write to is
$\text{slot}(p)$. If any earlier slot were still occupied, the consumer
would be behind, and the producer would be blocked—but we just proved
the producer is not blocked. Therefore $\text{slot}(p)$ is free.

Formally, the producer invariant is: if $p - c < n$, then the slot at
index $p \bmod n$ is free. This follows from the FIFO ordering guarantee
and the fact that the consumer processes slots in the same order the
producer writes them. ◻

</div>

<div id="thm:cons" class="theorem">

**Theorem 2** (Consumer Shadow Theorem). *If the consumer’s shadow
cursor satisfies $c < \hat{p}$, then the slot at index
$\text{slot}(c) = c \;\&\; (n-1)$ is guaranteed to contain ready data.
The consumer can proceed to read without loading any cell’s sequence
field.*

</div>

<div class="proof">

*Proof.* This proof is simpler because the consumer’s condition does not
involve the ring capacity.

**Step 1 — Relate shadow to true cursor.** From
Definition <a href="#def:shadow" data-reference-type="ref"
data-reference="def:shadow">8</a>, we have $\hat{p} \le p$ (the shadow
is a lower bound on the true producer position).

**Step 2 — Chain the inequalities.** We are given $c < \hat{p}$.
Combining: $$c < \hat{p} \le p$$ Therefore $c < p$, which means
$p - c > 0$.

**Step 3 — Apply the queue state definition.** $p - c > 0$ means the
ring is **not empty**
(Definition <a href="#def:queue_state" data-reference-type="ref"
data-reference="def:queue_state">4</a>). At least one item is available
for consumption.

**Step 4 — Identify which item.** By the single-consumer invariant
(consumer processes slots in FIFO order), the next item to consume
resides at $\text{slot}(c)$. Since the producer has published at least
$p - c > 0$ items past the consumer’s position, the item at
$\text{slot}(c)$ must be among them.

More precisely, the producer publishes item at position $x$ (where
$x = p$ at write time) by setting $s[\text{slot}(x)] = x + 1$. The
consumer at position $c$ checks for $s[\text{slot}(c)] = c + 1$. If
$c < p$, then the producer position has advanced past $c$, meaning the
producer has written $s[\text{slot}(c)] = c + 1$ at some point. Since no
one else writes $s[\text{slot}(c)]$ until the consumer reads and
releases it, the value $s[\text{slot}(c)]$ is still $c + 1$ (the
consumer hasn’t consumed it yet). Therefore the slot is ready. ◻

</div>

## Amortized Cost Analysis

<div id="cor:amortized" class="corollary">

**Corollary 3** (Amortized Remote Load Cost). *With shadow cursors, the
number of remote cache-line loads (the expensive cross-core operation)
per push or pop is $O(1/n)$ amortized, where $n$ is the ring capacity.*

</div>

<div class="proof">

*Proof.* Consider the producer. The shadow check $p - \hat{c} < n$
succeeds (returns true) for $n$ consecutive operations after each
refresh of $\hat{c}$. Why? Because after refreshing
$\hat{c} \leftarrow c$, the true consumer position $c$ must advance by
at least $n$ positions (a full ring traversal) before the condition
$p - \hat{c} < n$ can fail. The consumer advances once per pop, which
requires the producer to first push those items.

More precisely:

- After refresh, $\hat{c} = c$ (the load sees the current value).

- The producer then pushes. Each push increments $p$ by 1.

- After $n$ pushes, $p$ has increased by $n$, so $p - \hat{c}$ has
  increased by $n$.

- The consumer pops items, incrementing $c$. But $\hat{c}$ is stale (not
  refreshed), so $p - \hat{c}$ decreases only when the producer
  refreshes.

- The condition $p - \hat{c} < n$ fails at most once every $n$ producer
  operations (when the producer “laps” the stale shadow by $n$).

Therefore, the producer pays one remote load per $n$ successful pushes.
The amortized remote-load cost per push is $\frac{1}{n}$ loads. For
$n = 1024$, this is approximately 0.001 remote loads per push.

The consumer analysis is symmetric: the consumer refreshes $\hat{p}$ at
most once every $n$ pops. ◻

</div>

<div class="example">

*Example 5* (Amortization with concrete numbers). Let $n = 1024$. The
producer refreshes $\hat{c}$ once, then successfully pushes 1024 items
using only local comparisons ($p - \hat{c} < 1024$). The 1025th push may
fail the shadow check and trigger a refresh. On Cascade Lake-X, a remote
load costs ~40–50 ns, while a local comparison costs ~0.3 ns (1 cycle at
3 GHz). Over 1024 operations:

$$\begin{aligned}
\text{Without shadow: } & 1024 \times 45\,\text{ns} = 46,\!080\,\text{ns} \\
\text{With shadow: }    & 1023 \times 0.3\,\text{ns} + 1 \times 45\,\text{ns}
                        \approx 307 + 45 = 352\,\text{ns}
\end{aligned}$$

The shadow cursor provides a $\sim 130\times$ reduction in remote-load
overhead.

</div>

## Happens-Before and Memory Ordering

The lock-free protocol relies on release-acquire pairs to establish
happens-before relationships between the producer and consumer threads.

<div id="def:release_acquire" class="definition">

**Definition 9** (Release-Acquire Pair). A **release store** on atomic
variable $X$ with value $v$ synchronizes-with an **acquire load** on $X$
that reads $v$. In the C++ memory model (`__ATOMIC_RELEASE` /
`__ATOMIC_ACQUIRE`), this establishes a **happens-before** edge: all
memory writes before the release store become visible to the thread
performing the acquire load.

</div>

### Producer $\to$ Consumer Happens-Before

1.  Producer writes payload to $\textit{cells}[i].\textit{buf}$.
    (Regular store, no barrier—the payload is just bytes.)

2.  Producer performs `st_rel(&cells[i].seq, p + 1)`. This is a
    **release store**. The compiler barrier ensures all prior writes
    (the payload) are committed before this store.

3.  Consumer performs $\textit{seq} = \texttt{ld\_acq(\&cells[i].seq)}$
    and sees $p + 1$. This is an **acquire load** that synchronizes-with
    the release store.

4.  The happens-before edge guarantees: when the consumer reads
    $\textit{cells}[i].\textit{buf}$, it sees the exact bytes the
    producer wrote. No tearing, no stale data.

### Consumer $\to$ Producer Happens-Before (Slot Reclamation)

1.  Consumer reads payload (the data is already visible due to the
    previous happens-before edge).

2.  Consumer performs `st_rel(&cells[i].seq, c + n)`. This release store
    signals “slot reclaimed.”

3.  Producer (on the next lap) performs
    $\textit{seq} = \texttt{ld\_acq(\&cells[i].seq)}$ and sees
    $c + n = p$ (matching the producer’s new position at the start of
    the next lap; see
    Example <a href="#ex:lap" data-reference-type="ref"
    data-reference="ex:lap">6</a> below). This acquire load
    synchronizes-with the consumer’s release store, guaranteeing the
    producer sees all the consumer’s reads as complete—the slot is truly
    free.

<div id="ex:lap" class="example">

*Example 6* (Release-acquire matching across laps). For slot $i = 0$,
$n = 8$, after the first full cycle (Example in
Section <a href="#sec:model" data-reference-type="ref"
data-reference="sec:model">2</a>):

- Consumer at $c=0$ releases: $s[0] \leftarrow 0 + 8 = 8$ (release
  store).

- Producer at $p=8$ (next lap, same physical slot) acquires: checks
  $s[0] = 8$, matches $p = 8$! The value $8$ written by the consumer
  happens to equal the producer’s position in the new lap, because:
  $$c + n = 0 + 8 = 8, \quad\text{and}\quad p_{\text{new\_lap}} = 8$$
  This is no coincidence: $p$ increments monotonically, and after one
  full ring traversal ($n$ pushes), $p \leftarrow p_{\text{old}} + n$.
  The consumer’s release write $c + n$ is exactly the value the producer
  expects when it returns to this slot.

</div>

## Why x86 TSO Makes This Free

The x86 memory model is **Total Store Order** (TSO) , which provides
stronger guarantees than the C++ abstract machine requires.

<div id="def:tso" class="definition">

**Definition 10** (x86 TSO Guarantees). Under x86 TSO:

1.  **Store $\to$ Store ordering**: Stores appear to all other cores in
    the order they were issued. If core A writes address X, then address
    Y, core B will never see the write to Y before the write to X.

2.  **Load $\to$ Load ordering**: Loads appear to all other cores in
    program order. If core B reads X, then Y, it will never see the new
    value of Y while still seeing the old value of X (assuming the
    writes were ordered).

3.  **The only reordering**: A store followed by a load to a *different*
    address may appear to execute out of order (Store-Load reordering).
    This is the hardware optimization behind store buffers.

</div>

**Why this matters for our protocol**:

The producer’s critical ordering is:
$$\text{write payload} \;\rightarrow\; \text{write } s[i] = p + 1$$
Under TSO (guarantee 1), these stores are never reordered. The consumer,
upon seeing $s[i] = p + 1$, is guaranteed to see the payload. No fence
needed.

The consumer’s critical ordering is:
$$\text{read } s[i] \;\rightarrow\; \text{read payload}$$ Under TSO
(guarantee 2), these loads are never reordered. The payload read cannot
float above the sequence check. No fence needed.

The only reordering (Store $\to$ Load to different addresses) never
occurs in our protocol on the *same* cell’s sequence field within one
thread’s operation—the producer stores to `buf`, stores to `seq`, then
the *next* operation increments `produced_` (a different address). If
the increment of `produced_` becomes visible before the store to `seq`,
the consumer might see a stale `produced_` (only used for shadow
cursors), which is safe because shadows are conservative lower bounds.

<div class="corollary">

**Corollary 4** (x86 Instruction Cost). *On x86, `__ATOMIC_ACQUIRE` and
`__ATOMIC_RELEASE` compile to plain `MOV` instructions. There is no
`LOCK` prefix, no `MFENCE`, and no `LFENCE`. The only cost is the
compiler barrier that prevents instruction reordering across the atomic
boundary.*

</div>

<div class="remark">

*Remark 2* (Why Use Atomics at All on x86?). If TSO guarantees
everything we need, why not use plain (non-atomic) loads and stores? Two
reasons:

First, **compiler barriers**: Without `__atomic_load_n` or
`__atomic_store_n`, the compiler is free to reorder instructions
aggressively. It might hoist a load of $s[i]$ above a store to
$\textit{cells}[i].\textit{buf}$, breaking the happens-before chain. The
atomic intrinsics insert compiler fences that prevent this.

Second, **portability**: On weakly-ordered architectures (ARM, RISC-V,
PowerPC), `__ATOMIC_ACQUIRE` and `__ATOMIC_RELEASE` emit the necessary
memory barrier instructions (`dmb`, `fence`). Our code is correct on all
architectures without modification.

</div>

## Correctness of the State Machine

<div id="thm:determinism" class="theorem">

**Theorem 5** (State Machine Determinism). *Each cell’s sequence field
$s[i]$ follows a deterministic unidirectional chain of values. At any
point, exactly one thread (producer or consumer) is authorized to write
to $s[i]$, depending on whether $s[i] \equiv i \pmod{n}$ (producer’s
turn, because $s[i] = Ln + i$ and $p = Ln + i$ at the start of lap $L$)
or $s[i] \equiv i + 1 \pmod{n}$ (consumer’s turn, because
$s[i] = Ln + i + 1$ and $c = Ln + i$ at time of consumption).*

</div>

<div class="proof">

*Proof.* **Producer turn**: The producer writes to $s[i]$ when
$s[i] = p$ (the cell is free). At this point $s[i] = Ln + i$ for some
lap $L$, and $p = Ln + i$. The producer changes $s[i]$ to
$p + 1 = Ln + i + 1$. After this write, the producer increments $p$, so
$p$ now equals $Ln + i + 1$, which does NOT match $s[i]$ (since
$s[i] = Ln + i + 1 \ne p = Ln + i + 1$ on any future lap), so the
producer will *not* write to this cell again until the consumer releases
it.

**Consumer turn**: The consumer writes to $s[i]$ when $s[i] = c + 1$. At
this point $s[i] = Ln + i + 1$ and $c = Ln + i$. The consumer changes
$s[i]$ to $c + n = Ln + i + n = (L+1)n + i$. After this write, the
consumer increments $c$, so $c$ now equals $Ln + i + 1$, which does NOT
match $s[i]$ (since $s[i] = (L+1)n + i \ne Ln + i + 1 = c$). The
producer will later match $s[i] = (L+1)n + i$ with $p = (L+1)n + i$ at
the start of lap $L+1$.

**At all times**, $s[i]$ alternates between the two forms:

- $Ln + i$ (free): only the producer sees this as matching $p$. The
  consumer would need $c + 1 = Ln + i$, but the consumer reaches
  position $Ln + i - 1$ at most, since $c$ lags behind $p$ by at most
  $n$.

- $Ln + i + 1$ (ready): only the consumer sees this as matching $c + 1$.
  The producer would need $p = Ln + i + 1$, but $p$ has already advanced
  to at least $Ln + i + 1$ and will not match until the consumer
  releases the slot to $(L+1)n + i$.

Thus, there is never contention: exactly one thread is authorized to
write $s[i]$ at any time. ◻

</div>

## Summary of Mathematical Model

We have established:

1.  The ring is $\mathbb{Z}/n\mathbb{Z}$ with $n = 2^k$, using bitwise
    AND for $O(1)$ slot indexing
    (Definition <a href="#def:capacity" data-reference-type="ref"
    data-reference="def:capacity">1</a>).

2.  Producer and consumer positions $p, c \in \mathbb{Z}_{\ge 0}$ are
    monotonic counters satisfying $p \ge c$ and $0 \le p - c \le n$
    (Definitions <a href="#def:cursors" data-reference-type="ref"
    data-reference="def:cursors">2</a>,
    <a href="#def:partial" data-reference-type="ref"
    data-reference="def:partial">3</a>,
    <a href="#def:queue_state" data-reference-type="ref"
    data-reference="def:queue_state">4</a>).

3.  Each cell’s sequence field $s[i] = Ln + i$ encodes the lap number
    $L$, creating a unidirectional state chain
    $i \to i+1 \to i+n \to i+2n \to \cdots$
    (Definitions <a href="#def:seq_encoding" data-reference-type="ref"
    data-reference="def:seq_encoding">6</a>,
    <a href="#def:transitions" data-reference-type="ref"
    data-reference="def:transitions">7</a>).

4.  The lock-free protocol uses release-acquire pairs on $s[i]$ to
    establish producer $\to$ consumer and consumer $\to$ producer
    happens-before edges
    (Section <a href="#sec:model" data-reference-type="ref"
    data-reference="sec:model">2</a>).

5.  Two shadow cursor theorems prove that $p - \hat{c} < n$ suffices for
    the producer to proceed
    (Theorem <a href="#thm:prod" data-reference-type="ref"
    data-reference="thm:prod">1</a>) and $c < \hat{p}$ suffices for the
    consumer (Theorem <a href="#thm:cons" data-reference-type="ref"
    data-reference="thm:cons">2</a>), reducing remote cache-line loads
    from $O(1)$ to $O(1/n)$ per operation
    (Corollary <a href="#cor:amortized" data-reference-type="ref"
    data-reference="cor:amortized">3</a>).

6.  Under x86 TSO, all atomic operations compile to plain `MOV`
    instructions, making the protocol essentially overhead-free
    (Corollary <a href="#def:tso" data-reference-type="ref"
    data-reference="def:tso">10</a>).

7.  The state machine is deterministic and contention-free
    (Theorem <a href="#thm:determinism" data-reference-type="ref"
    data-reference="thm:determinism">5</a>).

# Design and Implementation

Our implementation is a C++17 header-only template library (`spsc.hpp`,
$\sim$<!-- -->420 lines). The mathematical model translates directly to
data structures and algorithms.

## Core Data Structure

```
template<class T, bool UseShadow = true>
struct Ring {
    struct alignas(64) Cell {
        i64          seq;  // NOT volatile (see Sec. 3.2)
        alignas(T)   u8 buf[sizeof(T)];
    };

    // Producer-private (128B padded)
    alignas(128) u64 produced_ = 0;
    u64               cached_consumed_ = 0; // shadow: \hat{c}
    u8 _p0[128 - 2*sizeof(u64)] = {};

    // Consumer-private (128B padded)
    alignas(128) u64 consumed_ = 0;
    u64               cached_produced_ = 0; // shadow: \hat{p}
    u8 _p1[128 - 2*sizeof(u64)] = {};

    // Read-only metadata (128B padded)
    alignas(128) Cell* cells_ = nullptr;
    u64                  capacity_ = 0;       // n
    u64                  mask_     = 0;       // n - 1
};
```

The layout directly mirrors the mathematical model:

- `produced_` stores $p$; `consumed_` stores $c$.

- `cached_consumed_` stores $\hat{c}$; `cached_produced_` stores
  $\hat{p}$.

- `capacity_` stores $n$; `mask_` stores $n - 1$.

- Each `Cell` holds `seq` ($s[i]$) and `buf` (payload).

## Non-Volatile Sequence with Explicit Atomics

Earlier versions used `volatile i64 seq` in `Cell`. While `volatile`
prevents dead-store elimination, it also prevents register promotion of
`produced_` and `consumed_` across loop iterations—the compiler must
emit a load and store for every access, costing 4–6 extra cycles per
operation. Since `__atomic_load_n` and `__atomic_store_n` already
provide compiler barriers, the `volatile` qualifier adds a *double
barrier* that hurts performance without improving correctness. Dropping
`volatile` lets the compiler keep `produced_` and `consumed_` in
registers across tight loops, saving those cycles.

## Shadow Cursor Hot Path

Theorem <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a> and
Theorem <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a> are implemented as the `UseShadow`
template parameter (default `true`).
Listing <a href="#lst:push" data-reference-type="ref"
data-reference="lst:push">[lst:push]</a> shows the producer hot path.

```
bool try_push(const T& v) {
    u64 p = produced_;
    Cell* c = cells_ + (p & mask_);
    if constexpr(UseShadow) {
        // Theorem 1: p - \hat{c} < n => slot free
        if(__builtin_expect(
             p - cached_consumed_ < capacity_, 1)) {
            copy_(c->buf, &v, sizeof(T));          // write payload
            st_rel(&c->seq, (i64)(p + 1));          // publish: s[i] = p+1
            produced_ = p + 1;                      // advance p
            return true;
        }
        // Shadow failed: refresh \hat{c} (1 remote load)
        cached_consumed_ = ld_rlx(&consumed_);
        if(p - cached_consumed_ >= capacity_)
            return false;                           // truly full
        copy_(c->buf, &v, sizeof(T));
        st_rel(&c->seq, (i64)(p + 1));
        produced_ = p + 1;
        return true;
    }
    // ... fallback: per-cell seq check (UseShadow=false)
}
```

The hot path (the `__builtin_expect(..., 1)` branch) executes:

1.  One local integer comparison: $p - \hat{c} < n$ (L1d hit,
    $\sim$<!-- -->1 cycle).

2.  One `memcpy` of the payload (AVX-512: 3 vector stores,
    $\sim$<!-- -->8 cycles).

3.  One release store to $\texttt{cells}[i].\texttt{seq}$ (plain `MOV`,
    $\sim$<!-- -->1 cycle).

4.  One increment of $\texttt{produced\_}$ (in register, $\sim$<!-- -->1
    cycle).

Total: $\sim$<!-- -->11 cycles = 3.7 ns at 3 GHz.

The slow path (shadow refresh) executes at most once per $n$ operations
(Section <a href="#sec:shadow" data-reference-type="ref"
data-reference="sec:shadow">2.7</a>) and costs one relaxed load from the
consumer’s cache line ($\sim$<!-- -->40–50 ns on Cascade Lake-X).

## x86 TSO Direct-MOV Protocol

Our atomic primitives are:

```
static inline i64 ld_acq(const i64* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void st_rel(i64* p, i64 v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
static inline u64 ld_rlx(const u64* p) {       // for shadow refresh
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline void st_rlx_u64(u64* p, u64 v) { // for initialization
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}
```

As argued in Section <a href="#sec:model" data-reference-type="ref"
data-reference="sec:model">2</a> (TSO analysis), on x86 these compile to
plain `MOV` with zero additional instructions. The compiler barrier
(prohibiting instruction reordering across the atomic boundary) is the
sole runtime cost, and even that is often zero because the surrounding
code naturally has the right ordering.

## 128B Cache Line Padding

Intel’s L2 spatial prefetcher (described in Intel SDM Vol. 3,
Section 11.4.3 ) prefetches the adjacent 64 B cache line on every demand
miss. With conventional 64 B alignment, `produced_` and `consumed_`
would sit on adjacent cache lines. A demand miss on `consumed_` would
pull `produced_` into the consumer core’s L2—creating *false sharing*
despite each variable being single-writer. When the producer later
writes `produced_`, it must invalidate the consumer’s copy, triggering
an additional MESI protocol round-trip per operation.

We use 128 B alignment (`alignas(128)`) for the three variable groups
(producer state, consumer state, metadata), separated by explicit
padding arrays. This places a full 64 B gap between adjacent groups,
outside the L2 spatial prefetcher’s reach.

**Empirical validation**: On our Cascade Lake-X test machine, switching
from 64 B to 128 B padding reduced cross-core ping-pong latency from
135 ns (p50) to 78 ns (p50)—a 42% reduction.

## Batch Operations

The batch API applies one shadow cursor check to $N$ messages, then
performs $N$ `memcpy` operations and $N$ release stores:

```
// Reserve + commit (zero-copy path for maximum throughput)
T* reserve_n(u64 count);
void commit_n(u64 count);

// Value-copy batch path
u64 try_push_batch(const T* items, u64 count);
u64 try_pop_batch(T* out, u64 count);
```

The amortized per-item cost is $(N \cdot C_{\text{memcpy}} + N \cdot
C_{\text{store}}) / N = C_{\text{memcpy}} + C_{\text{store}}$,
independent of the per-operation fixed overhead $C_{\text{check}}$. For
$N \ge 16$, the effective per-item latency falls below 5 ns on Skylake+
microarchitectures.

## AVX-512 memcpy

With `-march=skylake-avx512`, `__builtin_memcpy(d, s, 152)` compiles to:

- 2 $\times$ `vmovdqu64 zmm` (64 B each) — 128 bytes

- 1 $\times$ `vmovdqu xmm` (16 B) — 16 bytes

- Remaining 8 bytes: scalar spill

Without AVX-512, the same copy requires 10 $\times$ `movdqa` (128-bit
moves). Push latency dropped from 6 ns to 3 ns.

## NUMA-Aware Allocation and Idle Prefetch

The `init_numa(capacity, node)` method uses `libnuma`’s
`numa_alloc_onnode` to place ring buffer memory on a specified NUMA
node. On multi-socket systems, this avoids cross-socket QPI/UPI traffic
that adds 100–300 ns. On single-socket systems it is a no-op.

For long-idle scenarios (500 ms gaps between messages), the consumer
uses a compile-time template parameter to optionally include a throttled
`warm()` call that issues `__builtin_prefetch` with temporal hint 3 to
pin cell cache lines in L1d during idle periods. The compile-time split
ensures scenarios that do not need prefetch pay zero overhead.

# Experimental Evaluation

## Experimental Setup

All experiments run on an Intel i9-10980XE (Cascade Lake-X) with 18
cores and 18 threads (Hyper-Threading disabled), clocked at 3.0 GHz.
Cache hierarchy: L1d 32 KB/core, L2 1 MB/core, L3 25 MB shared. Cores
9–17 are isolated via `isolcpus=9-17`. The system has a single NUMA
node.

Compiler: GCC 9.3.1 with `-O3 -march=skylake-avx512 -flto`. Message
payload: 152-byte envelope (4 B tag + 4 B padding + 140 B data). Ring
capacity: 1024 slots ($n = 1024$, $k = 10$). Timestamps use
`lfence; rdtsc` with self-calibrated overhead subtraction (6.7 ns per
pair).

For cross-core benchmarks, the producer is pinned to core 9 and the
consumer to core 11 (one-core gap to avoid ring-bus contention on
adjacent cores).

## Single-Thread Micro-Benchmark

Table <a href="#tab:micro" data-reference-type="ref"
data-reference="tab:micro">1</a> reports the pure instruction cost with
all data in L1d.

<div id="tab:micro">

| Operation   | p50 (ns) | p99 (ns) |
|:------------|---------:|---------:|
| push        |        3 |       10 |
| pop         |        0 |        1 |
| push+pop RT |       11 |       18 |

Single-thread micro-benchmark (same core, L1d-resident, 152 B payload,
$N = 4096$ after 256 warmup iterations).

</div>

At 3.0 GHz, 11 ns = 33 cycles. Decomposition:

- AVX-512 `vmovdqu64 zmm` (152 B payload): $\sim$<!-- -->8 cycles

- Two `MOV [seq]` stores + two increments: $\sim$<!-- -->10 cycles

- Branch prediction + instruction retirement: $\sim$<!-- -->15 cycles

The `pop` measurement (0–1 ns) falls below the `rdtsc` noise floor
(6.7 ns). The consumer’s `consumed_` counter lives in a register across
loop iterations, and the `cmp+je` check is a single fused micro-op that
costs effectively zero cycles when correctly predicted.

## Cross-Core Ping-Pong

Table <a href="#tab:pp" data-reference-type="ref"
data-reference="tab:pp">2</a> shows bare cross-core latency with
rate-matched producer and consumer (1-deep lockstep, no queue depth
bias).

<div id="tab:pp">

| Core Config                               | p50 (ns) | p99 (ns) |
|:------------------------------------------|---------:|---------:|
| 9$\leftrightarrow$<!-- -->11 (1-core gap) |       62 |      158 |
| 9$\leftrightarrow$<!-- -->10 (adjacent)   |       93 |      186 |

Cross-core ping-pong latency. Producer on core 9, consumer on core 11
(gap) and core 10 (adjacent). $N = 4096$, 256 warmup.

</div>

The 62 ns (p50) latency decomposition (186 cycles at 3 GHz):

1.  Producer writes `cell.seq` to local L1d: $\sim$<!-- -->1 cycle.

2.  Consumer loads `cell.seq`: L1 miss $\to$ L3 hit $\to$ MESI protocol
    migrates cache line from producer L1 to consumer L1:
    $\sim$<!-- -->40–50 ns (120–150 cycles).

3.  Consumer reads 152 B payload (3 cache lines, prefetched alongside
    seq): $\sim$<!-- -->5–10 ns (15–30 cycles).

4.  Consumer writes release `cell.seq = c + n`: subsumed in the
    coherence protocol exchange.

**Key insight**: Approximately 80% of the 62 ns is physical L3 cache
coherence latency. The software protocol overhead (LOAD + CMP + MEMCPY +
STORE + INC) accounts for $\sim$<!-- -->12 ns, consistent with the
single-thread micro-benchmark.

## Application Scenario A: 1 msg / 500ms

Scenario A sends one 152 B message every 500 ms for 600 messages,
representing a sparse long-idle pattern where cell cache lines evict
from L1d during the 500 ms gaps. The consumer uses the prefetch template
variant and throttled `warm()` to re-pin lines before each pop.

<div id="tab:scena">

| Metric | Value (ns) |
|:-------|-----------:|
| p50    |        214 |
| p99    |        873 |

Scenario A: 1 message per 500 ms, 600 messages total. Consumer prefetch
enabled. Target: $<$ 300 ns p50.

</div>

The p50 of 214 ns meets the 300 ns design target. The p99 tail (873 ns)
occurs when L3 coherence and a cold instruction-cache miss coincide—an
event the prefetch throttling cannot eliminate but that occurs with
probability $< 10^{-2}$.

## Scenario C: 600-Message Burst

Scenario C sends 600 messages back-to-back with no gap. Producer and
consumer run concurrently, maintaining queue depth.

<div id="tab:scenc">

| Metric | Value (ns) |
|:-------|-----------:|
| p50    |        194 |
| p99    |        364 |

Scenario C: continuous 600-message burst (no gap). Steady-state
throughput ceiling.

</div>

The p50 of 194 ns means messages wait on average behind $\sim$<!-- -->3
items—producer and consumer rates are near 1:1, and the queue depth
stays $\le 3$ at steady state.

## Scenario F: Batch-8 API

Scenario F evaluates the batch API with batch size 8. Amortized per-item
producer-side cost is measured.

<div id="tab:scenf">

| Percentile | Value (ns/item) |
|:-----------|----------------:|
| p50        |               2 |
| p90        |              12 |
| p99        |              19 |

Scenario F: batch-8 push, amortized per-item producer-side cost.

</div>

One shadow cursor check (instead of 8), 8 `memcpy` operations, and 8
release stores amortize to 2 ns/item median. With symmetric
consumer-side cost and cross-core transport, end-to-end batch latency is
estimated at 20–30 ns per item, approaching the LMAX Disruptor’s
20–40 ns range .

## Performance Layering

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
<td style="text-align: left;">Shared L1d, no coherence</td>
<td style="text-align: right;">20–40 ns</td>
</tr>
</tbody>
</table>
<figcaption>Performance layering from pure instruction cost through
cross-core coherence to SMT sharing.</figcaption>
</figure>

The gap between single-thread (11 ns) and cross-core (62 ns) is
$\sim$<!-- -->51 ns, almost entirely L3 cache coherence physical
latency. Closing this gap requires hardware support: SMT sibling pinning
(shared L1d eliminates coherence protocol) or instructions like
`MOVDIR64B` (Sapphire Rapids+) for hardware-directed writes.

# Related Work

## LMAX Disruptor

The LMAX Disruptor  is the most well-known lock-free ring buffer in
production. It achieves 20–40 ns end-to-end latency through a
multi-producer design using CAS-based claim strategies. Our SPSC
specialization achieves comparable batch latency while eliminating CAS
overhead through single-writer semantics. The Disruptor’s “gating
sequences” are analogous to our shadow cursors but use `volatile`
sequence fields throughout, incurring the double-barrier overhead
discussed in Section <a href="#sec:nonvol" data-reference-type="ref"
data-reference="sec:nonvol">3.2</a>.

## Intel DPDK and Boost.Lockfree

DPDK’s ring buffer  supports SPSC and MP/MC modes with lock-free CAS and
64-byte padding, but does not isolate against L2 spatial prefetcher
interference. Boost.Lockfree’s SPSC queue  uses a similar per-cell
sequence protocol with `volatile` fields. Neither implements shadow
cursors or the batch API.

## Academic Literature

Giacomoni et al.  proposed cache-line batching for producer-consumer
queues. Morrison and Afek  introduced LCRQ, a linked-list concurrent
queue with ring-buffer segments. Herlihy and Shavit  present the formal
treatment of lock-free queues. To our knowledge, the specific
application of shadow cursors with amortized remote-load cost $O(1/n)$
and the $\mathbb{Z}/n\mathbb{Z}$ group formulation are novel
contributions.

# Conclusion and Future Work

We have presented a formally modeled lock-free SPSC ring buffer whose
$\mathbb{Z}/n\mathbb{Z}$ group formulation yields shadow cursor theorems
that eliminate remote cache-line access in the hot path. The C++
implementation combines eight optimizations to achieve 62 ns (p50)
cross-core single-element latency and 2 ns (p50) batch-8 amortized
per-item latency on Cascade Lake-X.

The mathematical model generates the correctness proofs directly
(Theorems <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>,
<a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a>,
<a href="#thm:determinism" data-reference-type="ref"
data-reference="thm:determinism">5</a>) and cleanly separates protocol
(state transitions) from implementation (memory ordering and cache
placement).

Future directions include SMT sibling pinning (estimated 20–30 ns),
sequence field elimination (head/tail difference only, saving 10–15 ns
but requiring remote reads), and hardware-accelerated writes via
`MOVDIR64B` on Sapphire Rapids+.

# Acknowledgments

The author thanks the LMAX team for publishing the Disruptor design,
which inspired the shadow cursor technique, and the Intel compiler team
for the `__atomic` built-in intrinsics.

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
