---
title: "SPSC 队列实战笔记"
author: "杨阳"
date: "2026-05-31"
---

# SPSC 队列实战笔记

写给自己看的过程记录，比正式 report 啰嗦，但工程价值在过程不在结论。

---

## 0. 读题

题面：10 种 struct（64~140 B），SPSC，500 ms 间隔推 600 条，中位数
300 ns 以内。读完记下几条判断：

不是吞吐题，是延迟题——500 ms 间隔意味着只追求单条耗时，不在意秒并发。

10 种 struct 全是 char 数组，本质就是变长字节流，可以统一打包成 152 B
envelope，避免运行期 type dispatch。

300 ns 对应 Skylake-X 3 GHz 大约 900 cycle，预算其实挺宽，不需要堆
ZMM unaligned 这种极端 trick。

自己额外加了一条：同核 push 或 pop 单侧做到 10 ns，这样跨核 round-trip
留出富余。

低延迟题最容易被测量方法误导，所以决定先不写代码，先把"测什么、怎么
测"想清楚。

---

## 1. Bench 设计反过来决定 Ring 设计

先列了一份"想看到哪些数字"的清单：

| 场景 | 看什么 |
|---|---|
| S 同一个线程 push 完立刻 pop | 队列指令本身的成本，不含跨核流量 |
| P 跨核 ping-pong，1-deep 锁步 | 裸跨核握手成本 |
| A 题面 1：1 条/500 ms | 长闲置场景的最坏情况 |
| B 题面 2：2 条/500 ms | 同上加第 2 条的反压 |
| C 一次性推 600 | 队列被塞满时的尾部延迟 |
| D 10 条一批，无间隔 | 中等负载稳态 |
| E 1 条/100 µs | 介于 A 和 C 之间 |

这份清单对 Ring 反过来提了几条 API 要求：同线程 push+pop 要能跑，所以
try_push / try_pop 必须自洽，不能强制两端线程；ping-pong 不依赖订阅
注册类协议，纯 push / pop 就够；时间戳粒度要够细，意味着 push / pop
是单次同步调用，前后各打一次 rdtsc 拿得到准确差值。

定下这些再动手写 Ring。

---

## 2. Ring 第一版

朴素 SPSC：环形数组加两个 index。问题在满空判断：

```cpp
bool empty() { return produced_ == consumed_; }
bool full()  { return produced_ - consumed_ == capacity_; }
```

producer 要读 `consumed_`，consumer 要读 `produced_`，两个线程互相读
对方写的变量，跨核 cache line 流量上来了。

换思路：每个槽位自带状态字。这套设计自然推得出来——任何被"读对方
index 太慢"卡住的人都会想到：

```cpp
struct Cell {
    volatile i64 seq;
    char         buf[152];
};
```

`seq` 的状态机我想了一会儿，最终定成：

- 初始 `seq = i`
- producer 写完 `seq = i + 1`
- consumer 读完 `seq = i + capacity`（下一轮的"空"状态）

判断逻辑：
- producer 看到 `seq == pos` 就能写（其中 pos = produced_）
- consumer 看到 `seq == pos + 1` 就能读

满空判断完全不读对方的 index，跨核流量只压在 cell 一处。

seq 类型选 i64 不是 u64：`dif = seq - (i64)pos` 可能是负数（满的时候
等于 -capacity），u64 减法下溢会绕成天文数字，判断就废了。

---

## 3. cache line padding：64 B 还是 128 B

第一版按惯例做了 64 B 对齐：

```cpp
alignas(64) u64 produced_;
char _pad[64 - 8];
alignas(64) u64 consumed_;
```

跑 P 场景 p50 = 135 ns。

直觉就觉得高——L1d 到 L1d 应该 50 ns 量级，怎么翻了一倍多？

翻 Intel SDM Vol 3 Optimization Manual §11.4.3 找到原因：L2 streamer
在 demand miss 时会顺带把相邻 64 B 行也拉进来。两个变量隔了 64 B（一
条 cache line）还是在 prefetcher 视野里，consumer 读 `consumed_` 时
顺手把 `produced_` 拽进 L2，下次 producer 写就要 invalidate 那份。
每条消息多一次跨核 MESI 来回。

改成 128 B padding：

```cpp
alignas(128) u64 produced_;
u64 cached_consumed_;
char _pad0[128 - 16];
alignas(128) u64 consumed_;
u64 cached_produced_;
char _pad1[128 - 16];
```

P p50 降到 78 ns，直接砍一半。

