#ifndef JPEG_DECODER_H
#define JPEG_DECODER_H

#include <Arduino.h>
#include <TFT_eSPI.h>

// 初始化解码器
void jpegDecoderInit();

// 解码整帧 JPEG 并显示（左上角对齐 0,0）。
// 返回 true 表示解码成功并已推屏。
// 只允许 displayTask 调用；tft/jpeg 的互斥由 pipeline 的 tftMutex 负责。
bool decodeJPEG(uint8_t* data, size_t size);

// 解码一块 JPEG 并画到 (x, y) —— 阶段 3 的脏矩形走这里。
// 瓦片的宽高应为 16 的倍数（4:2:0 的 MCU 是 16×16），
// 这样 drawMCUs 能走"整块连续"的快路径。
bool decodeJPEGAt(uint8_t* data, size_t size, int x, int y);

#endif
