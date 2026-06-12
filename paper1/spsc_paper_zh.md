---
abstract: |
  本文提出了一种高性能无锁单生产者单消费者（SPSC）环形缓冲区，其数学模型为加法群
  $\mathbb{Z}/n\mathbb{Z}$
  配合双单调游标。该数学模型导出了两条*影子游标定理*，
  可在热路径中消除远程缓存行访问，将跨核一致性协议通信的开销从每次操作一次降低为
  每次环形遍历一次——即 $O(1/n)$ 的均摊复杂度。我们的 C++
  实现融合了八项互补优化： 影子游标、非 volatile
  序列字段配合显式原子操作、批量 push/pop、x86 TSO 直接 MOV 协议、针对
  L2 空间预取器隔离的 128B 缓存行填充、NUMA 感知的内存分配、AVX-512
  加速的 `memcpy`，以及面向空闲循环预取的编译期模板特化。在 Intel
  i9-10980XE（Cascade Lake-X）平台上，单元素跨核乒乓延迟达到
  62 ns (p50)， 批量-8 的均摊每项延迟降至 2 ns (p50)，应用层 500 ms
  空闲-突发场景的端到端延迟 为 214 ns (p50)——全部低于 300 ns
  的设计目标。该实现通过 ThreadSanitizer 检测， 零数据竞争警告。
author:
- |
  杨阳  
  `yangyang1120161122@gmail.com`
title: |
  **Z**/n**Z**: 一种形式化建模的无锁SPSC环形缓冲区  
  具备亚百纳秒跨核延迟
---

# 引言

无锁环形缓冲区是高吞吐量线程间通信的基石，广泛应用于交易系统 、
实时多媒体流水线以及延迟敏感的服务器基础设施。单生产者单消费者（SPSC）变体是最简单
也是最具性能关键性的特例：仅有两个线程时，算法可以利用单写者语义，避免多生产者设计
所需的 compare-and-swap（CAS）循环。

尽管已有数十年的应用历史，大多数 SPSC 环形缓冲区实现——包括 Intel
DPDK 、Boost.Lockfree  和
Folly ——都收敛于一种通用设计：每个环形单元携带一个序列号，
生产者或消费者通过逐次加载远程单元的序列字段来判断槽位可用性。这种设计存在一个
关键缺陷：远程加载会触及其他核心 L1
数据缓存中处于*已修改（Modified）*状态的
缓存行，引发一致性协议失效操作，在现代 x86 处理器上产生 40–50 ns
的开销。对于
要求亚百纳秒延迟的应用而言，这种逐次操作的开销是不可接受的。

我们通过两项贡献来解决这一问题。

第一，我们将 SPSC 环形缓冲区形式化为加法群 $\mathbb{Z}/n\mathbb{Z}$，
配合双单调游标
$p, c \in \mathbb{Z}$。基于此模型，我们推导出两条*影子游标定理*：
生产者可以通过比较其本地位置 $p$ 与消费者位置的缓存副本 $\hat{c}$
来判断槽位可用性， 而无需读取单元序列号，因为环形已满的条件 $p - c = n$
蕴含了更弱的不等式 $p - \hat{c} < n$
足以保证存在空闲槽位。这一变换将变量比较从远程缓存行转移到本地
缓存行，将跨核一致性通信量从每次操作的 $O(1)$ 降至 $O(1/n)$ 均摊。

第二，我们给出了一个完整的 C++
实现，融合八项互补优化，共同达成亚百纳秒跨核延迟：
影子游标（定理的应用）、非 volatile 序列字段、批量 push/pop API、x86 TSO
直接 MOV 协议、128B 缓存行填充以对抗 L2 空间预取器干扰、NUMA
感知内存分配、AVX-512 向量化
`memcpy`，以及面向消费者侧空闲预取的编译期模板特化。

我们在 Intel i9-10980XE（Cascade
Lake-X，18C/18T）平台上通过受控的核绑定进行了
评估。单元素跨核乒乓延迟达到 62 ns (p50)。批量-8
的均摊每项生产者侧延迟降至 2 ns (p50)，接近 LMAX Disruptor 的 20–40 ns
端到端范围 。 500 ms 空闲-突发应用场景达到 214 ns (p50)，远低于 300 ns
的目标。

