# SPSC 无锁队列笔试题

## 目录结构

```
spsc/
├── src/
│   ├── spsc.hpp        SPSC 环形队列（header-only，180 行）
│   ├── msgs.hpp        10 种 Msg 结构体 + 152B Env envelope
│   ├── timer.hpp       rdtsc 自校准 + 统计
│   └── bench.cpp       6 个场景的 bench 入口
├── Makefile            release / debug / tsan / asm / remote
├── scripts/remote.py   远程登录脚本（pexpect 实现）
├── report/
│   ├── spsc_report_public.{md,pdf}   对外提交报告
│   ├── spsc_report_teaching.{md,pdf} 实现过程笔记
│   └── output.log      完整 bench 运行结果
└── 系统工程师笔试题-yangyang.pdf
```

## 构建

```bash
# 本机
make                       # arch=native, -O3 -flto
make debug=1               # -O0 -g
make tsan                  # ThreadSanitizer
make asm                   # 看 try_push / try_pop 内联结果

# 测试机 (i9-10980XE, Cascade Lake-X)
make arch=skylake-avx512
make remote                # scp + build + 绑核运行
```

## 测试机运行

```bash
# 远程测试机通过环境变量配置，详见 scripts/remote.py
export SPSC_REMOTE_HOST=<host> SPSC_REMOTE_PORT=<port> \
       SPSC_REMOTE_USER=<user> SPSC_REMOTE_PASS=<pass>
ssh -p "$SPSC_REMOTE_PORT" "$SPSC_REMOTE_USER@$SPSC_REMOTE_HOST"
source /opt/rh/devtoolset-9/enable    # GCC 9.3
cd ~/spsc2 && make arch=skylake-avx512
taskset -c 9-17 ./bin/spsc_bench       # 隔离 CPU 集
```

## 主要结果（i9-10980XE @ 3.0 GHz）

| 场景 | p50 |
|---|---:|
| 单线程 push | **3 ns** |
| 单线程 pop | **0 ns** （≤ rdtsc 噪声本底）|
| 单线程 push+pop round-trip | **11 ns** |
| 跨核 ping-pong (rate-matched) | **81 ns** |
| **题面场景 A (1 msg / 500 ms)** | **214 ns** ✓ |
| 一次性入队 600 | 1.5 µs（队列深度偏置）|

## 设计要点

- `spsc::Ring<T>` 用 per-cell sequence 状态机，**满 / 空判断完全不读
  对方 index**，跨核流量只在 cell 上发生
- `produced_` / `consumed_` 各占一条 128 B 缓存行（不是 64B，避开 Intel
  L2 spatial prefetcher 的邻行拉取）
- AVX-512 `__builtin_memcpy(152)` 拷 envelope，3 条 ZMM/XMM store 替代
  10 条 SSE2 store
- 长闲置场景的 cache 行驱逐用 throttled `prefetcht0` + 编译期模板分裂
  解决（A 场景 444 → 214 ns）

详细推导见 `report/spsc_report_public.pdf`，实现踩坑见
`report/spsc_report_teaching.pdf`。