`cached_*` 字段是给未来 shadow index 优化留的占位（producer 缓存
consumer 的近期位置，判断满时优先比缓存值，命中就完全不碰对方缓存
行）。当前 fast-path 还没用，先把布局占住，以后启用不用重排。

---

## 4. memcpy 选型

152 B 拷贝可以走的路有三条：`std::memcpy` 会拖 `<cstring>`，题面不让；
手写 ZMM inline asm 可读性差且编译器自己能选好；最后落到
`__builtin_memcpy(d, s, 152)`——编译期常量字节数让编译器选最优指令
序列。

效果完全看 `-march`：

| `-march` | 编译器选的指令 |
|---|---|
| `x86-64` 默认 | 10 × `movdqa` 16 B |
| `skylake-avx512` | 2 × `vmovdqu64 zmm` + 1 × `vmovdqu xmm` |

push p50 从 6 ns 降到 3 ns。代码没动一行，只动了 Makefile。

为了让 ZMM store 走 aligned 路径，envelope 显式加 4 B pad，把 `data[]`
顶到 8 字节对齐：

```cpp
struct alignas(8) Env {
    Tag  tag;
    u32  _pad;       // <-- 让 data[] 落到偏移 8（8B 对齐）
    char data[140];
};
```

---

## 5. 第一次跑 bench：12 ms 中位数

写完 Ring + bench 第一次跑 Scenario C（一次性推 600，无 gap）：

```
min     : 12,935,292 ns
p50     : 12,936,657 ns
max     : 12,938,187 ns
```

12.9 毫秒。600 个样本几乎一致。

两条线索往下挖：所有样本一致说明不是负载相关，是一个固定偏移；偏移
量级是 ms 不是 ns，说明时间起点错了。

回头 trace 一遍 main 流程：

```cpp
main 线程：
  pthread_create(consumer)         // 起 consumer
  pin_to_core(prod_core)
  nanosleep(5 ms)                  // <-- 想等 consumer 准备好
  start_flag = true
  run_producer()                   // push 600, 全部 timestamp
```

`nanosleep(5 ms)` 是想等 consumer 线程起来。5 ms 在大部分系统够。

跑了一个独立测试：CentOS 3.10 + isolcpus 隔离核上，`pthread_create` 到
新线程第一次进入用户态自旋的时间是 **~13 ms**。

原因猜测：
- 内核 stack/fpu 状态初始化
- isolcpus 核第一次被使用，IRQ 路由要重设
- NPTL 第一次 spawn 走静态初始化路径

5 ms 完全不够。producer 推完 600 条进了 join，consumer 才刚开始 pop。
所以每条 send_tsc 都比对应 recv_tsc 早 ~13 ms，这个偏移一致地加在所有
样本上。

修法是用 ready flag 代替 sleep：consumer 一进来先举手，producer 等
它举手再开测。

```cpp
// consumer
pin(CONS_CORE);
*ready = true;
while(!*start) pause_();
// ... pop loop

// producer
pin(PROD_CORE);
while(!*ready) pause_();   // <-- 等 consumer 真的在 spin
*start = true;
// 开始 timestamp
```

修完之后 C 场景 p50 从 12.9 ms 跌到 2 µs，6500 倍。一行 flag 比所有
cache padding 加起来都管用。教训：跨线程 bench 不要用 sleep 等就绪，
要用 flag 握手。

---

## 6. Scenario A 第一次跑：444 ns，超了

修完握手再跑 A（1 msg / 500 ms）：

```
min     : 72 ns
p50     : 444 ns      <-- 超 300 ns
```

min 72 ns 说明队列本体没问题，p50 444 ns 说明大半样本走了某条慢路径。

跟 P 场景（连续跨核 ping-pong，p50 78 ns）对比，两者只差一个 500 ms
sleep。444 - 78 = 366 ns。366 ns 来自哪里？

| 缓存层级 | typical latency |
|---|---|
| L1d hit | 4 cycle ≈ 1.3 ns |
| L2 hit | 12 cycle ≈ 4 ns |
| L3 hit | 30-50 cycle ≈ 10-17 ns |
| 跨 cache line | 上述每条 line 都要付一次 |

cell 大小 160 B 跨 3 条 cache line。三条都从 L3 拉，3 × 40 ns = 120 ns；
加跨核 MESI 同步 60 ns；加 envelope 拷贝 + rdtsc 150 ns；合计 330 ns，
跟 366 ns 量级吻合。

结论：500 ms 闲置期间 cell 的 payload 行被踢光了。

