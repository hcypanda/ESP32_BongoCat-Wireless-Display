#include "tcp_server.h"
#include "globals.h"
#include "config.h"
#include "jpeg_decoder.h"
#include "pipeline.h"
#include "bc_rx.h"
#include <string.h>
#include <esp_task_wdt.h>   // 阶段 4：接收任务纳入看门狗

// =============================================================================
//  TCP 接收路径
//
//  【阶段 1】旧实现边收边扫 0xFFD9 判帧尾，三个缺陷会互相放大：
//    1) client.available() 返回的是整个 socket 积压量（WiFiClient.cpp:153），
//       一次 read 很可能把下一帧的帧头一起读进来；
//    2) EOI 只检查"本次读入后的最后 2 字节"，0xFFD9 落在中间就永远检测不到，
//       于是继续往后堆，直到某次 read 恰好停在帧边界 —— 期间全是垃圾帧；
//    3) recvIndex 涨到 MAX_JPG_SIZE 时 avail 被钳成 0，内层 while 变成
//       "不读、不写、不 yield" 的死循环；而 loop() 跑在 CPU1，
//       Task WDT 只检查 CPU0 的 IDLE 任务 → 看门狗不会重启，设备永久冻死。
//  改用 24 字节定长包头 + len 定界 + CRC32（见 protocol.h / bc_rx.cpp）：
//    · 收满一帧立刻停在帧尾，剩余字节进 carry，绝不吞帧；
//    · 包头任意位置可重新同步（靠 magic）；
//    · CRC 不符只丢这一帧，连接保留。
//
//  【阶段 2】整段接收逻辑搬进 tcpRxTask（CPU0），解码搬进 displayTask（CPU1）：
//    · 接收不再被解码阻塞，socket 能持续被抽干，端到端延迟抖动明显变小；
//    · 帧数据通过帧槽池 + readyQ / freeQ 交接，没有任何共享可写缓冲；
//    · 拿不到空帧槽时**不读 socket**，让 TCP 窗口自然反压发送端（不丢数据）。
//
//  所有权：client / tcpServer / s_rx / s_carry 只属于 tcpRxTask。
// =============================================================================

static bc_rx_t  s_rx;
static uint8_t  s_chunk[1460];   // 单次 read 缓冲（内部 DRAM；不放栈上，避免爆栈）
static uint8_t  s_carry[1600];   // 一帧在读入中途结束时，剩余字节暂存
static size_t   s_carryLen = 0;
static int      s_curSlot  = -1; // 当前正在写入的帧槽；-1 表示需要申请

static uint32_t s_lastSeq = 0;   // 上一帧序号，用于检测丢帧
static uint32_t s_badCrc  = 0;   // CRC 失败累计
static uint32_t s_seqGap  = 0;   // 序号跳变累计

static unsigned long s_lastClientDataTime = 0;
static unsigned long s_receiveStartTime   = 0;
static bool          s_receiving          = false;
static unsigned long s_lastAcceptAttempt  = 0;
static bool          s_lastClientConnected = false;

// 跨任务请求标志（只由 requestTcpRestart 写，tcpRxTask 读并清零）
static volatile bool s_restartReq = false;

// -----------------------------------------------------------------------------
//  内部状态管理（只允许 tcpRxTask 调用）
// -----------------------------------------------------------------------------
static void releaseCurrentSlot(void)
{
    if (s_curSlot >= 0) {
        slotRelease(s_curSlot);
        s_curSlot = -1;
    }
    s_rx.buf = nullptr;
}

static void resetRxState(void)
{
    s_rx.hdrGot = 0;
    s_rx.got    = 0;
    s_rx.cap    = MAX_JPG_SIZE;
    s_carryLen  = 0;
    s_lastSeq   = 0;
    s_receiving = false;
    s_lastClientDataTime = millis();
    releaseCurrentSlot();
}

static void closeClientAndReset(void)
{
    if (client) {
        client.stop();
        client = WiFiClient();
    }
    resetRxState();
}

static void restartServer(void)
{
    Serial.println("重启 TCP 服务器...");
    tcpServer.close();
    vTaskDelay(pdMS_TO_TICKS(100));
    tcpServer.begin();
    Serial.println("TCP 服务器已重启");
    s_lastAcceptAttempt = millis();
}

// -----------------------------------------------------------------------------
//  一帧收满：把帧槽交给 displayTask
// -----------------------------------------------------------------------------
static void onFrameComplete(void)
{
    // 【阶段 1 变更】旧实现这里会 client.write(0x01) 回一个 ACK，但 Python 端
    // 从来不读它：每帧 1 字节，约 2 小时后发送窗口填满，write() 会走
    // 10×1 s 重试（WiFiClient.cpp:394-402），表现为周期性卡顿。
    // 新的 seq 序号已经足够观测丢帧，这里不再发 ACK；
    // 需要链路保活时用 BC_PING（阶段 4）。

    frame_msg_t m;
    m.slot = s_curSlot;
    m.len  = s_rx.hdr.len;
    m.type = s_rx.hdr.type;
    m.x    = s_rx.hdr.x;
    m.y    = s_rx.hdr.y;
    m.w    = s_rx.hdr.w;
    m.h    = s_rx.hdr.h;
    m.seq  = s_rx.hdr.seq;

    if (framePublish(&m)) {
        s_curSlot = -1;              // 槽已交给显示任务，下一帧重新申请
        s_rx.buf  = nullptr;
    } else {
        // readyQ 满：丢这一帧，槽留着继续用（不必重新申请）
        Serial.println("[rx] 显示队列已满，丢弃本帧");
        s_rx.buf = slotPtr(s_curSlot);
    }
    s_receiving = false;
}