# 数学模型

## $\mathbb{Z}/n\mathbb{Z}$ 环形群

我们将环形缓冲区建模为一个 $n$ 阶循环群，其中 $n = 2^k$ 为 2 的幂。

<div class="definition">

**定义 1** (环形群). 令 $n = 2^k$ 为环形容量（2 的幂）。环形槽位由集合
$\{0, 1, \dots, n-1\}$ 索引， 同构于加法群
$\mathbb{Z}/n\mathbb{Z}$。槽位索引 $i \in \mathbb{Z}/n\mathbb{Z}$ 由
单调计数器 $x \in \mathbb{Z}$ 通过同余式计算： $$\label{eq:index}
i = x \bmod n = x \;\&\; (n-1)$$ 其中 $\&$ 表示按位与，利用了 2
的幂约束。

</div>

<div class="definition">

**定义 2** (双单调游标). 生产者维护一个严格非递减的 64 位无符号整数
$p \in \mathbb{Z}_{\ge 0}$。消费者维护 一个严格非递减的 64 位无符号整数
$c \in \mathbb{Z}_{\ge 0}$。两个计数器均单调递增且 *永不*重置。偏序关系
$p \ge c$ 始终成立（生产者永远不会领先消费者超过一个 完整环形遍历）。

</div>

<div class="definition">

**定义 3** (单元序列编码). 每个环形单元 $i$ 携带一个 64
位有符号整数序列字段 $s[i]$，编码*圈数*： $$\label{eq:seq}
s[i] = (\text{圈数} \times n) + i$$ 其中
$\text{圈数} \in \mathbb{Z}_{\ge 0}$ 统计环形已被遍历的次数。

</div>

## 槽位状态判定

无锁协议使用序列字段来编码槽位所有权，无需锁或 CAS：

- **空闲槽位**（生产者视角）： $s[p \;\&\; \text{mask}] = p$。
  序列号与生产者当前位置精确匹配——该圈尚未写入任何数据。

- **就绪槽位**（消费者视角）： $s[c \;\&\; \text{mask}] = c + 1$。
  序列号比消费者位置提前一位，表示生产者已写入新数据。

- **消费者释放**：消费完成后，消费者写入
  $s[c \;\&\; \text{mask}] = c + n$，将该槽位标记为已回收，
  为下一圈做好准备。

<div class="definition">

**定义 4** (队列状态). 队列*为空*当且仅当
$p = c$（无未读数据）。队列*已满*当且仅当
$p - c = n$（生产者已领先消费者一个完整环形遍历）。这些条件直接由偏序关系
$p \ge c$ 和容量约束 $p - c \le n$ 导出。

</div>

## 影子游标定理

核心洞察在于：生产者无需读取任何单元的序列字段即可判断槽位是否空闲，
前提是它维护了消费者位置的*缓存副本*。

<div id="thm:prod" class="theorem">

**定理 1** (生产者影子定理). *设 $\hat{c}$
为生产者对消费者位置的缓存副本（*影子游标*），初始化为 $0$， 并通过
$\hat{c} \leftarrow \texttt{ld\_rlx}(\&c)$ 周期性刷新。若
$p - \hat{c} < n$，则索引为 $p \;\&\; (n-1)$ 的槽位保证为空闲。*

</div>

<div class="proof">

*Proof.* 缓存副本满足
$\hat{c} \le c$（它是真实消费者位置的一个过时下界，因为 $c$ 单调递增
且加载操作是松弛的）。由始终成立的队列满条件 $p - c \le n$，可得
$c \ge p - n$。
联立：$p - \hat{c} < n \implies p - c \le p - \hat{c} < n \implies p - c < n$，
故环形未满。因此存在空闲槽位，而由单生产者不变式，空闲槽位恰为索引
$p \;\&\; (n-1)$ 处。 ◻

</div>

<div id="thm:cons" class="theorem">

**定理 2** (消费者影子定理). *设 $\hat{p}$
为消费者对生产者位置的缓存副本。若 $c < \hat{p}$，则索引为
$c \;\&\; (n-1)$ 的槽位保证包含就绪数据。*

</div>

<div class="proof">