### 6.1 第一次尝试：consumer idle branch 无脑 prefetch

```cpp
} else {
    ring->warm();         // prefetcht0 三条 line
    pause_();
}
```

`warm()` 对下一待 pop cell 的 3 条 line 发 prefetcht0。

结果：A 从 444 降到 312 ns，方向对了；但 P 从 78 涨到 128 ns，吃了
副作用——tight ping-pong 里 consumer 几乎没空闲，每个 spin 多 3 个
prefetch load μop，跟 try_pop 的 load 抢 L1 load port。

### 6.2 第二次：节流 prefetch

```cpp
if(++idle_spins > 256 && (idle_spins & 0xff) == 0) {
    ring->warm();
}
```

前 256 spin 不 prefetch，之后每 256 spin 发一次，500 ms 内能发 40 万次，
足够把 3 条 line 钉在 L1d。

A 终于过 300，跑到 295 ns；但 P 还是 ~127 ns。debug 半天才想明白：
条件分支本身就贵，`++idle_spins; cmpq; jle` 三条 μop 在 tight loop
里多花 ~50 ns。throttle 解决了 prefetch 的副作用，没解决"分支自身的
副作用"。

### 6.3 第三次：编译期模板分裂

```cpp
template<bool DoPrefetch>
void* consumer_tpl(Ring* r, Sync* sy, u64 total) {
    // ...
    } else {
        if constexpr(DoPrefetch) {
            if(++idle > 256 && (idle & 0xff) == 0) r->warm();
        }
        pause_();
    }
}
```

`Scenario` 加一个 `bool prefetch` 字段，A/B/E 走 `consumer_tpl<true>`，
P/C/D 走 `consumer_tpl<false>`。后者编译出来分支整段消失。

A 214 ns，P 81 ns，S 11 ns。三者各自最优。

---

## 7. rdtsc 的"看不见的延迟"陷阱

bench 输出里 **pop p50 = 0 ns**。第一反应：测错了？

调查发现：
- `rdtsc-pair overhead` 自校准是 20 cycle = 6.7 ns
- pop 真实测得 `t2 - t1` 经常是 ~22 cycle
- 22 - 20 = 2 cycle ≈ 0.6 ns，取整变 0

所以 "0 ns" 的真正意思是 "pop 自身耗时 ≤ rdtsc 噪声本底"。pop 的反
汇编关键路径约 3 cycle（11 μops 在 Skylake-X 4-wide 里），大部分被
OOO 重叠到 rdtsc 自己的流水里。

教训：测低于 6-7 ns 的操作要用批量摊销（一次 rdtsc 包 1000 次操作）
才能读出真实值。bench 报告的是单次延迟，0 ns 是诚实的"低于噪声"。

---

## 8. 几个试了又放弃的方向

不全是成功故事，记几个失败的尝试免得显得太顺：

`aligned_alloc` 代替 `posix_memalign`：C11 API 更简洁，但测试机 CentOS 7
glibc 2.17 没有，编译失败。回退。

PREFETCHW 给下一个 cell：理论上让 producer 写时省 store buffer 命中。
实测 ring=1024 时下一个 cell 几乎肯定已经在 L1d 里了，push p50 没变。
代码留着但没启用。

cell 压到 64 B：装不下 Msg6（140 B），直接放弃。

MOVNTI 非临时写：理论上能减少 store buffer 压力。实测在 ring 容量内
的循环里反而更慢——非临时写不进 L1d，下次同 cell 的 push 还得走 L2。
放弃。

---

## 9. 如果重写一遍

按收益从高到低排：

第一版就用 ready flag 握手，别试 sleep。

第一版就 padding 128 B，别试 64 B。

第一版就开 -flto + -march=skylake-avx512，别让默认 SSE2 浪费一小时。

第一版就把 Scenario S 和 P 写出来，再写 A / B / C / D / E。S 给指令
成本基线，P 给跨核基线，A/B/E 才有参照系。

第一版就提供 `--quick` 选项跳过 A+B，A+B 跑一次 5 分钟，调试期间承
受不起。

整个项目大约 3 小时，其中 40 分钟卡在第 5 节那个 13 ms 鬼影。

---

## 10. 回头看

低延迟题的难点不在算法，在测量。测错就改不到点上（13 ms 鬼影是反
例）；测得太精会被噪声骗（pop p50 = 0 不是"免费"）；测得不全会漏关
键场景（只测 P 不测 A 就发现不了 cold cache 问题）。

下次接同类题，先花一小时把 bench harness 想透，再动 Ring 那一行。
