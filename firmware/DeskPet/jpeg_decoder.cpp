#include "jpeg_decoder.h"
#include "globals.h"
#include "config.h"

// =============================================================================
//  JPEG 解码 + SPI DMA 推屏（阶段 2）
//
//  改动要点：
//    1) pushPixels() → pushPixelsDMA()：CPU 不再忙等 SPI，可以在搬第 N 块像素
//       的同时去解码第 N+1 块（TFT_eSPI_ESP32.c:371-415 是忙等版，
//       619-643 才是真正的 DMA 版）。
//    2) 宽度用 iWidthUsed 而不是 iWidth：iWidth 是 MCU 对齐后的填充宽度，
//       右边被裁剪时用它会多推填充像素、并且和 setAddrWindow 的窗口宽度对不上。
//    3) setAddrWindow 之前显式 dmaWait()：TFT_eSPI 的 begin_tft_write() 不做
//       DMA 等待，SPI_BUSY_CHECK 只等 CPU 发起的 SPI_USR
//       （TFT_eSPI_ESP32.h:129/131），等不到 DMA 引擎。若不等，CASET/RASET
//       会插进上一笔 DMA 的像素流中间 —— 表现为偶发花屏/竖线。
//       库自己的 pushImageDMA() 用的也是 "dmaWait → setAddrWindow → queue"。
// =============================================================================

// JPEGDEC 绘制回调。只会在 displayTask 里被调用（tft 由 pipeline 互斥量保护）。
static int drawMCUs(JPEGDRAW *pDraw)
{
    if (pDraw->y >= tft.height()) return 0;      // 整块在屏外，停止解码

    const int w      = pDraw->iWidthUsed;        // 有效宽度（不是 iWidth！）
    const int h      = pDraw->iHeight;
    const int stride = pDraw->iWidth;            // 源缓冲行跨度（MCU 对齐后的填充宽度）
    if (w <= 0 || h <= 0) return 1;

    // 等上一块 DMA 落地，再发窗口命令（顺序不能反，见文件头注释 3）
    tft.dmaWait();

    tft.setAddrWindow(pDraw->x, pDraw->y, w, h);

    if (w == stride) {
        // 常规情况（宽高均 16 对齐）：整块连续，一笔 DMA 走完
        tft.pushPixelsDMA((uint16_t *)pDraw->pPixels, (uint32_t)w * h);
    } else {
        // 右边缘被裁剪：源数据每行有填充，必须逐行推
        const uint16_t *src = (const uint16_t *)pDraw->pPixels;
        for (int row = 0; row < h; ++row) {
            tft.dmaWait();
            tft.pushPixelsDMA((uint16_t *)src, (uint32_t)w);
            src += stride;
        }
    }
    return 1;
}

void jpegDecoderInit() {
    // 不需要额外初始化
}

bool decodeJPEGAt(uint8_t* data, size_t size, int x, int y)
{
    if (data == nullptr || size == 0) return false;

    if (!jpeg.openRAM(data, (int)size, drawMCUs)) {
        // 打开失败通常意味着这一帧本身就是坏的（半帧 / 非 JPEG）
        Serial.printf("[jpeg] openRAM 失败, err=%d, size=%u\n",
                      jpeg.getLastError(), (unsigned)size);
        return false;
    }

    jpeg.setPixelType(RGB565_BIG_ENDIAN);   // 与 tft.setSwapBytes(false) 配对

    tft.startWrite();
    // x/y 是画布偏移：全帧传 0,0，脏矩形瓦片传瓦片左上角
    bool ok = jpeg.decode(x, y, JPEG_USES_DMA);
    tft.endWrite();                         // 内部 DMA_BUSY_CHECK，会等完最后一笔

    jpeg.close();

    // 帧率统计已移到 pipeline.cpp 的 displayTask（能同时算出丢帧与单帧耗时）
    return ok;
}

bool decodeJPEG(uint8_t* data, size_t size)
{
    return decodeJPEGAt(data, size, 0, 0);
}