// -----------------------------------------------------------------------------
//  把一段字节喂给状态机；收满一帧就停（剩下的进 carry）
// -----------------------------------------------------------------------------
static void rxFeed(const uint8_t* p, size_t n)
{
    size_t off = 0;

    while (off < n) {
        // 需要接收目标：从帧槽池申请一个空槽
        if (s_curSlot < 0) {
            s_curSlot = slotAcquire(0);
            if (s_curSlot < 0) break;        // 没有空槽：本次不消费，交给调用方反压
            s_rx.buf = slotPtr(s_curSlot);
            s_rx.cap = MAX_JPG_SIZE;
        }

        size_t used = 0;
        int rc = bc_rx_feed(&s_rx, p + off, n - off, &used);
        off += used;

        if (rc == BC_RX_FRAME) {
            // 序号连续性检查：只影响调试输出，不影响数据流
            if (s_lastSeq && s_rx.hdr.seq != s_lastSeq + 1) {
                s_seqGap++;
                Serial.printf("[rx] 丢帧: seq %u -> %u (累计 %u)\n",
                              (unsigned)s_lastSeq, (unsigned)s_rx.hdr.seq,
                              (unsigned)s_seqGap);
            }
            s_lastSeq = s_rx.hdr.seq;
            onFrameComplete();
        } else if (rc == BC_RX_BADCRC) {
            s_badCrc++;
            Serial.printf("[rx] CRC 校验失败，丢弃本帧 (累计 %u)\n", (unsigned)s_badCrc);
        } else if (used == 0) {
            break;                      // 状态机没有进展，避免空转
        }
    }

    // 收满一帧后剩余的字节属于下一帧，必须留住 —— 旧实现就是在这里丢帧的。
    // 必须用 memmove：本函数也会被 s_carry 调用（p == s_carry），
    // 此时 src/dst 有重叠，memcpy 属未定义行为。
    if (off < n) {
        size_t rest = n - off;
        if (rest > sizeof(s_carry)) rest = sizeof(s_carry);
        memmove(s_carry, p + off, rest);
        s_carryLen = rest;
    }
}

// -----------------------------------------------------------------------------
//  tcpRxTask —— CPU0，独占 client / tcpServer
// -----------------------------------------------------------------------------
static void tcpRxTask(void* arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);          // 阶段 4：把接收任务也纳入 TWDT

    for (;;) {
        esp_task_wdt_reset();        // 每轮喂狗；client.read() 最长阻塞 3 s，在 5 s 超时内

        // 1) 处理外部（WiFi 重连）发来的重建请求
        if (s_restartReq) {
            s_restartReq = false;
            closeClientAndReset();
            restartServer();
        }

        // 2) 没有客户端就尝试接受
        if (!client || !client.connected()) {
            if (s_lastClientConnected) {
                // 客户端断开：恢复到等待页面（只显示一次）
                showWaitPage();
                s_lastClientConnected = false;
            }
            closeClientAndReset();

            client = tcpServer.accept();
            if (client && client.connected()) {
                Serial.println("新客户端已连接");
                client.setNoDelay(true);
                resetRxState();
                s_lastAcceptAttempt = millis();
                s_lastClientConnected = true;
            } else {
                if (client) {
                    client.stop();
                    client = WiFiClient();
                }
                if (millis() - s_lastAcceptAttempt > SERVER_RESTART_INTERVAL) {
                    Serial.println("长时间无新连接，重启 TCP 服务器");
                    restartServer();
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }

        // 3) 客户端超时
        if (millis() - s_lastClientDataTime > CLIENT_TIMEOUT) {
            Serial.println("客户端超时，断开连接");
            closeClientAndReset();
            restartServer();
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }

        // 4) 先消化上一轮遗留的字节（一帧在读入中途结束时剩下的那部分）
        if (s_carryLen) {
            size_t len = s_carryLen;
            s_carryLen = 0;
            rxFeed(s_carry, len);
        }

        // 5) carry 清空后才读 socket（没清空说明还取不到帧槽，别把数据读出来占内存）
        if (s_carryLen == 0 && client.available() > 0) {
            s_lastClientDataTime = millis();
            if (!s_receiving) {
                s_receiveStartTime = millis();
                s_receiving = true;
            }

            int avail = client.available();
            if (avail > (int)sizeof(s_chunk)) avail = (int)sizeof(s_chunk);

            int n = client.read(s_chunk, (size_t)avail);
            if (n <= 0) {
                Serial.println("read 异常，断开连接");
                closeClientAndReset();
                restartServer();
            } else {
                rxFeed(s_chunk, (size_t)n);
            }
        }

        // 6) 半帧卡住超时
        if (s_receiving && (millis() - s_receiveStartTime > RECEIVE_TIMEOUT)) {
            Serial.println("接收超时，重置连接");
            closeClientAndReset();
            restartServer();
        }

        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// -----------------------------------------------------------------------------
//  对外接口
// -----------------------------------------------------------------------------
void tcpServerInit(void)
{
    tcpServer.begin();
    s_lastAcceptAttempt = millis();
    resetRxState();
}

void tcpRxTaskStart(void)
{
    // 优先级 5：低于 WiFi(23)、高于 loopTask(1)。
    // 放 CPU0 与 lwIP 同核，数据一到就能被抽走，不因 CPU1 正在解码而积压。
    // 栈 6144：本任务只用静态缓冲，但断开时会调 showWaitPage()（含 String
    // 与字体渲染），留足余量。
    BaseType_t ok = xTaskCreatePinnedToCore(tcpRxTask, "tcp_rx", 6144,
                                            nullptr, 5, nullptr, 0);
    if (ok != pdPASS) {
        Serial.println("[rx] tcpRxTask 创建失败！");
    }
}

void requestTcpRestart(void)
{
    s_restartReq = true;
}
