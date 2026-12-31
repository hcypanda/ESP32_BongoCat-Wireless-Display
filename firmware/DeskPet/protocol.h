#ifndef BC_PROTOCOL_H
#define BC_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

// =============================================================================
//  BongoCat 投屏协议 v1
//
//  线上格式：
//      ┌────────────────┬───────────────────────────┐
//      │ 24 字节包头     │  payload（len 字节）        │
//      └────────────────┴───────────────────────────┘
//
//  设计动机（对应 CODE_REVIEW.md 第 3 章）：
//    1) Magic 两字节  → 任意位置可重新同步，半帧/脏数据之后不必重连；
//    2) len 定界      → 绝不靠扫描 EOI(0xFFD9) 判断帧尾，
//                       根治"一次 read 吞掉下一帧帧头"和"缓冲填满死循环"；
//    3) crc32         → 应用层拼接错位可判定，不会静默显示半张图；
//    4) seq           → 丢帧可观测（串口打印 gap，调试救命）；
//    5) type/x/y/w/h  → 为阶段 3 的脏矩形预留，不需要二次改协议。
//
//  字节序：全部小端（ESP32 与 x86/ARM64 PC 都是小端）。
//  结构体无隐式填充：2+1+1 + 2*4 + 4*3 = 24 字节。
//  与 Python 端 SMtool.py 的 struct.Struct('<2sBBHHHHIII') 逐字节对齐。
// =============================================================================

#define BC_MAGIC0   'B'
#define BC_MAGIC1   'C'
#define BC_VERSION  1
#define BC_HDR_SIZE 24

// 包类型
enum {
    BC_FULL  = 0,   // 全屏 JPEG，payload = jpeg 数据
    BC_TILE  = 1,   // 局部 JPEG，payload = jpeg 数据，位置由 x/y/w/h 给出（阶段 3）
    BC_SOLID = 2,   // 纯色填充（清残影），payload 为空，颜色值取 w（阶段 3）
    BC_PING  = 3,   // 心跳，payload 为空（阶段 4）
};

typedef struct {
    uint8_t  magic[2];   // 'B','C'
    uint8_t  ver;        // BC_VERSION
    uint8_t  type;       // enum 上面
    uint16_t x;          // 脏矩形左上角 X（BC_FULL/BC_PING 时为 0）
    uint16_t y;          // 脏矩形左上角 Y
    uint16_t w;          // 脏矩形宽
    uint16_t h;          // 脏矩形高
    uint32_t seq;        // 递增序号
    uint32_t len;        // payload 字节数（不含包头）
    uint32_t crc;        // payload 的 CRC32（多项式 0xEDB88320，初值/终值取反）
} bc_hdr_t;

// 编译期兜底：万一以后有人往结构体里加字段，这里直接编译失败，
// 而不是让 PC 端和 ESP32 端的包头悄悄错位（那会是极其难查的 bug）。
static_assert(sizeof(bc_hdr_t) == BC_HDR_SIZE, "bc_hdr_t 必须是 24 字节");

#endif // BC_PROTOCOL_H