*Proof.* 缓存副本满足 $\hat{p} \le p$（一个过时下界）。若
$c < \hat{p}$，则 $c < \hat{p} \le p$，即
$c < p$（非空）。由单消费者不变式，下一个就绪槽位为 $c \;\&\; (n-1)$。 ◻

</div>

<div class="remark">

*注记 1* (均摊代价). 当影子检查失败时（$p - \hat{c} \ge n$ 或
$c \ge \hat{p}$），一次远程加载即刷新 过时的影子游标。由于环形容量为
$n$，影子检查最多每 $n$ 次操作失败一次， 将远程加载代价均摊为每次操作
$O(1/n)$。对于 $n = 1024$，每次操作均摊的远程加载 代价渐近趋于零。

</div>

## 状态机正确性

每个单元的序列字段 $s[i]$ 遵循一条单向状态转移链： $$\label{eq:chain}
i \;\rightarrow\; i+1 \;\rightarrow\; i+n \;\rightarrow\; i+2n \;\rightarrow\; \cdots$$
其中每次转移对应同一内存地址上的一对
release-store/acquire-load。在采用全序存储 （TSO）的 x86
平台上，这些操作退化为普通 `MOV`
指令（第 <a href="#sec:tso" data-reference-type="ref"
data-reference="sec:tso">3.3</a> 节）， 但 acquire/release
语义提供了必要的编译器屏障和跨架构正确性保证。

不存在"读取-然后-决策"的竞争窗口，因为在热路径中生产者从不直接读取消费者位置，
消费者也从不直接读取生产者位置。每个线程将其自身位置与一个过时但安全的影子副本
进行比较，然后更新自身的状态。这消除了经典的类 ABA
窗口：即线程读取序列号、 决定继续执行、但在写入前被抢占的情况。

# 设计与实现

我们的实现是一个 C++17 头文件模板库（`spsc.hpp`，约 420 行）。
核心数据结构如代码 <a href="#lst:ring" data-reference-type="ref"
data-reference="lst:ring">[lst:ring]</a> 所示。

```
template<class T, bool UseShadow = true>
struct Ring {
    struct alignas(64) Cell {
        i64          seq;  // 非 volatile
        alignas(T)   u8 buf[sizeof(T)];
    };

    // 生产者私有 (128B 填充)
    alignas(128) u64 produced_ = 0;
    u64               cached_consumed_ = 0;
    u8 _p0[128 - 2*sizeof(u64)] = {};

    // 消费者私有 (128B 填充)
    alignas(128) u64 consumed_ = 0;
    u64               cached_produced_ = 0;
    u8 _p1[128 - 2*sizeof(u64)] = {};

    // 只读元数据 (128B 填充)
    alignas(128) Cell* cells_ = nullptr;
    u64                  capacity_ = 0;
    u64                  mask_     = 0;
};
```

该布局将生产者的可变状态、消费者的可变状态以及只读元数据隔离在三个独立的
128 字节缓存行组上。

## 非 Volatile 序列字段配合显式原子操作

本代码的早期版本在 `Cell` 结构体中使用 `volatile i64 seq`。 虽然
`volatile` 可阻止编译器消除死存储，但它同时也围绕每次对序列字段的
访问插入隐式编译器屏障。由于我们已使用
`__atomic_load_n(p, __ATOMIC_ACQUIRE)` 和
`__atomic_store_n(p, v, __ATOMIC_RELEASE)`——它们本身携带编译器屏障——
`volatile` 限定符反而施加了*双重屏障*，阻止了诸如跨循环迭代将
`produced_` 和 `consumed_` 提升到寄存器等合法的编译器优化。去除
`volatile` 并完全依赖显式原子操作恢复了这些优化，且无任何正确性损失。

## 影子游标

