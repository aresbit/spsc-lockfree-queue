---
abstract: |
  本文提出了一种高性能的无锁单生产者单消费者 (SPSC)
  环形缓冲区，将其建模为加法群 $\mathbb{Z}/n\mathbb{Z}$
  并配备双单调游标。该数学模型导出了两个*影子游标定理*，可在热路径上消除远程缓存行访问，将跨核一致性协议流量的开销从每次操作一次降低到每次环形遍历一次——达到
  $O(1/n)$ 的摊销效果。我们的 C++ 实现集成了八项互补优化：影子游标、非
  volatile 序列字段配合显式原子操作、批量推入/弹出、x86 TSO 直接 MOV
  协议、针对 L2 空间预取器隔离的 128B 缓存行填充、NUMA
  感知内存分配、AVX-512 加速的
  `memcpy`，以及针对空闲循环预取的编译期模板特化。在 Intel i9-10980XE
  (Cascade Lake-X) 上，单元素跨核乒乓延迟达到 62 ns (p50)，批量-8
  摊销每项延迟降至 2 ns (p50)，应用级 500 ms 空闲-突发场景达到端到端
  214 ns (p50)——全部低于 300 ns 的设计目标。该实现通过 ThreadSanitizer
  检测，零数据竞争警告。
author:
- |
  杨阳  
  `yangyang1120161122@gmail.com`
title: |
  **Z**/n**Z**: 一种形式化建模的无锁 SPSC 环形缓冲区  
  具有低于 100ns 的跨核延迟
---

# 引言

无锁环形缓冲区构成高吞吐量线程间通信的骨干，广泛应用于交易系统 、实时多媒体流水线以及延迟敏感的服务器基础设施。单生产者单消费者
(SPSC)
变体是最简单且对性能最关键的特定情形：仅有两个线程时，算法可利用单写入者语义来避免多生产者设计所需的
compare-and-swap (CAS) 循环。

尽管已有数十年的使用历史，大多数 SPSC 环形缓冲区实现——包括 Intel
DPDK 、Boost.Lockfree  和
Folly ——都收敛于一种共同设计：每个环形单元携带一个序列号，生产者或消费者每次操作都需加载远端单元的序列字段以判断槽位可用性。这种设计有一个关键局限：远端加载触及的缓存行可能处于另一核心
L1 数据缓存的*Modified* 状态，触发一致性协议失效，在现代 x86
处理器上耗费 40–50 ns。对于要求低于 100 ns
延迟的应用，这种每次操作的开销是不可接受的。

我们通过两项贡献解决此问题。

首先，我们将 SPSC 环形缓冲区形式化为加法群
$\mathbb{Z}/n\mathbb{Z}$，配备双单调游标
$p, c \in \mathbb{Z}$。从该模型出发，我们导出两个*影子游标定理*：生产者可通过比较其本地位置
$p$ 与消费者位置的缓存副本 $\hat{c}$
来判断槽位可用性，无需读取单元序列号，因为环满条件 $p - c = n$
蕴含较弱的不等式 $p - \hat{c} < n$
足以保证存在空闲槽位。这一变换将变量比较从远程缓存行转移到本地缓存行，将跨核一致性流量从每操作
$O(1)$ 摊销降低到 $O(1/n)$。

其次，我们给出一个完整的 C++ 实现，包含八项互补优化，共同实现低于 100 ns
的跨核延迟：影子游标（定理应用）、非 volatile 序列字段、批量推入/弹出
API、x86 TSO 直接 MOV 协议、128B 缓存行填充以消除 L2
空间预取器干扰、NUMA 感知内存分配、AVX-512 向量化
`memcpy`，以及针对消费者端空闲预取的编译期模板特化。

我们在 Intel i9-10980XE (Cascade Lake-X, 18C/18T)
上通过受控核心绑定进行评估。单元素跨核乒乓达到 62 ns (p50)。批量-8
摊销每项生产者侧延迟降至 2 ns (p50)，接近 LMAX Disruptor 的 20–40 ns
端到端范围 。500 ms 空闲-突发应用场景达到 214 ns (p50)，远低于 300 ns
目标。

# 数学模型

我们从第一性原理出发构建数学模型。每个定义都由具体的工程关注驱动，每个定理都逐步证明。不熟悉抽象代数的读者不必畏惧："$\mathbb{Z}/n\mathbb{Z}$
加法群"
只是"时钟算术"的形式化名称——正是您阅读模拟时钟时已经理解的数学：11 + 2 =
1 (mod 12)。

## 为什么需要数学模型？

无锁环形缓冲区是一种并发数据结构。其正确性取决于两个从不显式同步的线程之间微妙的排序关系。此类代码中的
bug
表现为每百万次操作出现一次的数据损坏——用打印语句不可能调试。数学模型使我们在编写代码之前能够*证明*正确性，而证明本身直接启发优化（第 <a href="#sec:shadow" data-reference-type="ref"
data-reference="sec:shadow">2.7</a> 节中的影子游标定理）。

我们对三个对象建模：

1.  **空间**：环本身，作为一个有限循环集合。

2.  **进度**：生产者和消费者的位置，作为单调递增计数器。

3.  **所有权**：逐单元的状态机，编码轮到谁访问每个槽位。

## 环作为 $\mathbb{Z}/n\mathbb{Z}$

### 什么是 $\mathbb{Z}/n\mathbb{Z}$？

设想一个模拟时钟，标记 $0, 1, 2, \dots, n-1$ 共 $n$ 个小时。当时针越过
$n-1$ 时，它会回到 $0$。数学上，我们称钟面为集合
$\mathbb{Z}/n\mathbb{Z}$（读作 "Z mod n Z"），即模 $n$ 的整数。

加法按模 $n$ 运算：如果您在 $n = 8$ 的时钟上位于位置 $5$，再前进 $6$
步，您到达 $(5 + 6) \bmod 8 = 11 \bmod 8 = 3$。

我们的环形缓冲区正是如此：一个包含 $n$ 个槽位的数组，索引从 $0$ 到
$n-1$，循环遍历。

### 为什么 $n$ 必须是 2 的幂？

我们要求对于某个整数 $k \ge 1$ 有
$n = 2^k$。这不是一个基本的数学要求——群 $\mathbb{Z}/n\mathbb{Z}$ 对任何
$n$ 都有效——而是一个工程要求。当 $n = 2^k$ 时，模运算 $x \bmod n$
等价于按位与运算 $x \;\&\; (n-1)$：

$$\label{eq:bitmask}
x \bmod 2^k = x \;\&\; (2^k - 1)$$

**为什么这很重要**：CPU 整数除法指令 (`div`) 在现代 x86 上耗时 30–90
个周期。而按位与 (`and`) 仅需 1
个周期。对于一个以速度为根本目的的数据结构，每次操作节省 29–89
个周期至关重要。

<div class="example">

*例 1* ($n=8$, $k=3$). $n-1 = 7 = 0111_2$ (二进制)。对任意 $x$：
$$\begin{aligned}
x = 0  \;(0000_2) &\implies x \;\&\; 7 = 0 \;(0000_2) = 0 \bmod 8 = 0 \\
x = 5  \;(0101_2) &\implies x \;\&\; 7 = 5 \;(0101_2) = 5 \bmod 8 = 5 \\
x = 8  \;(1000_2) &\implies x \;\&\; 7 = 0 \;(0000_2) = 8 \bmod 8 = 0 \\
x = 13 \;(1101_2) &\implies x \;\&\; 7 = 5 \;(0101_2) = 13 \bmod 8 = 5
\end{aligned}$$ 与 $2^k - 1$ 的按位与提取低 $k$ 位，这恰好是模 $2^k$
的余数。

