// msgs.hpp — 10 个 msg 结构体 + 152B type-erased envelope
// 题面直接给的字段大小，没什么可发挥的
#pragma once
#include "spsc.hpp"

namespace spsc {

struct Msg1  { char data[80];  };
struct Msg2  { char data[120]; };
struct Msg3  { char data[96];  };
struct Msg4  { char data[128]; };
struct Msg5  { char data[64];  };
struct Msg6  { char data[140]; };   // 最大那个
struct Msg7  { char data[88];  };
struct Msg8  { char data[104]; };
struct Msg9  { char data[72];  };
struct Msg10 { char data[132]; };

constexpr u64 MAX_PAYLOAD = 140;

// 类型 tag，按题面 1..10 顺序排，方便表查找。
enum Tag : u32 {
    T1 = 0, T2, T3, T4, T5, T6, T7, T8, T9, T10, T_COUNT
};

// 不同 msg 的实际 size，bench 处理时拿来限制 memcpy 长度。
static inline u64 sz_of(Tag t) {
    static const u64 tbl[] = {80, 120, 96, 128, 64, 140, 88, 104, 72, 132};
    return t < T_COUNT ? tbl[t] : 0;
}

// 152 字节的 envelope：
//   4B tag + 4B pad + 140B payload = 152B
//
// 为啥加 4B 显式 pad？让 data[] 落在 8B 对齐处，AVX-512 store 走 aligned
// 路径，不会跨 cache line。少了 ~1 cycle。
struct alignas(8) Env {
    Tag  tag;
    u32  _pad;
    char data[MAX_PAYLOAD];

    Env() : tag(T1), _pad(0) {}
};
static_assert(sizeof(Env) == 152, "Env 必须是 152B，前后字段动过的话留意");

// xorshift32 —— bench 用，做点伪随机的 payload 而已，不在意分布。
static inline u32 xs32(u32 s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}
static inline void fill_random(char* p, u64 n, u32 seed) {
    for(u64 i = 0; i < n; ++i) {
        seed = xs32(seed);
        p[i] = (char)(seed & 0xff);
    }
}

// 生成 N 条 envelope，10 种类型轮流，payload 用 xorshift 填随机
static inline void gen_msgs(Env* out, u64 n, u32 seed = 0x12345u) {
    for(u64 i = 0; i < n; ++i) {
        Tag t = (Tag)(seed % 10);
        out[i].tag = t;
        out[i]._pad = 0;
        fill_random(out[i].data, sz_of(t), seed);
        seed = xs32(seed);
    }
}

// 防 dead-store elim
static inline u64 checksum(const Env& e, u64 acc) {
    const char* p = e.data;
    u64 n = sz_of(e.tag);
    for(u64 i = 0; i < n; ++i) acc = (acc * 31u) ^ (u8)p[i];
    return acc ^ (u64)e.tag;
}

} // namespace spsc