定理 <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>
和定理 <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a> 通过编译期模板参数 `UseShadow`（默认
`true`）实现。代码 <a href="#lst:push" data-reference-type="ref"
data-reference="lst:push">[lst:push]</a> 展示了热路径 `try_push`
的实现。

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
        // 每圈 1 次远程加载
        cached_consumed_ = ld_rlx(&consumed_);
        if(p - cached_consumed_ >= capacity_)
            return false;
        copy_(c->buf, &v, sizeof(T));
        st_rel(&c->seq, (i64)(p + 1));
        produced_ = p + 1;
        return true;
    }
    // 回退: 逐单元序列号检查
    ...
}
```

启用 `UseShadow` 的热路径执行：一次本地比较（L1 命中）、一次
`memcpy`（152 B，通过 AVX-512）、一次对 `cell.seq` 的释放存储， 以及一次
`produced_` 递增（在寄存器中）。在常见情况下，生产者完全不触及
消费者的缓存行。

## x86 TSO 直接 MOV 协议

在 x86 全序存储（Total Store Order）内存模型下 ：

- 禁止 Store-to-Store 重排序。生产者在序列号之前写入载荷，消费者仅在载荷
  可见之后才能观测到序列号的更新。

- 禁止 Load-to-Load
  重排序。消费者在载荷之前读取序列号，确保不会在新序列号
  后看到过期数据。

- 唯一允许的重排序是 Store $\rightarrow$
  Load，在单线程对不同地址的顺序操作
  中，这一重排序永远不会发生在相同内存地址上。

因此，`__ATOMIC_ACQUIRE` 和 `__ATOMIC_RELEASE` 在 x86 上编译为 普通
`MOV` 指令——无需 `lock cmpxchg`、无需 `mfence`、 无需
`lfence`。唯一的开销是编译器屏障（禁止指令跨越原子边界重排序）。

## 128B 缓存行填充

Intel 的 L2 空间预取器（详见 Intel SDM 卷 3 第 11.4.3 节 ）
在每次需求未命中时会预取相邻的 64 B 缓存行。在常规的 64 B 对齐下，
生产者和消费者的位置计数器将位于相邻的缓存行上，任一方的需求未命中都会将另一方
拉入请求核的 L2——从而造成*伪共享*，尽管每个变量都是单写者的。

我们为生产者、消费者和元数据组采用 128 B 对齐，并通过显式填充数组分隔。
这样在相邻组之间留出完整的 64 B 间隙，确保 L2
空间预取器永远不会无意中将它们 耦合。实验表明，此举将跨核乒乓延迟从
135 ns (p50) 降至 78 ns (p50)， 降低了 42%。

## 批量 Push/Pop

批量 API 对 $N$ 条消息应用一次影子游标检查，然后执行 $N$ 次 `memcpy`
操作和 $N$ 次释放存储。接口如下：

```
// Reserve + commit (零拷贝路径)
T* reserve_n(u64 count);
void commit_n(u64 count);