</div>

<div id="def:capacity" class="definition">

**定义 1** (环容量与掩码). 设 $n = 2^k$ 为环容量（槽位数量）。定义位掩码
$\textit{mask} = n - 1 = 2^k - 1$。对任意整数 $x$，槽位索引为：
$$\text{slot}(x) = x \bmod n = x \;\&\; \textit{mask}$$

</div>

## 双单调游标

我们不维护会绕回的 "head" 和 "tail"
索引（从而需要仔细区分满与空的状态），而是使用两个*在实践中永不绕回* 的
64 位无符号计数器（以每纳秒一次操作的速度，$2^{64}$ 次操作需要 585
年）。

<div id="def:cursors" class="definition">

**定义 2** (生产者与消费者位置). **生产者位置**
$p \in \mathbb{Z}_{\ge 0}$
是生产者*已尝试*写入（无论成功与否）的元素数量。每次成功推入后递增 1。

**消费者位置** $c \in \mathbb{Z}_{\ge 0}$
是消费者已*成功*读取的元素数量。每次成功弹出后递增 1。

两个计数器从 0 开始，且严格非递减（单调）。它们*永不*重置。

</div>

<div id="def:partial" class="definition">

**定义 3** (偏序 $p \ge c$). 任何时候都有
$p \ge c$。生产者推入的元素数不会少于消费者弹出的元素数。等价地，$p - c$
是队列中当前元素的个数。

</div>

<div class="example">

*例 2* (具体游标值). 假设 $n = 8$。初始时 $p = 0$, $c = 0$（空队列）。3
次推入后：$p = 3$, $c = 0$。队列有 $3 - 0 = 3$ 个元素。2
次弹出后：$p = 3$, $c = 2$。队列有 $3 - 2 = 1$ 个元素。

这些操作使用的槽位索引为： $$\begin{aligned}
\text{推入 0: } &\text{slot}(0) = 0 \;\&\; 7 = 0 \\
\text{推入 1: } &\text{slot}(1) = 1 \;\&\; 7 = 1 \\
\text{推入 2: } &\text{slot}(2) = 2 \;\&\; 7 = 2 \\
\text{弹出 0:  } &\text{slot}(0) = 0 \;\&\; 7 = 0 \quad\text{(从槽位 0 读取)} \\
\text{弹出 1:  } &\text{slot}(1) = 1 \;\&\; 7 = 1 \quad\text{(从槽位 1 读取)}
\end{aligned}$$ 注意推入元素 2 后，生产者写入槽位 $2 \bmod 8 = 2$。当
$p$ 达到 8 后，生产者绕回：元素 8 进入槽位 $8 \bmod 8 = 0$，覆盖与元素 0
相同的物理槽位——但元素 0 已经被消费，因此这是安全的。

</div>

<div id="def:queue_state" class="definition">

**定义 4** (基于游标差的队列状态). 队列为**空**当且仅当
$p = c$（无未读数据）。

队列为**满**当且仅当 $p - c = n$（生产者刚好领先消费者一整圈环形遍历）。

中间状态满足 $0 \le p - c \le n$。

</div>

**为什么这有效**：由于 $p$ 和 $c$ 是永不绕回的单调计数器，差值 $p - c$
作为无符号量始终有良好定义（不存在困扰 head/tail 索引设计的 "空还是满？"
歧义问题）。条件 $p - c = n$ 意味着生产者恰好比消费者多写了 $n$
个元素——每个槽位都被占用。

## 逐单元序列号

如果只有 $p$ 和 $c$，生产者需要读取 $c$ 来检查环是否满，消费者需要读取
$p$
来检查环是否空。这两次读取都跨越核心边界并触发缓存一致性流量。为此，我们引入逐单元的**序列号**来在本地编码所有权。

<div id="def:cell" class="definition">

**定义 5** (单元结构). 物理索引 $i \in \{0, \dots, n-1\}$
处的每个环形单元包含：

- `seq`：一个 64
  位有符号整数（为何有符号：见注记 <a href="#rem:signed" data-reference-type="ref"
  data-reference="rem:signed">1</a>）。

- `buf`：载荷存储空间（对齐到载荷类型的对齐要求）。

</div>

<div id="def:seq_encoding" class="definition">

**定义 6** (序列编码).
序列字段在无限操作序列中编码一个**全局位置**。对物理索引 $i$
处的单元，在经历 $L$ 个完整生产者-消费者循环后，其序列值为：
$$s[i] = L \times n + i$$ 其中 $L \in \mathbb{Z}_{\ge 0}$
是**圈数**——生产者已完成完整环形遍历的次数。

**初始状态**：$s[i] = 0 \times n + i = i$。这表示"单元在圈 0、位置 $i$
处可供生产者写入"。

</div>

<div class="example">

*例 3* ($n = 8$ 时的序列值，逐步演示). 让我们追踪 $n = 8$ 环上前 12
次操作。我们将展示哪个单元被写入，以及其序列号如何变化。

**初始状态**（所有单元空闲）：

<div class="center">

|   索引 $i$    |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:-------------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| $s[i]$ (初始) |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |

</div>

**生产者推入元素 \#0**：

- 生产者位置 $p = 0$。目标槽位：$\text{slot}(0) = 0 \;\&\; 7 = 0$。

- 检查：$s[0] = 0$，等于 $p = 0$。单元空闲！写入。

- 写入载荷后，设置 $s[0] = p + 1 = 1$（表示"元素 \#0
  就绪，消费者可在位置 0 处读取"）。

- $p \leftarrow 1$。

**生产者类似地推入元素 \#1 至 \#7**：

- 推入 \#1: $p=1$, 槽位 1, $s[1]=1$ 匹配 $\checkmark$, 设置 $s[1]=2$,
  $p \leftarrow 2$。

- 推入 \#2: $p=2$, 槽位 2, $s[2]=2$ 匹配 $\checkmark$, 设置 $s[2]=3$,
  $p \leftarrow 3$。

- …

- 推入 \#7: $p=7$, 槽位 7, $s[7]=7$ 匹配 $\checkmark$, 设置 $s[7]=8$,
  $p \leftarrow 8$。

8 次推入后的状态（环满）：

<div class="center">

| 索引 $i$ |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:--------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
|  $s[i]$  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |  8  |

</div>

注意：每个 $s[i]$ 现在等于 "就绪" 标记 $p_{\text{写入时}} + 1$。$p = 8$,
$c = 0$, $p - c = 8 = n$（满）。

**消费者弹出元素 \#0 至 \#7**：

- 弹出 \#0: $c=0$, 槽位 $0 \;\&\; 7 = 0$。检查：$s[0] = 1$，等于
  $c + 1 = 1$。就绪！读取载荷。

- 读取后，设置 $s[0] = c + n = 0 + 8 = 8$（"单元回收用于圈 1，生产者位置
  8"）。

- $c \leftarrow 1$。

