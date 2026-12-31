#include "pipeline.h"
#include "globals.h"
#include "config.h"
#include "jpeg_decoder.h"
#include <esp_timer.h>
#include <esp_task_wdt.h>

// =============================================================================
//  帧槽池 / 队列 / 显示任务
// =============================================================================

static uint8_t*          s_slots[FRAME_SLOTS_MAX];
static int               s_slotCount = 0;

static QueueHandle_t     s_freeQ     = nullptr;   // 元素类型: int（帧槽下标）
static QueueHandle_t     s_readyQ    = nullptr;   // 元素类型: frame_msg_t
static SemaphoreHandle_t s_tftMutex  = nullptr;

static volatile uint32_t s_framesDone    = 0;
static volatile uint32_t s_framesDropped = 0;

// -----------------------------------------------------------------------------
//  初始化：分配帧槽（优先 PSRAM）+ 创建队列与互斥量
// -----------------------------------------------------------------------------
bool pipelineInit(void)
{
    if (s_tftMutex == nullptr) {
        s_tftMutex = xSemaphoreCreateMutex();
        if (s_tftMutex == nullptr) return false;
    }

    const bool usePsram = psramFound();

    for (int i = 0; i < FRAME_SLOTS_MAX; ++i) {
        uint8_t* p = nullptr;
        if (usePsram) p = (uint8_t*)ps_malloc(MAX_JPG_SIZE);
        if (p == nullptr) p = (uint8_t*)malloc(MAX_JPG_SIZE);   // 没有 PSRAM 时退回内部 RAM
        if (p == nullptr) break;                                 // 分配不满就少用几个
        s_slots[s_slotCount++] = p;
    }

    if (s_slotCount < 2) {
        Serial.printf("[pipe] 帧槽只分配到 %d 个，至少需要 2 个\n", s_slotCount);
        return false;
    }

    s_freeQ  = xQueueCreate((UBaseType_t)s_slotCount, sizeof(int));
    s_readyQ = xQueueCreate((UBaseType_t)s_slotCount, sizeof(frame_msg_t));
    if (s_freeQ == nullptr || s_readyQ == nullptr) {
        Serial.println("[pipe] 队列创建失败");
        return false;
    }

    for (int i = 0; i < s_slotCount; ++i) {
        int idx = i;
        xQueueSend(s_freeQ, &idx, 0);
    }

    Serial.printf("[pipe] 帧槽 %d × %u B（%s），readyQ 深度 %d\n",
                  s_slotCount, (unsigned)MAX_JPG_SIZE,
                  usePsram ? "PSRAM" : "内部RAM", s_slotCount);
    return true;
}

// -----------------------------------------------------------------------------
//  帧槽 API
// -----------------------------------------------------------------------------
int slotAcquire(TickType_t waitTicks)
{
    int idx = -1;
    if (s_freeQ == nullptr) return -1;
    if (xQueueReceive(s_freeQ, &idx, waitTicks) != pdTRUE) return -1;
    return idx;
}

void slotRelease(int idx)
{
    if (idx < 0 || idx >= s_slotCount || s_freeQ == nullptr) return;
    xQueueSend(s_freeQ, &idx, 0);
}

uint8_t* slotPtr(int idx)
{
    if (idx < 0 || idx >= s_slotCount) return nullptr;
    return s_slots[idx];
}

int slotCount(void) { return s_slotCount; }