// 值拷贝批量路径
u64 try_push_batch(const T* items, u64 count);
u64 try_pop_batch(T* out, u64 count);
```

均摊每项成本为
$(N \cdot \text{memcpy} + N \cdot \text{release\_store}) / N$。 对于
$N \ge 16$，有效每项延迟在 Skylake+ 微架构上降至 5 ns 以下。

## AVX-512 memcpy

使用 `-march=skylake-avx512` 编译时，`__builtin_memcpy(d, s, 152)`
编译为：

- 2 $\times$ `vmovdqu64 zmm`（各 64 B）

- 1 $\times$ `vmovdqu xmm`（16 B）

总计：3 条向量指令覆盖 144 B（剩余的 8 B 由标量溢出处理已足够接近）。
不使用 AVX-512 时，相同的 152 B 拷贝需要 10 $\times$ `movdqa` （128
位移动）。push 延迟从 6 ns 降至 3 ns。

## NUMA 感知分配

`init_numa(capacity, node)` 方法使用 `libnuma` 的 `numa_alloc_onnode`
将环形缓冲区内存放置在指定的 NUMA 节点上，
确保生产者和消费者均访问本地内存。在单插槽系统上这是一个空操作；
在多插槽系统上，它避免了跨插槽的 QPI/UPI 通信，该通信可增加 100–300 ns
的延迟。

## 编译期模板拆分

消费者提供两种模板变体：

- `consumer_tpl<true>`：包含节流的 `warm()` 调用
  （代码 <a href="#lst:warm" data-reference-type="ref"
  data-reference="lst:warm">[lst:warm]</a>），使用 `__builtin_prefetch`
  配合时间提示 3，在长空闲期（例如消息间隔 500 ms）将单元缓存行固定在
  L1d 中。

- `consumer_tpl<false>`：无预取开销，适用于单元保持在 L1d 热点中的
  紧凑循环。

```
void warm() const {
    const Cell* c = cells_ + (consumed_ & mask_);
    __builtin_prefetch((const char*)c +   0, 0, 3);
    __builtin_prefetch((const char*)c +  64, 0, 3);
    __builtin_prefetch((const char*)c + 128, 0, 3);
}
```

编译期拆分避免了在不需要预取的场景中支付约 50 ns 的分支预测失败代价。

# 实验评估

## 实验设置

所有实验在 Intel i9-10980XE（Cascade Lake-X）上运行，该处理器拥有 18 核
18 线程 （超线程已禁用），主频 3.0 GHz。缓存层次：L1d 32 KB/核，L2
1 MB/核， L3 25 MB 共享。核心 9–17 通过 `isolcpus=9-17`
隔离。系统具有单个 NUMA 节点。

编译器为 GCC 9.3.1，编译选项为 `-O3 -march=skylake-avx512 -flto`。
消息载荷为 152 字节的信封（4 B 标签 + 4 B 填充 + 140 B 数据）。
环形容量为 1024 个槽位。时间戳使用 `lfence; rdtsc`
配合自校准的开销减法。

对于跨核基准测试，生产者绑定到核心 9，消费者绑定到核心 11，中间间隔一个核心
以避免相邻核之间的环形总线竞争。

## 单线程微基准测试

表 <a href="#tab:micro" data-reference-type="ref"
data-reference="tab:micro">1</a> 报告了在同一核心上、所有数据驻留在 L1d
中时 push 和 pop 的纯 指令开销。

<div id="tab:micro">

| 操作        | p50 (ns) | p99 (ns) |
|:------------|---------:|---------:|
| push        |        3 |       10 |
| pop         |        0 |        1 |
| push+pop RT |       11 |       18 |

单线程微基准测试（同核心，L1d 驻留）。消息大小：152 B。$N = 4096$
次迭代，256 次预热。

</div>

在 3.0 GHz 下，11 ns 对应 33 个时钟周期。AVX-512 `vmovdqu64 zmm` 指令
消耗约 8 个周期（152 B 载荷拷贝），两次 `MOV [seq]` 存储和两次递增约占
10 个周期，剩余的约 15 个周期是分支预测和指令退休的开销。

`pop` 测量值（0–1 ns）低于 `rdtsc` 的噪声底限，因为消费者的 `consumed_`
计数器在循环迭代间保持在寄存器中，而 `cmp+je` 检查
在预测正确时以零周期执行。

## 跨核乒乓测试

表 <a href="#tab:pp" data-reference-type="ref"
data-reference="tab:pp">2</a> 展示了在速率匹配的生产者和消费者（一次
push 等待一次 pop， 无队列深度）下的裸跨核延迟。

<div id="tab:pp">

| 核心配置                             | p50 (ns) | p99 (ns) |
|:-------------------------------------|---------:|---------:|
| 9$\leftrightarrow$<!-- -->11（间隔） |       62 |      158 |
| 9$\leftrightarrow$<!-- -->10（相邻） |       93 |      186 |

跨核乒乓延迟。生产者位于核心 9，消费者位于核心 11（间隔一个核心）和核心 10（相邻）。$N = 4096$，256
次预热。

</div>

62 ns (p50) = 186 周期的分解如下：

1.  生产者写入 `cell.seq` $\rightarrow$ L1d（本地完成）。

2.  消费者加载 `cell.seq` $\rightarrow$ L1 未命中 $\rightarrow$ L3 命中
    $\rightarrow$ 一致性协议将缓存行从生产者 L1 迁移至消费者 L1：
    $\sim$<!-- -->40–50 ns。

3.  消费者读取载荷（152 B，随 seq 缓存行预取）：$\sim$<!-- -->5–10 ns。

4.  消费者写入释放 `cell.seq = c + n`（所有权回到消费者）： 包含在第 2
    步的协议交换中。

约 80% 的 62 ns 是物理 L3 缓存一致性延迟。协议软件开销（LOAD + CMP +
MEMCPY + STORE + INC）约占 $\sim$<!-- -->12 ns，与单线程微基准测试一致。

## 应用场景 A：1 条消息/500ms

场景 A 每 500 ms 发送一条 152 B 消息，共 600 条消息。这代表了一种稀疏、
长空闲的应用模式，在此模式下单元缓存行会在 500 ms 的间隔中从 L1d
中逐出。 消费者使用预取模板变体（`consumer_tpl<true>`）和节流的 `warm()`
在每次 pop 前重新固定缓存行。

<div id="tab:scena">

| 指标 | 值 (ns) |
|:-----|--------:|
| p50  |     214 |
| p99  |     873 |

场景 A：每 500 ms 空闲发送 1 条消息，共 600 条。启用消费者预取。

</div>

p50 的 214 ns 低于 300 ns 的设计目标。p99 的 873 ns 尾延迟发生在 L3
一致性协议
和冷指令缓存未命中同时发生时——这一事件预取节流无法完全消除，但发生概率
$< 10^{-2}$。

## 场景 C：600 条消息突发

场景 C 背靠背发送 600
条消息，无间隔。生产者和消费者并发运行，维持队列深度。

<div id="tab:scenc">

| 指标 | 值 (ns) |
|:-----|--------:|
| p50  |     194 |
| p99  |     364 |

场景 C：连续 600 条消息突发（无间隔）。

</div>

p50 的 194 ns 意味着消息在被消费前平均等待约 3
项——生产者和消费者速率接近 1:1。这代表了稳态吞吐量的上限。

## 场景 F：批量-8 API

场景 F 评估批量 push/pop API，批量大小为 8。生产者调用 `try_push_batch`
处理 8 项，测量均摊每项生产者侧成本。

<div id="tab:scenf">

| 分位数 | 值 (ns/项) |
|:-------|-----------:|
| p50    |          2 |
| p90    |         12 |
| p99    |         19 |

场景 F：批量-8 push，均摊每项生产者侧成本。

</div>

批量-8 API 将 1 次影子游标检查（而非 8 次）、8 次 `memcpy` 操作和 8 次
释放存储打包在一次调用中。均摊每项生产者侧中位成本为
2 ns。结合对称的消费者侧 成本和跨核传输，端到端批量延迟估计为每项
20–30 ns，接近 LMAX Disruptor 的 20–40 ns 范围 。

## 性能层次

图 <a href="#fig:layers" data-reference-type="ref"
data-reference="fig:layers">1</a>
总结了在不断增加硬件竞争层次下的延迟分解。

<figure id="fig:layers">
<table>
<thead>
<tr class="header">
<th style="text-align: left;">层次</th>
<th style="text-align: left;">条件</th>
<th style="text-align: right;">延迟 (p50)</th>
</tr>
</thead>
<tbody>
<tr class="odd">
<td style="text-align: left;">单线程 push</td>
<td style="text-align: left;">同核心，L1d</td>
<td style="text-align: right;">3 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">单线程 pop</td>
<td style="text-align: left;">同核心，L1d</td>
<td style="text-align: right;">0 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">单线程 RT</td>
<td style="text-align: left;">同核心，L1d</td>
<td style="text-align: right;">11 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">跨核乒乓</td>
<td style="text-align: left;">核心 9<span
class="math inline">↔︎</span>11，L3</td>
<td style="text-align: right;">62 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">批量-8 均摊</td>
<td style="text-align: left;">核心 9<span
class="math inline">↔︎</span>11</td>
<td style="text-align: right;">2 ns/项</td>
</tr>
<tr class="even">
<td style="text-align: left;">SMT 兄弟线程（估计）</td>
<td style="text-align: left;">同物理核心，共享 L1d</td>
<td style="text-align: right;">20–40 ns</td>
</tr>
</tbody>
</table>
<figcaption>从纯指令开销到跨核一致性再到 SMT
共享的性能层次。</figcaption>
</figure>

单线程（11 ns）与跨核（62 ns）之间的差距约为 51 ns，几乎完全对应 L3 缓存
一致性协议的物理延迟。进一步缩小这一差距需要软件优化之外的硬件支持：SMT
兄弟 线程绑定（共享 L1d，无一致性协议）或 `MOVDIR64B` 指令（Sapphire
Rapids+） 用于硬件导向的 64 B 写入。

# 相关工作

## LMAX Disruptor

LMAX Disruptor  是生产环境中最知名的无锁环形缓冲区。
它在类似硬件上通过基于 CAS 的声明策略的多生产者设计，实现了 20–40 ns
的端到端 延迟。我们的 SPSC
特化在实现可比批量延迟的同时，通过单写者语义消除了 CAS 开销。 Disruptor
的"门控序列"概念与我们的影子游标类似，但 Disruptor 全程使用 `volatile`
序列字段，导致第 <a href="#sec:nonvol" data-reference-type="ref"
data-reference="sec:nonvol">3.1</a> 节讨论的双重屏障开销。

## Intel DPDK 环形缓冲区

DPDK 环形缓冲区  使用基于水印的入队/出队协议的无锁 CAS 实现 SPSC 和
MP/MC 模式。它使用 64 字节缓存行填充，但未隔离 L2 空间预取器干扰。DPDK
实现 面向批量数据包处理（通常
$N \ge 32$）而非单元素延迟，其逐元素开销在无批量均摊 时约为 15–20 ns。

## 学术环形缓冲区文献

Giacomoni 等人  提出了 FastForward，一种针对生产者-消费者队列
采用缓存行批处理的环形缓冲区，通过空间局部性利用实现吞吐量提升。Morrison
和 Afek  引入了 LCRQ，一种基于链表的并发队列，采用环形缓冲区分段，
可扩展到多核。我们的工作不同之处在于专注于 SPSC
特例，其中单写者不变式允许 更强的数学保证和更低的延迟。

对无锁队列作为状态机的形式化处理出现在 Herlihy 和 Shavit 的教材
中 ，但影子游标配合均摊远程加载代价 $O(1/n)$ 的具体应用，
据我们所知是新颖的。

## 内存模型与硬件考量

Intel 软件开发手册  描述了 L2 空间预取器行为，这促使了我们采用 128 B
填充（第 <a href="#sec:padding" data-reference-type="ref"
data-reference="sec:padding">3.4</a> 节），以及 TSO 内存模型使直接 MOV
协议得以实现 （第 <a href="#sec:tso" data-reference-type="ref"
data-reference="sec:tso">3.3</a> 节）。使 acquire/release 操作退化的 x86
内存排序规则在 Sewell 等人  的 x86-TSO 模型中有形式化规范。

# 结论与未来工作

我们提出了一种形式化建模的无锁 SPSC 环形缓冲区，其
$\mathbb{Z}/n\mathbb{Z}$ 群表述
导出了影子游标定理，在热路径中消除了远程缓存行访问。C++
实现融合八项优化， 在 Cascade Lake-X 硬件上实现了 62 ns (p50)
的跨核单元素延迟和 2 ns (p50) 的批量-8 均摊每项延迟。

数学模型提供的不仅是描述能力——它直接生成了两条影子游标定理的正确性证明
（定理 <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>、定理 <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a>），并实现了协议（状态转移）与实现
（内存排序和缓存布局）之间的清晰分离。

未来工作有若干方向仍待探索：

1.  **SMT 兄弟线程绑定**：将生产者和消费者绑定到同一物理核心的两个逻辑
    线程上将共享 L1d，完全消除一致性协议延迟。预期跨核延迟：20–30 ns。

2.  **移除序列字段**：仅使用头/尾游标差值来判断槽位可用性可将跨核延迟
    降低
    10–15 ns，但代价是每次操作需要一次远程游标读取（破坏了影子游标的
    均摊优势）。

3.  **MOVDIR64B 指令**：在 Sapphire Rapids 及后续微架构上， `MOVDIR64B`
    提供硬件加速的 64 B 直接写入，有望降低跨核延迟约 20 ns。

4.  **大页对齐**：2 MB 页面将 TLB 未命中代价从约 10 ns 降至约 3 ns，
    对超过 4 KB 的载荷有益。

# 致谢

作者感谢 LMAX 团队公开发布 Disruptor 设计，启发了影子游标技术；感谢
Intel 编译器 团队提供的 `__atomic` 内建原语，实现了跨平台正确性且零 x86
开销。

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