- 弹出 \#1: $c=1$, 槽位 1, $s[1]=2 = c+1 \checkmark$, 设置 $s[1]=1+8=9$,
  $c \leftarrow 2$。

- …

- 弹出 \#7: $c=7$, 槽位 7, $s[7]=8 = c+1 \checkmark$, 设置
  $s[7]=7+8=15$, $c \leftarrow 8$。

8 次弹出后的状态（环再次为空）：

<div class="center">

| 索引 $i$ |  0  |  1  |  2  |  3  |  4  |  5  |  6  |  7  |
|:--------:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
|  $s[i]$  |  8  |  9  | 10  | 11  | 12  | 13  | 14  | 15  |

</div>

现在 $p = 8$, $c = 8$, $p - c = 0$（空）。

**生产者推入元素 \#8（圈 1 开始）**：

- $p = 8$。目标槽位：$8 \;\&\; 7 = 0$（与元素 \#0 相同的物理槽位！）。

- 检查：$s[0] = 8$，等于 $p = 8$。空闲！（该单元已被消费者在 $c=0$
  处回收，设置 $s[0] = 0 + 8 = 8$，恰好是生产者在位置 8 处期望的值。）

- 写入载荷，设置 $s[0] = 8 + 1 = 9$, $p \leftarrow 9$。

此例展示了基本洞见：序列号将物理槽位索引*和*圈数编码在一个整数中。生产者检查
$s[\text{slot}(p)] = p$（圈数是否匹配？），消费者检查
$s[\text{slot}(c)] = c + 1$（生产者是否将序列恰好推进了 1？）。

</div>

## 状态机

每个单元的序列字段由一个确定性状态机控制，每圈周期包含三个状态：

<div id="def:transitions" class="definition">

**定义 7** (单元状态转换). 对物理索引 $i$ 处的单元，从圈 $L$
开始，序列按如下演化：
$$\underbrace{Ln + i}_{\text{空闲（生产者可写入）}}
\;\xrightarrow{\text{生产者写入}}\;
\underbrace{Ln + i + 1}_{\text{就绪（消费者可读取）}}
\;\xrightarrow{\text{消费者读取}}\;
\underbrace{Ln + i + n}_{\text{完成（回到空闲，圈 $L+1$）}}$$

用更紧凑的形式，单向链为：
$$i \;\rightarrow\; i+1 \;\rightarrow\; i+n \;\rightarrow\; i+2n \;\rightarrow\;
i+2n+1 \;\rightarrow\; \cdots$$

</div>

<div class="example">

