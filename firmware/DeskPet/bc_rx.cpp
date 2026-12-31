#include "bc_rx.h"
#include <string.h>

// =============================================================================
//  CRC32（多项式 0xEDB88320，与 zlib.crc32 一致）
//
//  用 16 项半字节表：比 256 项全表省 960 字节 flash，速度约为全表的 60%，
//  对 12 KB/帧、20 FPS（≈240 KB/s）完全够用（约 0.06 ms/帧 @240 MHz）。
//  初值 0xFFFFFFFF、终值取反，与 Python 的 zlib.crc32 输出完全相同。
// =============================================================================
static const uint32_t s_crcTab[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

static inline uint32_t crc_upd(uint32_t crc, uint8_t b)
{
    crc ^= b;
    crc = (crc >> 4) ^ s_crcTab[crc & 0x0F];
    crc = (crc >> 4) ^ s_crcTab[crc & 0x0F];
    return crc;
}

void bcRxReset(bc_rx_t *r, uint8_t *buf, size_t cap)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->buf = buf;
    r->cap = cap;
}

int bc_rx_feed(bc_rx_t *r, const uint8_t *p, size_t n, size_t *consumed)
{
    size_t i = 0;

    if (consumed) *consumed = 0;
    if (!r || !p || n == 0) return BC_RX_MORE;

    while (i < n) {
        // ------------------------------------------------------------------
        // 阶段 1：攒 24 字节包头
        // ------------------------------------------------------------------
        if (r->hdrGot < BC_HDR_SIZE) {
            // 重同步：包头首字节必须是 'B'，不是就跳过（半帧之后靠这一步自愈）
            while (i < n && r->hdrGot == 0 && p[i] != (uint8_t)BC_MAGIC0) i++;
            if (i >= n) break;

            ((uint8_t *)&r->hdr)[r->hdrGot++] = p[i++];
            if (r->hdrGot < BC_HDR_SIZE) continue;

            // 包头齐了，做健全性检查
            if (r->hdr.magic[1] != (uint8_t)BC_MAGIC1 ||
                r->hdr.ver != BC_VERSION ||
                (r->cap && (size_t)r->hdr.len > r->cap)) {
                // 包头非法。不要整块丢弃：已缓存的 24 字节里可能还藏着下一个
                // 包头的起点（典型情况：垃圾数据以 'B' 结尾，紧跟着真正的
                // 'B','C' 包头）。从第 2 个字节起找下一个 'B'，把剩余字节
                // 前移，重新开始攒头 —— 否则这一帧会被整个吞掉。
                uint8_t k = 1;
                uint8_t *hb = (uint8_t *)&r->hdr;
                while (k < r->hdrGot && hb[k] != (uint8_t)BC_MAGIC0) k++;
                if (k >= r->hdrGot) {
                    r->hdrGot = 0;
                } else {
                    uint8_t rem = (uint8_t)(r->hdrGot - k);   // k>=1 ⇒ rem<=23<24
                    memmove(hb, hb + k, rem);
                    r->hdrGot = rem;
                }
                continue;
            }

            if (r->hdr.len == 0) {      // 空载荷帧（BC_PING / BC_SOLID）：头即整帧
                r->hdrGot = 0;
                if (consumed) *consumed = i;
                // 空 payload 的 CRC32 是 0（0xFFFFFFFF ^ 0xFFFFFFFF）
                return (r->hdr.crc == 0) ? BC_RX_FRAME : BC_RX_BADCRC;
            }

            r->got = 0;
            r->crc = 0xFFFFFFFFu;
            continue;
        }

        // ------------------------------------------------------------------
        // 阶段 2：搬 payload
        // ------------------------------------------------------------------
        size_t take = (size_t)r->hdr.len - r->got;
        if (take > (n - i)) take = n - i;

        if (!r->buf || (r->got + take) > r->cap) {   // 防御：绝不允许写出边界
            r->hdrGot = 0;
            if (consumed) *consumed = i;
            return BC_RX_BADCRC;
        }

        memcpy(r->buf + r->got, p + i, take);
        for (size_t k = 0; k < take; ++k)
            r->crc = crc_upd(r->crc, p[i + k]);

        r->got += (uint32_t)take;
        i += take;

        if (r->got == r->hdr.len) {
            uint32_t finish = r->crc ^ 0xFFFFFFFFu;
            r->hdrGot = 0;                      // 为下一帧复位
            if (consumed) *consumed = i;        // 只消费到帧尾，剩下的留给调用方
            return (finish == r->hdr.crc) ? BC_RX_FRAME : BC_RX_BADCRC;
        }
    }

    if (consumed) *consumed = i;
    return BC_RX_MORE;
}
