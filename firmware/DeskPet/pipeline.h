#ifndef PIPELINE_H
#define PIPELINE_H

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include "protocol.h"

// =============================================================================
//  接收 / 显示流水线（阶段 2）
//
//  ┌──────────────┐   freeQ    ┌──────────────┐  readyQ  ┌───────────────┐
//  │  tcpRxTask   │ ─────────► │   帧槽池      │ ───────► │ displayTask   │
//  │   (CPU0)     │ ◄───────── │ (PSRAM x N)  │ ◄─────── │   (CPU1)      │
//  └──────────────┘            └──────────────┘          └───────────────┘
//       只碰 socket / 帧槽                                   只碰 jpeg / tft
//
//  所有权约定（违反会出难查的 bug）：
//    · client / tcpServer 只允许 tcpRxTask 访问
//    · jpeg / tft        只允许 displayTask 访问
//    · showState() 等画屏函数通过 tftMutex 串行化，任何任务都可以调
// =============================================================================

// 帧槽数量：3 个可以在"解码中"多缓冲一帧，抖动更小。
// 没有 PSRAM 时自动降级（内部 RAM 吃紧，实测只分配得下 2 个）。
#define FRAME_SLOTS_MAX 3

typedef struct {
    int      slot;      // 帧槽下标
    uint32_t len;       // 有效字节数
    uint8_t  type;      // BC_FULL / BC_TILE / ...
    uint16_t x, y, w, h;
    uint32_t seq;
} frame_msg_t;

// 分配帧槽、创建队列与互斥量。必须在 setup() 里、任何画屏操作之前调用。
bool pipelineInit(void);

// 启动 displayTask（CPU1）。建议在 tcpRxTaskStart() 之前调用。
void pipelineStart(void);

// ---- 帧槽 API（只允许 tcpRxTask 调用 slotAcquire/slotRelease）----
int      slotAcquire(TickType_t waitTicks);   // 拿不到返回 -1，调用方应放弃本次读取
void     slotRelease(int idx);
uint8_t* slotPtr(int idx);
int      slotCount(void);

// 把收满的一帧投递给 displayTask。队列满返回 false（调用方自行丢帧）。
bool framePublish(const frame_msg_t* m);

// ---- 显示互斥量 ----
void pipelineLock(void);
void pipelineUnlock(void);

// 统计
uint32_t pipelineFramesDone(void);
uint32_t pipelineFramesDropped(void);

#endif // PIPELINE_H
