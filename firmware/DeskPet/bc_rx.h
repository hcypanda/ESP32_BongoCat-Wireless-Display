#ifndef BC_RX_H
#define BC_RX_H

#include <stdint.h>
#include <stddef.h>
#include "protocol.h"

// 接收状态机返回码
#define BC_RX_MORE     0    // 还需更多数据
#define BC_RX_FRAME    1    // 完整收下一帧（CRC 通过）
#define BC_RX_BADCRC  (-1)  // 收完一帧但 CRC 不符 / 越界，调用方丢弃本帧

// 接收上下文。
// 生命周期内只被一个任务使用（阶段 2 起是 tcpRxTask），因此不需要加锁。
typedef struct {
    uint8_t *buf;      // 当前帧的写入目标（PSRAM 帧槽 / 双缓冲块）
    size_t   cap;      // buf 容量；包头的 len 超过它直接判为无效包头
    bc_hdr_t hdr;      // 正在解析的包头
    uint32_t got;      // 已写入的 payload 字节数
    uint32_t crc;      // 滚动 CRC32
    uint8_t  hdrGot;   // 已收包头字节数（0 = 正在找 magic）
} bc_rx_t;

// 复位状态机并绑定接收缓冲区。
void bcRxReset(bc_rx_t *r, uint8_t *buf, size_t cap);

// 喂一段字节。
//   p         本次到达的数据
//   n         数据长度
//   consumed  本函数实际吃掉的字节数；调用方用 off += consumed 继续处理剩余字节
//
// 返回 BC_RX_*。
//
// 关键语义：**收满一帧立刻返回，绝不越过帧尾继续消费**。
// 这正是旧 EOI 方案做不到的地方——旧方案一次 read 可能把下一帧的帧头一起吞掉。
int bc_rx_feed(bc_rx_t *r, const uint8_t *p, size_t n, size_t *consumed);

#endif // BC_RX_H