bool framePublish(const frame_msg_t* m)
{
    if (s_readyQ == nullptr || m == nullptr) return false;
    if (xQueueSend(s_readyQ, m, 0) != pdTRUE) {
        s_framesDropped++;
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
//  显示互斥量
//  只有它可以串行化 tft 访问。注意：必须在持有者内部保证不会长时间阻塞
//  （displayTask 持有期间只做解码 + 推屏，≤ 一帧时间）。
// -----------------------------------------------------------------------------
void pipelineLock(void)
{
    if (s_tftMutex) xSemaphoreTake(s_tftMutex, portMAX_DELAY);
}

void pipelineUnlock(void)
{
    if (s_tftMutex) xSemaphoreGive(s_tftMutex);
}

uint32_t pipelineFramesDone(void)    { return s_framesDone; }
uint32_t pipelineFramesDropped(void) { return s_framesDropped; }

// -----------------------------------------------------------------------------
//  displayTask —— CPU1，独占 jpeg 与 tft
//
//  每解码一帧打印一次统计（1 秒窗口）：FPS / 单帧耗时 / 累计 / 丢弃。
//  单帧耗时 = 解码 + 推屏整段（因为 tft.endWrite() 里的 DMA_BUSY_CHECK
//  会把最后一笔 DMA 等完，所以这个数字是诚实的端到端耗时）。
// -----------------------------------------------------------------------------
static void displayTask(void* arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);          // 阶段 4：显示任务也纳入 TWDT

    frame_msg_t m;

    // 【阶段 4 收尾】性能日志默认关闭（config.h 的 PERF_LOG）。
    // 关掉后这里的计时和统计整段不编译，displayTask 循环里只剩队列收发与解码推屏。
#if PERF_LOG
    uint32_t winStart = millis();
    uint32_t winCount = 0;
    uint64_t winUs    = 0;
    uint32_t winFull  = 0;
    uint32_t winTile  = 0;
#endif

    for (;;) {
        // 用**带超时**的接收，不能用 portMAX_DELAY：
        // TWDT 判的是"这个任务多久没调用 esp_task_wdt_reset()"，与它是不是阻塞无关。
        // 前端没连、画面静止时队列会一直空着，portMAX_DELAY 会让任务 5 s 后
        // 被看门狗判超时重启 —— 纯误杀。这里 200 ms 轮询，超时也喂一口。
        if (xQueueReceive(s_readyQ, &m, pdMS_TO_TICKS(200)) != pdTRUE) {
            esp_task_wdt_reset();
            continue;
        }

#if PERF_LOG
        const int64_t t0 = esp_timer_get_time();
#endif

        pipelineLock();
        bool ok;
        switch (m.type) {
        case BC_TILE:
            // 阶段 3：只重绘这一块，SPI 传输量按面积等比例下降
            ok = decodeJPEGAt(slotPtr(m.slot), m.len, m.x, m.y);
#if PERF_LOG
            winTile++;
#endif
            break;
        case BC_FULL:
        default:
            ok = decodeJPEGAt(slotPtr(m.slot), m.len, 0, 0);
#if PERF_LOG
            winFull++;
#endif
            break;
        }
        pipelineUnlock();

#if PERF_LOG
        const int64_t dt = esp_timer_get_time() - t0;
#endif

        slotRelease(m.slot);            // 槽立刻还回去，尽快恢复接收能力
        esp_task_wdt_reset();           // 每处理完一帧喂一口狗

        if (ok) {
            s_framesDone++;
#if PERF_LOG
            winCount++;
            winUs += (uint64_t)dt;
#endif
        }

#if PERF_LOG
        const uint32_t now = millis();
        if ((uint32_t)(now - winStart) >= 1000) {
            const float span = (float)(now - winStart);
            const float fps  = winCount ? (winCount * 1000.0f / span) : 0.0f;
            const float ms   = winCount ? ((float)winUs / 1000.0f / (float)winCount) : 0.0f;
            Serial.printf("[perf] %.1f FPS  平均 %.1f ms/帧  累计 %u (全帧 %u / 瓦片 %u)  丢弃 %u\n",
                          fps, ms, (unsigned)s_framesDone,
                          (unsigned)winFull, (unsigned)winTile,
                          (unsigned)s_framesDropped);
            winStart = now;
            winCount = 0;
            winUs    = 0;
            winFull  = 0;
            winTile  = 0;
        }
#endif
    }
}

void pipelineStart(void)
{
    // 优先级 6 > loopTask(1)：readyQ 里有帧就立刻抢占去画。
    // 栈 8192：JPEGDEC 的 DecodeJPEG() 局部变量很多，给足余量（Arduino 的
    // loopTask 默认也是 8192，JPEGDEC 的官方示例就跑在这个栈上）。
    BaseType_t ok = xTaskCreatePinnedToCore(displayTask, "display", 8192,
                                            nullptr, 6, nullptr, 1);
    if (ok != pdPASS) {
        Serial.println("[pipe] displayTask 创建失败！");
    }
}