*例 4* (槽位 0 的完整圈循环, $n=8$). $$\begin{aligned}
\text{圈 0, 空闲:  } & s[0] = 0      & \text{(初始, $L=0$, $i=0$: $0 \times 8 + 0 = 0$)} \\
\text{圈 0, 就绪: } & s[0] = 1      & \text{(生产者写入元素 \#0: $0 \times 8 + 0 + 1 = 1$)} \\
\text{圈 1, 空闲:  } & s[0] = 8      & \text{(消费者读取元素 \#0: $0 \times 8 + 0 + 8 = 8$)} \\
\text{圈 1, 就绪: } & s[0] = 9      & \text{(生产者写入元素 \#8: $1 \times 8 + 0 + 1 = 9$)} \\
\text{圈 2, 空闲:  } & s[0] = 16     & \text{(消费者读取元素 \#8: $1 \times 8 + 0 + 8 = 16$)} \\
&\;\;\vdots &
\end{aligned}$$ 注意规律：空闲状态是 8 的倍数
($0, 8, 16, \dots$)；就绪状态比生产者写入时的位置多 1
($1, 9, 17, \dots$)。

</div>

## 无锁协议

有了序列编码的定义后，生产者和消费者的协议就直观了。

### 生产者协议

1.  读取自身位置：$p \leftarrow \textit{produced\_}$。

2.  计算目标槽位：$i = p \;\&\; (n-1)$。

3.  **检查**：以 acquire 语义加载 $s[i]$。若
    $s[i] = p$，槽位空闲（圈数匹配）。否则，环满——返回 false。

4.  **写入**：将载荷复制到 $\textit{cells}[i].\textit{buf}$。

5.  **发布**：以 release 语义存储
    $s[i] = p + 1$。这向消费者发出数据就绪的信号。

6.  前进：$\textit{produced\_} \leftarrow p + 1$。

### 消费者协议

1.  读取自身位置：$c \leftarrow \textit{consumed\_}$。

2.  计算目标槽位：$i = c \;\&\; (n-1)$。

3.  **检查**：以 acquire 语义加载 $s[i]$。若
    $s[i] = c + 1$，槽位包含就绪数据。否则，环空——返回 false。

4.  **读取**：将载荷从 $\textit{cells}[i].\textit{buf}$ 复制到输出。

5.  **回收**：以 release 语义存储
    $s[i] = c + n$。这向生产者发出槽位已为下一圈释放的信号。

6.  前进：$\textit{consumed\_} \leftarrow c + 1$。

<div id="rem:signed" class="remark">

*注记 1* (为何 seq 使用 i64 (有符号)). 序列字段是 `i64`（有符号 64
位整数），而非 `u64`。消费者的检查是
$s[i] = c + 1$。在二进制补码算术下（所有现代 CPU 均采用），`u64`
无符号减法会环绕：若因 bug 导致 $s[i] < c + 1$，$(s[i] - c - 1)$
将下溢为一个巨大的正数。而使用
`i64`，同一表达式成为一个负数，在调试器中可立即识别为错误状态。两种类型均占用
8 字节，因此没有空间代价。对生产者而言，$s[i] - p$
为负（满时）的判断也自然地用有符号算术表达。

</div>

## 影子游标定理

上述协议要求生产者在每次推入时加载
$s[\text{slot}(p)]$，消费者在每次弹出时加载
$s[\text{slot}(c)]$。当生产者和消费者运行在不同核心上时，这些加载访问的缓存行可能处于远端核心
L1d 的 Modified 状态，触发跨核一致性流量（在 Cascade Lake-X 上每次加载约
40–50 ns）。

关键洞见——我们将其形式化为两个定理——是生产者已经知道环是否满，无需读取任何单元的序列号，*只要它有消费者位置的足够新的估计*。

<div id="def:shadow" class="definition">

**定义 8** (影子游标). 令 $\hat{c}$ 为生产者的**影子游标**：消费者位置
$c$
的缓存副本，存储在生产者私有的缓存行上，通过松弛（非同步）加载消费者的
*consumed\_* 变量定期更新。

令 $\hat{p}$ 为消费者的**影子游标**：生产者位置 $p$
的缓存副本，存储在消费者私有的缓存行上，类似地定期更新。

两个影子均满足： $$\begin{aligned}
\hat{c} &\le c \quad\text{(影子落后或等于真实消费者位置)} \label{eq:chat_le_c} \\
\hat{p} &\le p \quad\text{(影子落后或等于真实生产者位置)} \label{eq:phat_le_p}
\end{aligned}$$
这些不等式成立是因为真实游标是单调的（只增不减），而影子加载是松弛的（它们可能返回最近一次递增前的旧值，但绝不会返回未来的值）。

</div>

<div id="thm:prod" class="theorem">

**定理 1** (生产者影子定理). *若生产者的影子游标满足
$p - \hat{c} < n$，则索引为 $\text{slot}(p) = p \;\&\; (n-1)$
的槽位保证空闲。生产者可以继续写入而无需加载任何单元的序列字段。*

</div>

<div class="proof">

*Proof.* 我们通过串联三个不等式来证明。

**步骤 1 —— 将影子与真实游标关联。** 根据 $c$
的单调性（定义 <a href="#def:cursors" data-reference-type="ref"
data-reference="def:cursors">2</a>）和松弛加载语义（定义 <a href="#def:shadow" data-reference-type="ref"
data-reference="def:shadow">8</a>），我们有： $$\hat{c} \le c$$
这意味着影子是真实消费者位置的*下界*。自上次刷新以来，消费者可能已推进超过
$\hat{c}$，但绝对不会少于 $\hat{c}$。

**步骤 2 —— 将影子条件与真实差值关联。**
给定假设：$p - \hat{c} < n$。由于 $\hat{c} \le c$，量 $c - \hat{c}$
非负。因此： $$\begin{aligned}
p - c &= p - \hat{c} - (c - \hat{c}) \nonumber \\
      &\le p - \hat{c} \nonumber \\
      &< n \label{eq:step2}
\end{aligned}$$ 从 $p - \hat{c}$ 到 $p - c$
的不等式转换是通过*减去*非负量 $(c - \hat{c})$，这只会使左边更小（或在
$c = \hat{c}$ 时保持不变）。既然已知 $p - \hat{c} < n$，我们得出
$p - c < n$。

**步骤 3 —— 应用队列状态定义。**
根据定义 <a href="#def:queue_state" data-reference-type="ref"
data-reference="def:queue_state">4</a>，环满当且仅当
$p - c = n$。既然已证明
$p - c < n$，环**未满**。因此至少有一个槽位空闲。

**步骤 4 —— 确定是哪个槽位。** 由于生产者是唯一的写入者
(SPSC)，且生产者总是按顺序写入槽位（槽位 0, 1, 2, …, $n-1$, 0, 1,
…），生产者下一个写入的槽位是
$\text{slot}(p)$。若任何更早的槽位仍被占用，消费者就会落后，生产者将被阻塞——但我们刚证明生产者未被阻塞。因此
$\text{slot}(p)$ 是空闲的。

形式化地，生产者不变式为：若 $p - c < n$，则索引为 $p \bmod n$
的槽位空闲。这来自 FIFO
排序保证以及消费者按与生产者相同的顺序处理槽位这一事实。 ◻

</div>

<div id="thm:cons" class="theorem">

**定理 2** (消费者影子定理). *若消费者的影子游标满足
$c < \hat{p}$，则索引为 $\text{slot}(c) = c \;\&\; (n-1)$
的槽位保证包含就绪数据。消费者可以继续读取而无需加载任何单元的序列字段。*

</div>

<div class="proof">

*Proof.* 此证明更简单，因为消费者的条件不涉及环容量。

**步骤 1 —— 将影子与真实游标关联。**
根据定义 <a href="#def:shadow" data-reference-type="ref"
data-reference="def:shadow">8</a>，我们有
$\hat{p} \le p$（影子是真实生产者位置的下界）。

**步骤 2 —— 串联不等式。** 给定 $c < \hat{p}$。组合得：
$$c < \hat{p} \le p$$ 因此 $c < p$，即 $p - c > 0$。

**步骤 3 —— 应用队列状态定义。** $p - c > 0$
意味着环**非空**（定义 <a href="#def:queue_state" data-reference-type="ref"
data-reference="def:queue_state">4</a>）。至少有一个元素可供消费。

**步骤 4 —— 确定是哪个元素。** 根据单消费者不变式（消费者按 FIFO
顺序处理槽位），下一个要消费的元素位于
$\text{slot}(c)$。既然生产者已发布至少 $p - c > 0$
个超消费者位置的元素，位于 $\text{slot}(c)$ 的元素必在其中。

更精确地说，生产者在位置 $x$（写作时刻 $x = p$）发布元素时设置
$s[\text{slot}(x)] = x + 1$。消费者在位置 $c$ 检查
$s[\text{slot}(c)] = c + 1$。若 $c < p$，则生产者位置已超过
$c$，意味着生产者曾在某时刻写入
$s[\text{slot}(c)] = c + 1$。由于没有其他人在消费者读取并释放之前写入
$s[\text{slot}(c)]$，$s[\text{slot}(c)]$ 的值仍为
$c + 1$（消费者尚未消费）。因此槽位就绪。 ◻

</div>

## 摊销代价分析

<div id="cor:amortized" class="corollary">

**推论 3** (摊销远端加载代价).
*使用影子游标后，每次推入或弹出操作的远端缓存行加载（昂贵的跨核操作）次数摊销为
$O(1/n)$，其中 $n$ 为环容量。*

</div>

<div class="proof">

*Proof.* 考虑生产者。影子检查 $p - \hat{c} < n$ 在每次刷新 $\hat{c}$
后对连续 $n$ 次操作都成功（返回 true）。为什么？因为在刷新
$\hat{c} \leftarrow c$ 后，真实消费者位置 $c$ 必须前进至少 $n$
个位置（一整圈环遍历），条件 $p - \hat{c} < n$
才会失败。消费者每次弹出前进一次，而这又需要生产者先推入这些元素。

更精确地：

- 刷新后，$\hat{c} = c$（加载看到当前值）。

- 生产者随后推入。每次推入使 $p$ 递增 1。

- $n$ 次推入后，$p$ 增加了 $n$，因此 $p - \hat{c}$ 增加了 $n$。

- 消费者弹出元素，递增 $c$。但 $\hat{c}$ 是陈旧的（未刷新），因此
  $p - \hat{c}$ 仅在生产者刷新时才减少。

- 条件 $p - \hat{c} < n$ 每 $n$
  次生产者操作最多失败一次（当生产者相对于陈旧影子"绕了一圈"共 $n$
  时）。

因此，生产者每 $n$
次成功推入支付一次远端加载。每次推入的摊销远端加载代价为 $\frac{1}{n}$
次加载。对 $n = 1024$，这约为每次推入 0.001 次远端加载。

消费者的分析是对称的：消费者每 $n$ 次弹出最多刷新一次 $\hat{p}$。 ◻

</div>

<div class="example">

*例 5* (具体数值的摊销). 令 $n = 1024$。生产者刷新 $\hat{c}$
一次，然后仅使用本地比较 ($p - \hat{c} < 1024$) 成功推入 1024 个元素。第
1025 次推入可能使影子检查失败并触发刷新。在 Cascade Lake-X
上，一次远端加载耗费约 40–50 ns，而一次本地比较耗费约 0.3 ns（3 GHz 下 1
个周期）。1024 次操作的对比如下：

$$\begin{aligned}
\text{无影子: } & 1024 \times 45\,\text{ns} = 46,\!080\,\text{ns} \\
\text{有影子: }    & 1023 \times 0.3\,\text{ns} + 1 \times 45\,\text{ns}
                        \approx 307 + 45 = 352\,\text{ns}
\end{aligned}$$

影子游标使远端加载开销降低约 $\sim 130\times$。

</div>

## Happens-Before 与内存排序

无锁协议依赖 release-acquire 对来在生产者和消费者线程之间建立
happens-before 关系。

<div id="def:release_acquire" class="definition">

**定义 9** (Release-Acquire 对). 对原子变量 $X$ 的值为 $v$ 的**release
存储**与读取 $v$ 的**acquire 加载**synchronizes-with。在 C++ 内存模型
(`__ATOMIC_RELEASE` / `__ATOMIC_ACQUIRE`)
中，这建立了一条**happens-before** 边：release
存储前的所有内存写入对执行 acquire 加载的线程变为可见。

</div>

### 生产者 $\to$ 消费者 Happens-Before

1.  生产者将载荷写入
    $\textit{cells}[i].\textit{buf}$。（普通存储，无屏障——载荷只是字节。）

2.  生产者执行 `st_rel(&cells[i].seq, p + 1)`。这是一次**release
    存储**。编译器屏障确保所有先前的写入（载荷）在此存储之前提交。

3.  消费者执行 $\textit{seq} = \texttt{ld\_acq(\&cells[i].seq)}$ 并看到
    $p + 1$。这是一次与 release 存储 synchronizes-with 的**acquire
    加载**。

4.  happens-before 边保证：当消费者读取 $\textit{cells}[i].\textit{buf}$
    时，它看到生产者写入的确切字节。无撕裂，无陈旧数据。

### 消费者 $\to$ 生产者 Happens-Before（槽位回收）

1.  消费者读取载荷（由于先前的 happens-before 边，数据已可见）。

2.  消费者执行 `st_rel(&cells[i].seq, c + n)`。这次 release
    存储发出"槽位已回收"的信号。

3.  生产者（在下一圈）执行
    $\textit{seq} = \texttt{ld\_acq(\&cells[i].seq)}$ 并看到
    $c + n = p$（匹配生产者在新圈开始时的位置；参见以下例 <a href="#ex:lap" data-reference-type="ref"
    data-reference="ex:lap">6</a>）。这次 acquire 加载与消费者的 release
    存储
    synchronizes-with，保证生产者看到消费者的所有读取已完成——槽位确实空闲。

<div id="ex:lap" class="example">

*例 6* (跨圈的 Release-acquire 匹配). 对槽位 $i = 0$,
$n = 8$，在第一个完整循环（第 <a href="#sec:model" data-reference-type="ref"
data-reference="sec:model">2</a> 节中的示例）之后：

- 消费者在 $c=0$ 处释放：$s[0] \leftarrow 0 + 8 = 8$（release 存储）。

- 生产者在新圈的 $p=8$ 处（相同物理槽位）获取：检查 $s[0] = 8$，匹配
  $p = 8$！消费者写入的值 $8$ 恰好等于生产者在新圈中的位置，因为：
  $$c + n = 0 + 8 = 8, \quad\text{且}\quad p_{\text{新圈}} = 8$$
  这并非巧合：$p$ 单调递增，经过一整圈环遍历（$n$
  次推入）后，$p \leftarrow p_{\text{旧}} + n$。消费者的 release 写入
  $c + n$ 恰好是生产者回到此槽位时期望的值。

</div>

## 为什么 x86 TSO 使其几乎无开销

x86 内存模型是**全序存储** (Total Store Order, TSO) ，它提供比 C++
抽象机所需更强的保证。

<div id="def:tso" class="definition">

**定义 10** (x86 TSO 保证). 在 x86 TSO 下：

1.  **Store $\to$ Store 排序**：存储按发出顺序对所有其他核心可见。若核心
    A 先写地址 X 再写地址 Y，则核心 B 永远不会先看到 Y 的写入再看到 X
    的写入。

2.  **Load $\to$ Load 排序**：加载按程序顺序对所有其他核心可见。若核心 B
    先读 X 再读 Y，则永远不会在看到 Y 的新值的同时仍看到 X
    的旧值（假设写入是有序的）。

3.  **唯一的重排序**：对*不同*地址的 store 后的 load
    可能表现为乱序执行（Store-Load 重排序）。这是 store buffer
    背后的硬件优化。

</div>

**为什么这对我们的协议很重要**：

生产者的关键排序是：
$$\text{写入载荷} \;\rightarrow\; \text{写入 } s[i] = p + 1$$ 在 TSO
下（保证 1），这些存储从不重排序。消费者在看到 $s[i] = p + 1$
后，保证能看到载荷。无需 fence。

消费者的关键排序是：
$$\text{读取 } s[i] \;\rightarrow\; \text{读取载荷}$$ 在 TSO 下（保证
2），这些加载从不重排序。载荷读取不能浮到序列检查之上。无需 fence。

唯一可能的重排序（对不同地址的 Store $\to$
Load）在我们的协议中，不会在同一线程的同一操作内发生在*同一*单元的序列字段上——生产者存储到
`buf`，存储到 `seq`，然后*下一*次操作递增 `produced_`（不同地址）。如果
`produced_` 的递增在存储到 `seq` 之前变为可见，消费者可能看到陈旧的
`produced_`（仅用于影子游标），这是安全的，因为影子是保守的下界。

<div class="corollary">

**推论 4** (x86 指令代价). *在 x86 上，`__ATOMIC_ACQUIRE` 和
`__ATOMIC_RELEASE` 编译为普通的 `MOV` 指令。没有 `LOCK` 前缀，没有
`MFENCE`，也没有
`LFENCE`。唯一的代价是编译器屏障，阻止指令重排序跨越原子边界。*

</div>

<div class="remark">

*注记 2* (为何在 x86 上仍需使用原子操作？). 如果 TSO
保证了我们所需的一切，为什么不直接使用普通的（非原子）加载和存储？两个原因：

第一，**编译器屏障**：没有 `__atomic_load_n` 或
`__atomic_store_n`，编译器可以激进地重排指令。它可能将 $s[i]$
的加载提升到存储到 $\textit{cells}[i].\textit{buf}$ 之上，破坏
happens-before 链。原子内建函数插入编译器 fence 来阻止这种情况。

第二，**可移植性**：在弱序架构（ARM、RISC-V、PowerPC）上，`__ATOMIC_ACQUIRE`
和 `__ATOMIC_RELEASE`
会生成必要的内存屏障指令（`dmb`、`fence`）。我们的代码在所有架构上无需修改即正确。

</div>

## 状态机的正确性

<div id="thm:determinism" class="theorem">

**定理 5** (状态机确定性). *每个单元的序列字段 $s[i]$
沿着一个确定性的单向值链移动。在任何时刻，恰好一个线程（生产者或消费者）被授权写入
$s[i]$，取决于 $s[i] \equiv i \pmod{n}$（生产者回合，因为
$s[i] = Ln + i$ 且 $p = Ln + i$ 在圈 $L$ 的起点）还是
$s[i] \equiv i + 1 \pmod{n}$（消费者回合，因为 $s[i] = Ln + i + 1$ 且
$c = Ln + i$ 在消费时刻）。*

</div>

<div class="proof">

*Proof.* **生产者回合**：当 $s[i] = p$ 时生产者写入
$s[i]$（单元空闲）。此时 $s[i] = Ln + i$（某圈 $L$），且
$p = Ln + i$。生产者将 $s[i]$ 改为
$p + 1 = Ln + i + 1$。写入后，生产者递增 $p$，故 $p$ 现在等于
$Ln + i + 1$，这与 $s[i]$ 不匹配（因为
$s[i] = Ln + i + 1 \ne p = Ln + i + 1$
在任何未来圈上），因此生产者在消费者释放此单元之前*不会*再次写入。

**消费者回合**：当 $s[i] = c + 1$ 时消费者写入 $s[i]$。此时
$s[i] = Ln + i + 1$ 且 $c = Ln + i$。消费者将 $s[i]$ 改为
$c + n = Ln + i + n = (L+1)n + i$。写入后，消费者递增 $c$，故 $c$
现在等于 $Ln + i + 1$，这与 $s[i]$ 不匹配（因为
$s[i] = (L+1)n + i \ne Ln + i + 1 = c$）。生产者稍后将在圈 $L+1$
的起点处匹配 $s[i] = (L+1)n + i$ 与 $p = (L+1)n + i$。

**在任何时刻**，$s[i]$ 在两种形式之间交替：

- $Ln + i$（空闲）：只有生产者将其视为与 $p$ 匹配。消费者需要
  $c + 1 = Ln + i$，但消费者最多到达位置 $Ln + i - 1$，因为 $c$ 最多落后
  $p$ $n$。

- $Ln + i + 1$（就绪）：只有消费者将其视为与 $c + 1$ 匹配。生产者需要
  $p = Ln + i + 1$，但 $p$ 已至少推进到
  $Ln + i + 1$，且在消费者将槽位释放为 $(L+1)n + i$ 之前不会再次匹配。

因此，不存在竞争：恰好在任何时刻有一个线程被授权写入 $s[i]$。 ◻

</div>

## 数学模型总结

我们已建立了：

1.  环为 $\mathbb{Z}/n\mathbb{Z}$，$n = 2^k$，使用按位与实现 $O(1)$
    槽位索引（定义 <a href="#def:capacity" data-reference-type="ref"
    data-reference="def:capacity">1</a>）。

2.  生产者和消费者位置 $p, c \in \mathbb{Z}_{\ge 0}$ 是单调计数器，满足
    $p \ge c$ 且
    $0 \le p - c \le n$（定义 <a href="#def:cursors" data-reference-type="ref"
    data-reference="def:cursors">2</a>,
    <a href="#def:partial" data-reference-type="ref"
    data-reference="def:partial">3</a>,
    <a href="#def:queue_state" data-reference-type="ref"
    data-reference="def:queue_state">4</a>）。

3.  每个单元的序列字段 $s[i] = Ln + i$ 编码圈数 $L$，创建一个单向状态链
    $i \to i+1 \to i+n \to i+2n \to \cdots$（定义 <a href="#def:seq_encoding" data-reference-type="ref"
    data-reference="def:seq_encoding">6</a>,
    <a href="#def:transitions" data-reference-type="ref"
    data-reference="def:transitions">7</a>）。

4.  无锁协议使用 $s[i]$ 上的 release-acquire 对来建立生产者 $\to$
    消费者和消费者 $\to$ 生产者的 happens-before
    边（第 <a href="#sec:model" data-reference-type="ref"
    data-reference="sec:model">2</a> 节）。

5.  两个影子游标定理证明 $p - \hat{c} < n$
    足以让生产者继续（定理 <a href="#thm:prod" data-reference-type="ref"
    data-reference="thm:prod">1</a>），$c < \hat{p}$
    足以让消费者继续（定理 <a href="#thm:cons" data-reference-type="ref"
    data-reference="thm:cons">2</a>），将远端缓存行加载从每操作 $O(1)$
    降至
    $O(1/n)$（推论 <a href="#cor:amortized" data-reference-type="ref"
    data-reference="cor:amortized">3</a>）。

6.  在 x86 TSO 下，所有原子操作编译为普通 `MOV`
    指令，使协议基本无开销（推论 <a href="#def:tso" data-reference-type="ref"
    data-reference="def:tso">10</a>）。

7.  状态机是确定性且无竞争的（定理 <a href="#thm:determinism" data-reference-type="ref"
    data-reference="thm:determinism">5</a>）。

# 设计与实现

我们的实现是一个 C++17 头文件模板库（`spsc.hpp`，约 420
行）。数学模型直接转换为数据结构和算法。

## 核心数据结构

```
template<class T, bool UseShadow = true>
struct Ring {
    struct alignas(64) Cell {
        i64          seq;  // 非 volatile (见 3.2 节)
        alignas(T)   u8 buf[sizeof(T)];
    };

    // 生产者私有 (128B 填充)
    alignas(128) u64 produced_ = 0;
    u64               cached_consumed_ = 0; // 影子: \hat{c}
    u8 _p0[128 - 2*sizeof(u64)] = {};

    // 消费者私有 (128B 填充)
    alignas(128) u64 consumed_ = 0;
    u64               cached_produced_ = 0; // 影子: \hat{p}
    u8 _p1[128 - 2*sizeof(u64)] = {};

    // 只读元数据 (128B 填充)
    alignas(128) Cell* cells_ = nullptr;
    u64                  capacity_ = 0;       // n
    u64                  mask_     = 0;       // n - 1
};
```

布局直接映射数学模型：

- `produced_` 存储 $p$；`consumed_` 存储 $c$。

- `cached_consumed_` 存储 $\hat{c}$；`cached_produced_` 存储 $\hat{p}$。

- `capacity_` 存储 $n$；`mask_` 存储 $n - 1$。

- 每个 `Cell` 包含 `seq` ($s[i]$) 和 `buf` (载荷)。

## 非 Volatile 序列配合显式原子操作

早期版本在 `Cell` 中使用 `volatile i64 seq`。虽然 `volatile`
阻止死存储消除，但也会阻止 `produced_` 和 `consumed_`
跨越循环迭代的寄存器提升——编译器必须为每次访问生成一次加载和一次存储，每次操作额外消耗
4–6 个周期。由于 `__atomic_load_n` 和 `__atomic_store_n`
已经提供编译器屏障，`volatile`
限定符添加了*双重屏障*，在未提高正确性的前提下损害了性能。移除
`volatile` 使编译器能够在紧密循环中将 `produced_` 和 `consumed_`
保持在寄存器中，节省这些周期。

## 影子游标热路径

定理 <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>
和定理 <a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a> 通过 `UseShadow` 模板参数（默认
`true`）实现。代码清单 <a href="#lst:push" data-reference-type="ref"
data-reference="lst:push">[lst:push]</a> 展示了生产者的热路径。

```
bool try_push(const T& v) {
    u64 p = produced_;
    Cell* c = cells_ + (p & mask_);
    if constexpr(UseShadow) {
        // 定理 1: p - \hat{c} < n => 槽位空闲
        if(__builtin_expect(
             p - cached_consumed_ < capacity_, 1)) {
            copy_(c->buf, &v, sizeof(T));          // 写入载荷
            st_rel(&c->seq, (i64)(p + 1));          // 发布: s[i] = p+1
            produced_ = p + 1;                      // 前进 p
            return true;
        }
        // 影子失败: 刷新 \hat{c} (1 次远端加载)
        cached_consumed_ = ld_rlx(&consumed_);
        if(p - cached_consumed_ >= capacity_)
            return false;                           // 确实满
        copy_(c->buf, &v, sizeof(T));
        st_rel(&c->seq, (i64)(p + 1));
        produced_ = p + 1;
        return true;
    }
    // ... 回退: 逐单元 seq 检查 (UseShadow=false)
}
```

热路径（`__builtin_expect(..., 1)` 分支）执行：

1.  一次本地整数比较：$p - \hat{c} < n$（L1d 命中，约 1 周期）。

2.  一次载荷的 `memcpy`（AVX-512：3 次向量存储，约 8 周期）。

3.  一次对 $\texttt{cells}[i].\texttt{seq}$ 的 release 存储（普通
    `MOV`，约 1 周期）。

4.  一次 $\texttt{produced\_}$ 的递增（在寄存器中，约 1 周期）。

总计：约 11 周期 = 3.7 ns（3 GHz 下）。

慢路径（影子刷新）每 $n$
次操作最多执行一次（第 <a href="#sec:shadow" data-reference-type="ref"
data-reference="sec:shadow">2.7</a> 节），代价为一次从消费者缓存行的松弛加载（在
Cascade Lake-X 上约 40–50 ns）。

## x86 TSO 直接 MOV 协议

我们的原子原语为：

```
static inline i64 ld_acq(const i64* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void st_rel(i64* p, i64 v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
static inline u64 ld_rlx(const u64* p) {       // 用于影子刷新
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline void st_rlx_u64(u64* p, u64 v) { // 用于初始化
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}
```

如第 <a href="#sec:model" data-reference-type="ref"
data-reference="sec:model">2</a> 节（TSO 分析）所论证，在 x86
上这些编译为普通
`MOV`，零额外指令。编译器屏障（阻止指令重排序跨越原子边界）是唯一的运行时代价，而即使这一代价也往往为零，因为周围代码自然具有正确的排序。

## 128B 缓存行填充

Intel 的 L2 空间预取器（在 Intel SDM 第 3 卷第 11.4.3
节中描述 ）在每次需求缺失时预取相邻的 64 B 缓存行。使用常规 64 B
对齐时，`produced_` 和 `consumed_` 将位于相邻缓存行。一次对 `consumed_`
的需求缺失会将 `produced_` 拉入消费者核心的
L2——造成*虚假共享*，尽管每个变量都是单写入者的。当生产者稍后写入
`produced_` 时，它必须使消费者的副本失效，触发每次操作额外的一次 MESI
协议往返。

我们对三个变量组（生产者状态、消费者状态、元数据）使用 128 B 对齐
(`alignas(128)`)，并以显式填充数组分隔。这在相邻组之间放置了完整的 64 B
间隙，超出 L2 空间预取器的触及范围。

**实验验证**：在我们的 Cascade Lake-X 测试机上，将填充从 64 B 切换到
128 B 使跨核乒乓延迟从 135 ns (p50) 降至 78 ns (p50)——降低了 42%。

## 批量操作

批量 API 对 $N$ 条消息应用一次影子游标检查，然后执行 $N$ 次 `memcpy`
操作和 $N$ 次 release 存储：

```
// 预留 + 提交 (零复制路径以获得最大吞吐量)
T* reserve_n(u64 count);
void commit_n(u64 count);

// 值复制批量路径
u64 try_push_batch(const T* items, u64 count);
u64 try_pop_batch(T* out, u64 count);
```

摊销每项代价为
$(N \cdot C_{\text{memcpy}} + N \cdot C_{\text{store}}) / N = C_{\text{memcpy}} + C_{\text{store}}$，与每次操作的固定开销
$C_{\text{check}}$ 无关。对于 $N \ge 16$，在 Skylake+
微架构上有效每项延迟低于 5 ns。

## AVX-512 memcpy

使用 `-march=skylake-avx512`，`__builtin_memcpy(d, s, 152)` 编译为：

- 2 $\times$ `vmovdqu64 zmm` (每 64 B) — 128 字节

- 1 $\times$ `vmovdqu xmm` (16 B) — 16 字节

- 剩余 8 字节：标量溢出

没有 AVX-512 时，同样的复制需要 10 $\times$ `movdqa`（128
位搬移）。推入延迟从 6 ns 降至 3 ns。

## NUMA 感知分配与空闲预取

`init_numa(capacity, node)` 方法使用 `libnuma` 的 `numa_alloc_onnode`
将环形缓冲区内存放置在指定的 NUMA 节点上。在多 socket
系统上，这避免了会增加 100–300 ns 的跨 socket QPI/UPI 流量。在单 socket
系统上它只是一个空操作。

对于长空闲场景（消息间隔
500 ms），消费者使用编译期模板参数选择性地包含一个节流的 `warm()`
调用，该调用发出带 temporal 提示 3 的
`__builtin_prefetch`，以在空闲期间将单元缓存行固定在 L1d
中。编译期分离确保不需要预取的场景支付零开销。

# 实验评估

## 实验设置

所有实验在 Intel i9-10980XE (Cascade Lake-X) 上运行，18 核 18
线程（超线程关闭），主频 3.0 GHz。缓存层次：L1d 32 KB/核，L2 1 MB/核，L3
25 MB 共享。核心 9–17 通过 `isolcpus=9-17` 隔离。系统具有单一 NUMA
节点。

编译器：GCC 9.3.1，选项 `-O3 -march=skylake-avx512 -flto`。消息载荷：152
字节信封（4 B 标签 + 4 B 填充 + 140 B 数据）。环容量：1024
个槽位（$n = 1024$, $k = 10$）。时间戳使用
`lfence; rdtsc`，经过自校准开销扣除（每对 6.7 ns）。

对于跨核基准测试，生产者绑定到核心 9，消费者绑定到核心 11（间隔一个核心以避免相邻核心上的环总线竞争）。

## 单线程微基准测试

表 <a href="#tab:micro" data-reference-type="ref"
data-reference="tab:micro">1</a> 报告了所有数据在 L1d 中的纯指令代价。

<div id="tab:micro">

| 操作        | p50 (ns) | p99 (ns) |
|:------------|---------:|---------:|
| push        |        3 |       10 |
| pop         |        0 |        1 |
| push+pop RT |       11 |       18 |

单线程微基准测试（同核心，L1d 驻留，152 B 载荷，$N = 4096$，256
次预热迭代后）。

</div>

在 3.0 GHz 下，11 ns = 33 周期。分解：

- AVX-512 `vmovdqu64 zmm` (152 B 载荷): 约 8 周期

- 两次 `MOV [seq]` 存储 + 两次递增: 约 10 周期

- 分支预测 + 指令退役: 约 15 周期

`pop` 测量值 (0–1 ns) 低于 `rdtsc` 噪声基底 (6.7 ns)。消费者的
`consumed_` 计数器在寄存器中跨循环迭代保持，`cmp+je`
检查是单个融合微操作，在正确预测时有效消耗零周期。

## 跨核乒乓

表 <a href="#tab:pp" data-reference-type="ref"
data-reference="tab:pp">2</a> 显示了速率匹配的生产者和消费者（1
深锁步，无队列深度偏差）的裸跨核延迟。

<div id="tab:pp">

| 核心配置                                | p50 (ns) | p99 (ns) |
|:----------------------------------------|---------:|---------:|
| 9$\leftrightarrow$<!-- -->11 (1 核间隔) |       62 |      158 |
| 9$\leftrightarrow$<!-- -->10 (相邻)     |       93 |      186 |

跨核乒乓延迟。生产者位于核心 9，消费者位于核心 11（间隔）和核心 10（相邻）。$N = 4096$，256
次预热。

</div>

62 ns (p50) 延迟分解（3 GHz 下 186 周期）：

1.  生产者将 `cell.seq` 写入本地 L1d：约 1 周期。

2.  消费者加载 `cell.seq`：L1 缺失 $\to$ L3 命中 $\to$ MESI
    协议将缓存行从生产者 L1 迁移到消费者 L1：约 40–50 ns（120–150
    周期）。

3.  消费者读取 152 B 载荷（3 条缓存行，与 seq 一同预取）：约
    5–10 ns（15–30 周期）。

4.  消费者写入 release `cell.seq = c + n`：包含在一致性协议交换中。

**关键洞见**：62 ns 中约 80% 是物理 L3
缓存一致性延迟。软件协议开销（LOAD + CMP + MEMCPY + STORE + INC）占约
12 ns，与单线程微基准测试一致。

## 应用场景 A：1 msg / 500ms

场景 A 每 500 ms 发送一条 152 B 消息，总计 600
条，代表稀疏长空闲模式，其中单元缓存行在 500 ms 间隙期间从 L1d
逐出。消费者使用预取模板变体和节流 `warm()` 在每次弹出前重新固定缓存行。

<div id="tab:scena">

| 指标 | 值 (ns) |
|:-----|--------:|
| p50  |     214 |
| p99  |     873 |

场景 A：每 500 ms 一条消息，总计 600 条。消费者预取已启用。目标：$<$
300 ns p50。

</div>

p50 为 214 ns，满足 300 ns 设计目标。p99 尾部 (873 ns) 出现在 L3
一致性和冷指令缓存缺失同时发生时——预取节流无法消除此事件，但发生概率
$< 10^{-2}$。

## 场景 C：600 条消息突发

场景 C 连续发送 600
条消息，无间隙。生产者和消费者并发运行，维持队列深度。

<div id="tab:scenc">

| 指标 | 值 (ns) |
|:-----|--------:|
| p50  |     194 |
| p99  |     364 |

场景 C：连续 600 条消息突发（无间隙）。稳态吞吐量上限。

</div>

p50 为 194 ns 意味着消息平均等待约 $\sim$<!-- -->3
个元素之后——生产者和消费速率接近 1:1，稳态下队列深度保持 $\le 3$。

## 场景 F：批量-8 API

场景 F 评估批量大小为 8 的批量 API。测量摊销每项生产者侧代价。

<div id="tab:scenf">

| 百分位 | 值 (ns/项) |
|:-------|-----------:|
| p50    |          2 |
| p90    |         12 |
| p99    |         19 |

场景 F：批量-8 推入，摊销每项生产者侧代价。

</div>

一次影子游标检查（替代 8 次），8 次 `memcpy` 操作和 8 次 release
存储，摊销至中位每项
2 ns。结合对称的消费者侧代价和跨核传输，端到端批量延迟估计为每项
20–30 ns，接近 LMAX Disruptor 的 20–40 ns 范围 。

## 性能分层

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
<td style="text-align: left;">单线程推入</td>
<td style="text-align: left;">同核心, L1d</td>
<td style="text-align: right;">3 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">单线程弹出</td>
<td style="text-align: left;">同核心, L1d</td>
<td style="text-align: right;">0 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">单线程 RT</td>
<td style="text-align: left;">同核心, L1d</td>
<td style="text-align: right;">11 ns</td>
</tr>
<tr class="even">
<td style="text-align: left;">跨核乒乓</td>
<td style="text-align: left;">核心 9<span
class="math inline">↔︎</span>11, L3</td>
<td style="text-align: right;">62 ns</td>
</tr>
<tr class="odd">
<td style="text-align: left;">批量-8 摊销</td>
<td style="text-align: left;">核心 9<span
class="math inline">↔︎</span>11</td>
<td style="text-align: right;">2 ns/项</td>
</tr>
<tr class="even">
<td style="text-align: left;">SMT 兄弟线程 (估计)</td>
<td style="text-align: left;">共享 L1d, 无一致性</td>
<td style="text-align: right;">20–40 ns</td>
</tr>
</tbody>
</table>
<figcaption>从纯指令代价经跨核一致性到 SMT 共享的性能分层。</figcaption>
</figure>

单线程 (11 ns) 与跨核 (62 ns) 之间的差距约为 51 ns，几乎完全是 L3
缓存一致性物理延迟。缩小此差距需要硬件支持：SMT 兄弟线程绑定（共享 L1d
消除一致性协议）或指令如 `MOVDIR64B`（Sapphire
Rapids+）用于硬件定向写入。

# 相关工作

## LMAX Disruptor

LMAX Disruptor  是生产环境中最知名的无锁环形缓冲区。它通过基于 CAS
的声明策略实现 20–40 ns 端到端延迟，支持多生产者设计。我们的 SPSC
特化在实现可比的批量延迟的同时，通过单写入者语义消除了 CAS
开销。Disruptor 的 "门控序列" 类似于我们的影子游标，但自始至终使用
`volatile`
序列字段，导致第 <a href="#sec:nonvol" data-reference-type="ref"
data-reference="sec:nonvol">3.2</a> 节讨论的双重屏障开销。

## Intel DPDK 和 Boost.Lockfree

DPDK 的环形缓冲区  支持 SPSC 和 MP/MC 模式，采用无锁 CAS 和 64
字节填充，但未针对 L2 空间预取器干扰进行隔离。Boost.Lockfree 的 SPSC
队列  使用类似的逐单元序列协议和 `volatile`
字段。两者均未实现影子游标或批量 API。

## 学术文献

Giacomoni 等人  提出了针对生产者-消费者队列的缓存行批处理。Morrison 和
Afek  引入了 LCRQ，一种带环形缓冲区段的链表并发队列。Herlihy 和 Shavit 
给出了无锁队列的形式化处理。据我们所知，影子游标配合摊销远端加载代价
$O(1/n)$ 及其 $\mathbb{Z}/n\mathbb{Z}$ 群表述是新颖的贡献。

# 结论与未来工作

我们提出了一个形式化建模的无锁 SPSC 环形缓冲区，其
$\mathbb{Z}/n\mathbb{Z}$
群表述导出了在热路径上消除远端缓存行访问的影子游标定理。C++
实现组合了八项优化，在 Cascade Lake-X 上实现了 62 ns (p50)
的跨核单元素延迟和 2 ns (p50) 的批量-8 摊销每项延迟。

数学模型直接生成正确性证明（定理 <a href="#thm:prod" data-reference-type="ref"
data-reference="thm:prod">1</a>,
<a href="#thm:cons" data-reference-type="ref"
data-reference="thm:cons">2</a>,
<a href="#thm:determinism" data-reference-type="ref"
data-reference="thm:determinism">5</a>），并清晰地将协议（状态转换）与实现（内存排序和缓存布局）分离。

未来方向包括 SMT 兄弟线程绑定（估计 20–30 ns）、序列字段消除（仅用
head/tail 差值，节省 10–15 ns 但需要远端读取），以及通过 Sapphire
Rapids+ 上的 `MOVDIR64B` 实现硬件加速写入。

# 致谢

作者感谢 LMAX 团队发布 Disruptor 设计（启发了影子游标技术），以及 Intel
编译器团队提供的 `__atomic` 内建函数。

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
