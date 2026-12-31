# BongoCat 无线投屏 · 深度 Code Review

审查对象：`DeskPet/v9_Better/`（当前版本）+ `Python/SMtool.py`（本地桥接端）
依赖核对：`libraries/TFT_eSPI` (2.5.43)、`libraries/JPEGDEC` (1.8.4)、`arduino-esp32 2.0.9` 核心源码

> 所有结论都标注了 `文件:行号`，可以直接跳过去对照。凡是涉及库内部行为的判断，都读了库的 .c/.cpp 实现，不是靠文档猜的。

---

## 0. 结论摘要（按性价比排序）

| 优先级 | 问题 | 位置 | 预期收益 |
|:---:|---|---|---|
| **P0** | 你现在**根本没有用到 SPI DMA**：`pushPixels()` 是 CPU 轮询 `SPI_USR` 的阻塞写 | `jpeg_decoder.cpp:9` + `TFT_eSPI_ESP32.c:371-415` | 换 `pushPixelsDMA()` 省 ~11.5 ms/帧 |
| **P0** | `JPEG_USES_DMA` 却配阻塞写 → 回调数量**翻倍**（30→60 次/帧），纯亏 | `jpeg_decoder.cpp:21` + `jpeg.inl:5070-5073` | 去掉或配对使用 DMA |
| **P0** | EOI 帧边界检测只查"最后 2 字节"+ 无长度头 → 必然过读吞掉下一帧头部；最坏走进死循环**永久卡死**（看门狗不覆盖 CPU1） | `tcp_server.cpp:94-122`、`108` | 协议头 + 长度定界 |
| **P0** | Python 端每帧从磁盘 `Image.open()` + `LANCZOS` 重采样按键图 | `SMtool.py:187-199` | 单帧 3-10 ms → <0.5 ms |
| **P0** | 断网重连失败一次就 `clearWiFiCredentials()` 抹掉用户 WiFi | `v9_Better.ino:171-175` | 路由器重启不再丢配置 |
| **P1** | Python 在 asyncio 事件循环里做阻塞 `sendall`（超时 3s） | `SMtool.py:88` | 消除整条链路的周期性卡顿 |
| **P1** | 双核任务分离：可行，且是解除"接收/解码互锁"的唯一办法 | `v9_Better.ino:133-157` | 吞吐 ~19 → ~25 FPS |
| **P1** | `drawMCUs` 用 `iWidth` 而不是 `iWidthUsed` | `jpeg_decoder.cpp:8-9` | 非 16 对齐图像会花屏/回绕 |
| **P1** | 脏矩形差分：**难度中低，收益最大**（MCU 数 225 → 32） | 新增 | 带宽 -75%，解码 -85% |
| **P2** | SPI 跑 80 MHz（ST7789 数据手册上限约 62.5 MHz），无余量 | `User_Setup.h:366` | 稳定性 |
| **P2** | `TFT_HEIGHT` 未定义 → `tft.height()` 返回 320 而非 240 | `User_Setup.h:84-93` | 消除死代码/误判 |
| **P2** | AP 配网不是真正的 Captive Portal（无 DNS 劫持、404 不跳转） | `wifi_manager.cpp:316-344` | 手机自动弹窗 |
| **P2** | mDNS 重连后不再重启，`bongocat.local` 失效 | `v9_Better.ino:121` | 免手输 IP |

---

## 1. 先对齐事实（这些是后面所有结论的地基）

| 事实 | 证据 |
|---|---|
| arduino-esp32 **2.0.9**，FreeRTOS 双核，`loop()` 跑在 **CPU1** | `%LOCALAPPDATA%\Arduino15\packages\esp32\hardware\esp32\2.0.9` |
| Task WDT：5 s、**会 panic 重启**、**只检查 CPU0 的 IDLE 任务**；CPU1 的 IDLE 不检查 | `sdkconfig`: `CONFIG_ESP_TASK_WDT_PANIC=y`、`TIMEOUT_S=5`、`CHECK_IDLE_TASK_CPU0=y`，`CPU1 is not set` |
| `WiFiClient::setNoDelay()` 就是 `setsockopt(TCP_NODELAY)` | `WiFiClient.cpp:351-355` |
| `WiFiClient::available()` = `_fill-_pos + FIONREAD`，返回**整个 socket 积压量**，不是 1436 字节的环形缓冲 | `WiFiClient.cpp:153-154` |
| `WiFiClient::write()` 失败时会 select 重试 10 次，单次 select 超时 **1 000 000 µs** | `WiFiClient.cpp:27-28`、`394-402` |
| `TFT_eSPI::pushPixels()` 在 ESP32 SPI 上写 `SPI_Wx_REG` 并**忙等** `SPI_USR`，无 DMA | `TFT_eSPI_ESP32.c:371-415` |
| `TFT_eSPI::pushPixelsDMA()` 才走 `spi_device_queue_trans`，队即返回 | `TFT_eSPI_ESP32.c:619-643` |
| `setAddrWindow()` 内部 `begin_tft_write()` → `DMA_BUSY_CHECK`（= `dmaWait`），所以"先设窗再排 DMA"是安全的 | `TFT_eSPI.cpp:3345-3352`、`TFT_eSPI_ESP32.c:121-123` |
| JPEGDEC `MAX_BUFFERED_PIXELS = 2048`（像素） | `JPEGDEC.h:64` |
| `JPEG_USES_DMA` 的语义是"**把像素缓冲劈成两半做乒乓**"，不是"帮你调 DMA" | `jpeg.inl:5070-5073`、`5323` |
| `setCropArea()` **不会**跳过 IDCT，只跳过写像素 → 裁块优化的收益远小于在 PC 端裁剪 | `jpeg.inl:5143-5155`（IDCT 未受 `iSkipMask` 保护） |
| ST7789 默认 `TFT_HEIGHT 320`（`TFT_HEIGHT` 没定义时） | `TFT_Drivers/ST7789_Defines.h:3-8` |
| `DNSServer` 库随核心提供（Captive Portal 可用） | `libraries/DNSServer/src/DNSServer.h` |

### 当前耗时账（240×240、RGB565）

```
一帧像素            = 240 × 240 × 2 = 115 200 B
SPI @80 MHz         = 115 200 × 8 / 80e6 = 11.5 ms（理论下限）
实测整体            = 1000/19 ≈ 52.6 ms/帧（README 自述 19 FPS）
→ 反推 JPEG 解码    ≈ 52.6 - 11.5 - 接收(2~5) ≈ 35 ms
```

**结论：解码是主要瓶颈（~67%），SPI 占 ~22%，两个都能砍，砍法不同。**

---

## 2. 模块一：ESP32 内存与性能压榨

### 2.1 【P0】你以为开了 DMA，其实一次都没用上

```cpp
// jpeg_decoder.cpp:6-11
int drawMCUs(JPEGDRAW *pDraw) {
    if (pDraw->y >= tft.height()) return 0;
    tft.setAddrWindow(pDraw->x, pDraw->y, pDraw->iWidth, pDraw->iHeight);
    tft.pushPixels((uint16_t*)pDraw->pPixels, pDraw->iWidth * pDraw->iHeight);
    return 1;
}
```

`setup()` 里调了 `tft.initDMA()`（`v9_Better.ino:86`），`User_Setup.h` 也开了 `ESP32_DMA`，但**回调里用的是 `pushPixels()`**。翻库源码：

```c
// TFT_eSPI_ESP32.c:371-415  —— 这是纯 CPU 写 + 忙等
void TFT_eSPI::pushPixels(const void* data_in, uint32_t len){
  ...
  while (len > 31) {
    while (READ_PERI_REG(SPI_CMD_REG(SPI_PORT)) & SPI_USR);   // ← 忙等
    WRITE_PERI_REG(SPI_W0_REG(SPI_PORT), *data++);            // 一次搬 32 bit
    ... ×16
    SET_PERI_REG_MASK(SPI_CMD_REG(SPI_PORT), SPI_USR);
    len -= 32;
  }
  while (READ_PERI_REG(SPI_CMD_REG(SPI_PORT)) & SPI_USR);      // ← 忙等
}
```

真实走 DMA 的是另一个函数：

```c
// TFT_eSPI_ESP32.c:619-643
void TFT_eSPI::pushPixelsDMA(uint16_t* image, uint32_t len) {
  dmaWait();                       // 只等"上一笔"，不等本笔
  ...
  spi_device_queue_trans(dmaHAL, &trans, portMAX_DELAY);  // 排进队列立即返回
  spiBusyCheck++;
}
```

**为什么要改**：`pushPixels` 让 CPU 在这 11.5 ms 里 100% 空转，什么也干不了。改成 `pushPixelsDMA` 后，CPU 可以在 SPI 搬运第 N 块的同时去解码第 N+1 块——这是**白送的 10 ms 左右**，占总预算的 20%。

### 2.2 【P0】`JPEG_USES_DMA` 目前是个负优化

```cpp
// jpeg_decoder.cpp:21
jpeg.decode(0, 0, JPEG_USES_DMA);
```

`JPEG_USES_DMA` 在 JPEGDEC 里根本不是"启用 DMA"，而是"我把输出缓冲切成两半，你（回调）拿去异步发，发的时候我要写另一半"：

```c
// jpeg.inl:5066-5073
if (iMCUCount > cx) iMCUCount = cx;
if (iMCUCount > pJPEG->iMaxMCUs) { iMCUCount = pJPEG->iMaxMCUs; }
else if (pJPEG->iOptions & JPEG_USES_DMA) {
    iMCUCount /= 2;                          // ← 每块宽度减半
    iDMASize = MAX_BUFFERED_PIXELS / 2;
}
```

算一下你的实际情况（4:2:0，MCU=16×16，`MAX_BUFFERED_PIXELS=2048`）：

| 选项 | iMCUCount | 每块宽度 | 每行回调数 | 整帧回调数 |
|---|---|---|---|---|
| 带 `JPEG_USES_DMA`（现状） | 2048/256=8 → /2=**4** | 64 px | 15/4 → **4** | 15×4 = **60** |
| 不带 | **8** | 128 px | **2**（128+112） | 15×2 = **30** |

**60 次 `setAddrWindow` + 60 笔 SPI 事务，而一点 DMA 都没换来。** 每次 `setAddrWindow` 都要发 CASET/RASET/RAMWR 三条命令（约 20 字节 + 3 次 DC 翻转），30 次额外调用 ≈ 关键路径上白扔 1-2 ms。

**结论**：要么把 `drawMCUs` 改成真 DMA（推荐，见 2.8），要么把 `JPEG_USES_DMA` 去掉。**不能像现在这样"半开"**。

### 2.3 【P1】`drawMCUs` 用错了宽度：`iWidth` ≠ `iWidthUsed`

`JPEGDRAW` 里有两个宽度（`JPEGDEC.h:143-151`）：

- `iWidth`：**MCU 对齐后的填充宽度**（也就是源缓冲区的行跨度 stride）
- `iWidthUsed`：**实际有效宽度**（右边边缘裁剪后的值）

你的图正好 240 = 15×16，完美对齐，所以现在 `iWidth == iWidthUsed`，看起来没问题。但只要哪天：
- 在 Python 端把画布改成 230、250 等非 16 倍数；
- 或者切到脏矩形只发 120×60 的小块（见第 5 节，120 会被填充成 128）；

就会把填充区的垃圾像素一起推上屏，同时 `setAddrWindow` 的窗口宽度和图元数据对不上，触摸/驱动会把像素**回绕到下一行**，表现为右侧一条竖线撕裂。

### 2.4 【P2】SPI 80 MHz：能跑，但没有余量

```c
// User_Setup.h:366
#define SPI_FREQUENCY  80000000
```

- ST7789 数据手册的写周期上限通常按 ~62.5 MHz 标（`tSCYCW` 量级），80 MHz 属于超规格使用。
- 80 MHz 相比 62.5 MHz 只省 **2.9 ms/帧**（11.5 → 14.7 ms），这在你 52.6 ms 的预算里是 5.5%，却把显示链路的稳定性押在杜邦线的信号完整性上。
- 更要命的是：**SPI 出现偶发花屏时很难和 JPEG 解码错误区分**，排查成本很高。

**建议**：先用满屏纯色（红/绿/蓝/白）做一次 5 分钟稳定性测试；有任何一个像素错位，退回 `40000000` 或 `62500000`。省下的 3 ms 用 2.1 的 DMA 和 5 的脏矩形来补，性价比高得多。

### 2.5 【P2】`tft.height()` 其实是 320，不是 240

```c
// User_Setup.h:84-93 —— 全部是注释
// #define TFT_WIDTH  240
// #define TFT_HEIGHT 240 // GC9A01 240 x 240
```

`ST7789_Defines.h:3-8` 的默认值是 **240×320**。所以：

```cpp
if (pDraw->y >= tft.height()) return 0;   // tft.height()==320，永远不成立 → 死代码
```

同时 `config.h:19-20` 里 `DISPLAY_HEIGHT 240` 和真实面板不一致。如果面板实际是 240×320，图只占上面 240 行，`showState()` 把图标画在 y=100..220 也没问题；但如果面板真是 240×240 的 GC9A01，`ST7789_DRIVER` 这个驱动就选错了（GC9A01 需要 `#define GC9A01_DRIVER`），颜色/偏移都会不对。

**动作**：确认面板型号后二选一，把 `TFT_WIDTH/TFT_HEIGHT` 明确写出来，不要依赖默认值。

### 2.6 【P2】双缓冲 50 KB × 2：超配了 4 倍

```c
// config.h:16
#define MAX_JPG_SIZE  (50 * 1024)
// v9_Better.ino:95-96
bufferA = (uint8_t*)ps_malloc(MAX_JPG_SIZE);
bufferB = (uint8_t*)ps_malloc(MAX_JPG_SIZE);
```

240×240 q70 实测约 **9-12 KB**。50 KB 意味着单帧可以被撑到 4 倍还没被截断——这看似"安全"，实际上是**掩盖了 2.3 节那个 50 KB 溢出死循环的触发条件**（缓冲越大，越晚才撞上 `avail==0`）。

**建议**：`MAX_JPG_SIZE` 降到 `20*1024`，并且在协议头里带 `len`，超长帧**主动丢弃并计数**，而不是靠缓冲填满来兜底。

顺带：`bufferA/B` 在 PSRAM 是对的（JPEG 源数据顺序读，缓存友好）；但 **JPEGDEC 的输出像素缓冲 `usPixels` 在 `jpeg` 对象里，是 .bss → 内部 DRAM**——这点很关键，因为 **SPI DMA 只能从内部 DRAM 取数据，PSRAM 不行**。所以 2.1 的 `pushPixelsDMA` 方案不需要你额外搬内存，天然成立。

### 2.7 【P1】双核任务分离：可行性结论 —— **高度可行，且有明确边界**

**可行性判断**

| 关注点 | 结论 |
|---|---|
| 硬件 | ESP32 双核，`loop()` 在 CPU1，WiFi/lwIP 在 CPU0 → 天然两个核 |
| 内存 | 2-3 个帧槽 × 20 KB PSRAM，完全够 |
| 库的线程安全 | `JPEGDEC` 实例必须**单任务独占**（它是 ~17.5 KB 的可变状态机）；`TFT_eSPI` 的 SPI 必须**单任务独占**（非线程安全） |
| 最大风险 | `showState()` / `showWiFiSuccess()` / `showWaitPage()` 在 loop 和 setup 里到处直接画屏 → 拆任务后必须改成"投递消息给显示任务" |

**收益从哪来**：现状是 `接收 → 解码 → 推屏` 串行，解码那 35 ms 里 socket 只能由 lwIP 缓冲，缓冲满了就反压发送端（Python 的 `sendall` 卡住），于是端到端延迟抖动、甚至触发 `CLIENT_TIMEOUT`（3 s）。拆开后接收任务可以持续抽干 socket，把帧丢进队列；显示任务慢慢消化。**吞吐提升 ≈ 把"接收"这一段完全藏进"解码"里，约 +3-5 ms/帧。**

**不要指望它提升解码速度**——解码还是那个解码。真正的解码提速靠第 5 节的脏矩形。

**任务划分建议**

```
CPU0  core  idf 优先级：WiFi=23 > tcp_rx=5
├─ wifi/lwip（核心自带）
└─ tcp_rx 任务（prio 5, stack 4096）
     accept / 读 socket / 解析协议头 / 填帧槽 / 塞进 readyQ
     ⚠ 只碰 socket 与 PSRAM 帧槽，绝不碰 tft、绝不碰 jpeg

CPU1  core  idf 优先级：display=6 > loopTask(Arduino)=1
├─ display 任务（prio 6, stack 8192）
     readyQ → jpeg.decode → tft.pushPixelsDMA → 归还帧槽
     ⚠ 独占 tft 与 jpeg 两个对象
└─ loop 任务（保持 Arduino 默认）
     只做 BOOT 按键、喂狗、WiFi 状态机；画屏一律 uiPost()
```

**关键点（容易踩的）**

1. **帧槽用"池 + 两个队列"**，不要用环形缓冲区+互斥锁。环形缓冲在"帧不是固定长度"时有覆盖风险，帧槽池天然解决。
2. **接收任务在拿不到空槽时必须丢帧而不是阻塞**，否则 socket 会被反压，lwIP 窗口关闭，Python 端 `sendall` 卡 3 s。
3. **显示任务启动后，`startAPMode()` 里的 `while(true)` 必须挪走**——它现在在 `setup()` 里永久阻塞（`wifi_manager.cpp:336-343`），任务根本起不来。
4. 给显示任务挂 `esp_task_wdt_add(NULL)`，让"卡死"变成"5 s 后自动重启"（详见 6.2）。

### 2.8 替换代码：`jpeg_decoder.cpp` 全文

```cpp
#include "jpeg_decoder.h"
#include "globals.h"
#include "config.h"

// 单任务独占：只允许 displayTask 调用本文件任何函数
static int drawMCUs(JPEGDRAW *pDraw)
{
    if (pDraw->y >= tft.height()) return 0;          // 整块在屏外，停止解码

    const int w    = pDraw->iWidthUsed;              // 有效宽度（不是 iWidth！）
    const int h    = pDraw->iHeight;
    const int stride = pDraw->iWidth;                // 源缓冲行跨度
    if (w <= 0 || h <= 0) return 1;

    tft.setAddrWindow(pDraw->x, pDraw->y, w, h);     // 内部会 dmaWait()，顺序安全

    if (w == stride) {
        // 常规情况（宽高均 16 对齐）：整块连续，一笔 DMA 走完
        tft.pushPixelsDMA((uint16_t *)pDraw->pPixels, (uint32_t)w * h);
    } else {
        // 右边缘被裁剪：源数据有填充，必须逐行推
        const uint16_t *src = (uint16_t *)pDraw->pPixels;
        for (int row = 0; row < h; ++row) {
            tft.pushPixelsDMA((uint16_t *)src, (uint32_t)w);
            src += stride;
        }
    }
    return 1;
}

void jpegDecoderInit() { /* JPEGDEC 由全局对象自带初始化 */ }

// 全屏帧
bool decodeFull(uint8_t *data, size_t size)
{
    if (!jpeg.openRAM(data, (int)size, drawMCUs)) {
        Serial.printf("[jpeg] open failed, err=%d\n", jpeg.getLastError());
        return false;
    }
    jpeg.setPixelType(RGB565_BIG_ENDIAN);   // 与 setSwapBytes(false) 配对
    tft.startWrite();
    bool ok = jpeg.decode(0, 0, JPEG_USES_DMA);   // 现在这个 flag 真的有意义了
    tft.endWrite();                               // 内部 DMA_BUSY_CHECK 会等完最后一笔
    jpeg.close();
    return ok;
}

// 脏矩形块（第 5 节）
bool decodeTile(uint8_t *data, size_t size, int x, int y)
{
    if (!jpeg.openRAM(data, (int)size, drawMCUs)) return false;
    jpeg.setPixelType(RGB565_BIG_ENDIAN);
    tft.startWrite();
    bool ok = jpeg.decode(x, y, JPEG_USES_DMA);
    tft.endWrite();
    jpeg.close();
    return ok;
}
```

> ⚠ `pushPixelsDMA` 要求 `len < 32767`（库注释），单块最大 2048 像素，安全。
> ⚠ `endWrite()` 里有 `DMA_BUSY_CHECK`，所以 `startWrite/endWrite` 包住整个 decode 仍然正确。

---

## 3. 模块二：网络传输稳定性

### 3.1 【P0】你的收帧逻辑有粘包/半包隐患，而且最坏会**永久卡死**

```cpp
// tcp_server.cpp:94-122
while (client.available() > 0 && !frameReady) {
    size_t avail = client.available();
    if (avail > (MAX_JPG_SIZE - recvIndex)) {
        avail = MAX_JPG_SIZE - recvIndex;
    }
    if (avail > 0) {
        int len = client.readBytes(currentRecv + recvIndex, avail);
        ...
        recvIndex += len;
        if (recvIndex >= 2 && currentRecv[recvIndex-2] == 0xFF && currentRecv[recvIndex-1] == 0xD9) {
            // 认为一帧结束
        }
    }
}
```

这条链路上有三个独立的坑，它们叠在一起会互相放大：

**坑 1：`available()` 返回的是整个 socket 积压量**

```cpp
// WiFiClient.cpp:153-154
size_t available(){ return _fill - _pos + r_available(); }   // r_available() = FIONREAD
```

不是 1436 字节的环形缓冲，是**接收队列里排着的全部字节**。所以 `readBytes(..., avail)` 一次可能把"当前帧的尾巴 + 下一帧的开头"一起读进来。

**坑 2：EOI 检查只看最后 2 个字节，不扫描**

`currentRecv[recvIndex-2..recvIndex-1]` 是"本次读完之后缓冲区的最后两个字节"。如果 `0xFFD9` 落在这次读入数据的**中间**，就永远检测不到——程序会继续往后追加数据，直到某一次读**恰好**停在帧边界上。

后果：
- 一个"帧"里其实装了 N 帧的数据（最坏情况）；
- `frameSize` 是个垃圾值，`jpeg.openRAM()` 大概率失败 → `Serial.println("解码失败！")`（`jpeg_decoder.cpp:33`）→ 这一帧被静默丢弃，屏幕停在上一帧；
- 更糟的是被丢掉的那部分数据里的**下一帧 SOI 已经被吞掉**，接下来的帧从头就是错位的，要等下一次巧合自愈。

**坑 3：缓冲填满 → 死循环 → 永久卡死**

`recvIndex` 涨到 `MAX_JPG_SIZE`（50 KB）时：

```
MAX_JPG_SIZE - recvIndex == 0
avail = client.available()  →  > 0 成立  →  avail = 0
if (avail > 0)  →  false  →  什么也不做
循环回去：client.available() 仍然 > 0  →  无限循环
```

这个循环**不读、不写、不 delay、不 yield**。而根据 `sdkconfig`：Task WDT 只检查 **CPU0** 的 IDLE 任务（`CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y`，CPU1 是 `not set`），`loop()` 跑在 **CPU1**。所以：

> **看门狗不会救你，设备就是彻底冻在那儿，只能拔电。**

**为什么这条一定会被触发**：坑 2 导致每次过读都会往缓冲里多塞 1-4 帧（12-50 KB），撞上 50 KB 上限只是时间问题。这也解释了为什么调试时"跑一会儿就死"。

### 3.2 TCP_NODELAY 现状

| 端 | 状态 | 位置 |
|---|---|---|
| ESP32 | ✅ 已开启 `client.setNoDelay(true)` | `tcp_server.cpp:53` |
| Python | ❌ **未开启** | `SMtool.py:73-75`（只有 `settimeout`） |

Python 端不开 `TCP_NODELAY` 的实际影响：一帧 JPEG 会被拆成多个 MSS 段发送，最后一段如果小于 MSS，Nagle 会等前一段的 ACK；而对端（lwIP）如果开了延迟 ACK（默认 200 ms 内凑包），就会出现经典的 **Nagle + Delayed ACK 互锁，单帧最多多 40 ms**。你每秒 20 帧，这就足够把节奏打散了。

**必须补**：

```python
tcp_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
```

### 3.3 自定义协议头设计（双端）

**设计要点**

1. **Magic 两字节** `'B','C'`：用于任意位置重同步（丢掉半帧后不必重连）。
2. **`len`**：一切以长度定界，**绝不靠扫描 EOI**。这是根治坑 2/坑 3 的唯一办法。
3. **`crc32`**：TCP 本身有校验，但挡不住"应用层拼接错位"，多花 0.05 ms 换一个可判定的失败比"静默显示半张图"划算。
4. **`seq`**：丢帧可观测（ESP32 侧打印 gap），调试时救命。
5. **`type/x/y/w/h`**：为第 5 节的脏矩形预留，不需要二次改协议。
6. 结构体 **24 字节、自然 4 字节对齐**，`#pragma pack(1)` 后仍然无隐式填充，可以 memcpy 后直接分字段读（不要整体强转成结构体指针去读——见下面代码注释）。

```c
// ---------- protocol.h（ESP32 端 / Python 端共用同一份定义）----------
#ifndef BC_PROTOCOL_H
#define BC_PROTOCOL_H

#include <stdint.h>

#define BC_MAGIC0   'B'
#define BC_MAGIC1   'C'
#define BC_VERSION  1
#define BC_HDR_SIZE 24

enum {
    BC_FULL  = 0,   // 全屏 JPEG，payload = jpeg
    BC_TILE  = 1,   // 局部 JPEG，payload = jpeg，位置由 x/y/w/h 给出
    BC_SOLID = 2,   // 纯色填充（清残影），payload 空，颜色取 w
    BC_PING  = 3,   // 心跳，payload 空
};

typedef struct {
    uint8_t  magic[2];   // 'B','C'
    uint8_t  ver;        // BC_VERSION
    uint8_t  type;       // enum 上面
    uint16_t x, y;       // 脏矩形左上角（小端）
    uint16_t w, h;       // 脏矩形宽高
    uint32_t seq;        // 递增序号
    uint32_t len;        // payload 字节数（不含头）
    uint32_t crc;        // payload 的 CRC32
} bc_hdr_t;              // 24 B

static_assert(sizeof(bc_hdr_t) == BC_HDR_SIZE, "header size mismatch");

#endif
```

> **不要用 `((bc_hdr_t*)buf)->len` 直接读**：Xtensa 允许非对齐的 16 位访问，但 32 位非对齐访问会抛 `LoadStoreError`。用 `memcpy(&h, buf, sizeof(h))`，编译器会优化成正确的最少指令。

**ESP32 接收状态机（可直接替换 `handleTcpClient` 的接收段）**

```cpp
// ---------- bc_rx.h / bc_rx.cpp ----------
#include "protocol.h"

#define FRAME_SLOT_SIZE  (20 * 1024)

typedef struct {
    uint8_t *buf;          // PSRAM 帧槽
    size_t   cap;
    bc_hdr_t hdr;
    uint32_t got;          // 已收 payload 字节
    uint32_t crc;          // 滚动 CRC
    uint8_t  hdrGot;       // 已收头字节数
} bc_rx_t;

// 交给显示任务的成品帧
typedef struct {
    uint8_t *buf;
    uint32_t len;
    uint8_t  type;
    uint16_t x, y, w, h;
    uint32_t seq;
} frame_slot_t;

// 16 项半字节表，64 B，比 256 项全表省 flash
static const uint32_t crc_tbl[16] = {
    0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4,
    0x4DB26158, 0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
    0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C };

static inline uint32_t crc32_upd(uint32_t crc, uint8_t b) {
    crc ^= b;
    crc = (crc >> 4) ^ crc_tbl[crc & 0x0F];
    crc = (crc >> 4) ^ crc_tbl[crc & 0x0F];
    return crc;
}
static inline uint32_t crc32_begin(void) { return 0xFFFFFFFFu; }
static inline uint32_t crc32_end(uint32_t c) { return c ^ 0xFFFFFFFFu; }

// 返回值：0=继续   1=收完一帧（此时 *consumed 可能小于 n，剩下的字节属于下一帧）
//         -1=CRC 错误（本帧丢弃，字节已消费完）
// 关键：无论从哪条路径返回，都必须把"吃掉了多少字节"写回 *consumed，
//       否则调用方无法在同一段读入里连续消化多帧。
int bc_rx_feed(bc_rx_t *r, const uint8_t *p, size_t n, size_t *consumed)
{
    size_t i = 0;
    *consumed = 0;

    while (i < n) {
        // ---- 阶段 1：攒头 ----
        if (r->hdrGot < BC_HDR_SIZE) {
            // 重同步：头首字节必须是 'B'
            while (i < n && r->hdrGot == 0 && p[i] != BC_MAGIC0) i++;

            if (i >= n) break;

            ((uint8_t *)&r->hdr)[r->hdrGot++] = p[i++];
            if (r->hdrGot < BC_HDR_SIZE) continue;

            // 头齐了，校验
            if (r->hdr.magic[1] != BC_MAGIC1 || r->hdr.ver != BC_VERSION ||
                r->hdr.len > r->cap || r->hdr.len == 0) {
                r->hdrGot = 0;                 // 丢掉，重新找 magic
                continue;
            }
            r->got = 0;
            r->crc = crc32_begin();
            continue;
        }

        // ---- 阶段 2：搬 payload ----
        size_t take = r->hdr.len - r->got;
        if (take > n - i) take = n - i;
        memcpy(r->buf + r->got, p + i, take);
        for (size_t k = 0; k < take; ++k) r->crc = crc32_upd(r->crc, p[i + k]);
        r->got += take;
        i += take;

        if (r->got == r->hdr.len) {
            r->hdrGot = 0;                     // 为下一帧复位
            *consumed = i;
            return (crc32_end(r->crc) == r->hdr.crc) ? 1 : -1;
        }
    }

    *consumed = i;
    return 0;
}
```

**接收任务主体**

```cpp
static void tcpRxTask(void *arg)
{
    bc_rx_t rx; memset(&rx, 0, sizeof(rx));
    uint8_t  chunk[1460];                 // 栈上，内部 DRAM
    uint32_t lastSeq = 0, dropped = 0;

    for (;;) {
        if (!client || !client.connected()) {
            closeClient();
            client = tcpServer.accept();
            if (!client) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            client.setNoDelay(true);
            client.setTimeout(1);          // ← 关键：默认 3 s 太长
            rx.hdrGot = 0;
            uiPost(UI_WAIT_PAGE, 0, 0, nullptr);
        }

        int avail = client.available();
        if (avail <= 0) { vTaskDelay(1); continue; }

        int n = client.read(chunk, avail > (int)sizeof(chunk) ? sizeof(chunk) : avail);
        if (n <= 0) { closeClient(); continue; }

        // 逐段喂状态机；一次 read 里可能含多帧
        size_t off = 0;
        while (off < (size_t)n) {
            if (rx.buf == nullptr) {                // 需要一个新槽
                if (xQueueReceive(freeQ, &rx.buf, 0) != pdTRUE) {
                    dropped++;                       // 没有空槽 → 丢弃本帧，绝不阻塞
                    rx.hdrGot = 0;
                    off = n;                         // 本次读入剩余字节整体丢弃
                    break;
                }
                rx.cap = FRAME_SLOT_SIZE;
            }

            size_t used = 0;
            int rc = bc_rx_feed(&rx, chunk + off, n - off, &used);
            off += used;

            if (rc == 1) {
                frame_slot_t s = { rx.buf, rx.hdr.len, rx.hdr.type,
                                   rx.hdr.x, rx.hdr.y, rx.hdr.w, rx.hdr.h, rx.hdr.seq };
                if (lastSeq && rx.hdr.seq != lastSeq + 1) {
                    Serial.printf("[rx] seq gap %u -> %u (dropped=%u)\n",
                                  lastSeq, rx.hdr.seq, dropped);
                }
                lastSeq = rx.hdr.seq;
                if (xQueueSend(readyQ, &s, 0) != pdTRUE) dropped++;  // 队列满 → 丢帧
                rx.buf = nullptr;
            } else if (rc < 0) {
                dropped++;                           // CRC 错，槽直接回收
                xQueueSend(freeQ, &rx.buf, 0);
                rx.buf = nullptr;
            }
        }
    }
}
```

> 注意 `bc_rx_feed` 在 `rc == 1` 时只会消费到帧尾，`off` 之后的字节属于下一帧，循环会继续消化——这就是"一次 read 里含 3 帧"也能正确处理的原因。这也正是 EOI 方案做不到的事。

**Python 端发送（配套实现见 4.5）**

```python
HDR = struct.Struct('<2sBBHHHHIII')   # 24 字节

def build(hdr_type, payload, seq, x=0, y=0, w=0, h=0):
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    return HDR.pack(b'BC', 1, hdr_type, x, y, w, h, seq, len(payload), crc) + payload
```

---

## 4. 模块三：Python 桥接端

### 4.1 【P0】每一帧都在做这些事（当前代码）

```python
# SMtool.py:187-199
for key in keys_info:                       # ← 每帧，每个按键
    key_img = Image.open(actual_key_path).convert('RGBA')      # ① 每帧读盘 + PNG 解码
    k_w = int(key['width']); k_h = int(key['height'])
    key_resized = key_img.resize((k_w, k_h), Image.LANCZOS)    # ② 每帧 LANCZOS 重采样
    combined.paste(key_resized, (int(key['x']), int(key['y'])), key_resized)
```

20 FPS × 2 个按键 = **每秒 40 次磁盘打开 + PNG 解码 + 高质量重采样**。这一项就足以吃掉 5-10 ms/帧，而且完全是无谓的——按键图片的路径/尺寸在两次 `keys` 消息之间**根本不会变**。

紧接着：

```python
# SMtool.py:202-205
combined_resized = combined.resize((new_w, new_h), Image.LANCZOS)   # ③ 380×220 → 240×139，每帧
```

最后才编码（`SMtool.py:212-214`）。

**总开销估算**（240×240 目标）：①+② 3-10 ms（取决于按键数量和图大小），③ 2-3 ms，编码 1.5-2 ms。**但这些全都是在给 ESP32 端造瓶颈**——你已经在 19 FPS 卡住了，Python 端这点开销暂时被掩盖，一旦 ESP32 优化到位（目标 40+ FPS），Python 立刻变成新瓶颈。

### 4.2 【P1】在 asyncio 事件循环里做阻塞 socket

```python
# SMtool.py:73-75, 88
tcp_sock = socket.socket(...)
tcp_sock.settimeout(3)          # ← 阻塞式 socket，超时 3 s
...
sock.sendall(data)              # ← 在 async handler 里调用
```

`sendall` 超时 3 s 意味着：ESP32 一旦反压（窗口关闭），**整个事件循环停摆 3 秒**——WebSocket 收不到新帧、`ping` 超时、`background` 更新全部延后。这是典型的 async 里混同步 IO。

**改法**：非阻塞 socket + `loop.sock_sendall`。顺便解决了"超时后流已错位"的问题（配合 3.3 的协议头可以重同步）。

### 4.3 编码器选型：turbojpeg 值不值？

| 方案 | 240×240 q70 编码耗时 | 说明 |
|---|---|---|
| `PIL.Image.save(quality=70)`（现状） | ~1.5-2 ms | 纯 C，够用 |
| `simplejpeg.encode_jpeg()` | ~0.4 ms | pip 直接装，带 wheel，**推荐** |
| `cv2.imencode('.jpg', ...)` | ~1.0 ms | 引入 ~60 MB OpenCV，为一个编码器不值得 |
| `PyTurboJPEG` | ~0.4 ms | 需要自己找 libjpeg-turbo 的 DLL，Windows 上折腾 |

**结论**：编码器不是你的主要问题，**合成路径才是**。如果只是为了编码上 turbojpeg，收益 1 ms；把 4.1 的每帧读盘+重采样干掉，收益 8 ms。先做后者。真要上，用 `simplejpeg`（一行 pip），不要上 OpenCV。

### 4.4 资源与泄漏：真实情况

好消息：**没有经典意义上的内存泄漏**。CPython 靠引用计数，`Image`、`BytesIO`、`socket` 出作用域就会释放；`get_tcp_socket()` 里 `connect()` 抛异常后 `tcp_sock = None`，旧 socket 对象引用归零 → `__del__` → `close()`，fd 不会泄漏。

但有三个真实隐患：

1. **`asyncio.create_task()` 没保存引用**（`SMtool.py:160`、`176`）。事件循环只持有弱引用，任务可能在执行中途被回收（官方文档明确警告）。改：`self._bg_tasks.add(t); t.add_done_callback(self._bg_tasks.discard)`。
2. **`asyncio.get_event_loop()` 已弃用**（`SMtool.py:131`）。Python 3.12+ 会告警，3.14 移除。改 `asyncio.get_running_loop()`。
3. **没有重连退避**。`send_to_esp32` 失败 → 下一帧立刻重连 → 失败 → 立刻重连……ESP32 重启期（约 3-5 s）内会打几百次 connect，把 `TIME_WAIT` 堆满。加指数退避（0.2 → 0.4 → 0.8 … 上限 2 s）。

另外 `socket.gethostbyname('bongocat.local')`（`SMtool.py:24`）在 Windows 上**基本不可用**——Windows 的 `getaddrinfo` 不走 mDNS，除非装了 Bonjour。要用 `zeroconf` 库，或者干脆退回手动 IP / 局域网扫描。

### 4.5 替换代码：桥接端核心（可直接替换 `SMtool.py`）

```python
import asyncio, io, os, socket, struct, time, zlib
import numpy as np
from PIL import Image

# ---------------- 协议 ----------------
HDR = struct.Struct('<2sBBHHHHIII')
FULL, TILE, SOLID, PING = 0, 1, 2, 3

def pack_frame(ftype, payload, seq, x=0, y=0, w=0, h=0):
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    return HDR.pack(b'BC', 1, ftype, x, y, w, h, seq, len(payload), crc) + payload

# ---------------- 图层缓存 ----------------
class LayerCache:
    """按键/背景图层按 (path, mtime, size) 缓存到最终分辨率，永不重复读盘。"""
    def __init__(self):
        self._c = {}

    def get(self, path, size):
        try:
            mt = os.stat(path).st_mtime_ns
        except OSError:
            return None
        key = (path, mt, size)
        img = self._c.get(key)
        if img is None:
            try:
                img = Image.open(path).convert('RGBA')
            except Exception as e:
                print(f'⚠️ 载入失败 {path}: {e}')
                return None
            # 关键：缩放在这里做一次，而不是每帧
            img = img.resize(size, Image.BILINEAR)
            self._c[key] = img
        return img

# ---------------- 合成器 ----------------
class Compositor:
    W = H = 240

    def __init__(self):
        self.cache = LayerCache()
        self.base = Image.new('RGB', (self.W, self.H), (255, 255, 255))
        self.bg_src = None          # 原始背景路径
        self.frame = self.base.copy()
        self.prev = np.asarray(self.frame, dtype=np.uint8).copy()
        self.seq = 0

    # 背景换成最终坐标系里的底图，只做一次
    def set_background(self, path):
        self.bg_src = path
        if not path:
            self.base = Image.new('RGB', (self.W, self.H), (255, 255, 255))
            return
        bg = Image.open(path).convert('RGBA')
        # 380×220 -> 等比缩放到 240 内 -> 居中贴到 240×240
        s = min(self.W / bg.width, self.H / bg.height)
        nw, nh = int(bg.width * s), int(bg.height * s)
        bg = bg.resize((nw, nh), Image.BILINEAR)
        canvas = Image.new('RGB', (self.W, self.H), (255, 255, 255))
        canvas.paste(bg, ((self.W - nw) // 2, (self.H - nh) // 2), bg)
        self.base = canvas

    def compose(self, cat_rgba: Image.Image, keys):
        frame = self.base.copy()                       # 172 KB memcpy，~30 µs
        s = min(self.W / cat_rgba.width, self.H / cat_rgba.height)
        if cat_rgba.width != self.W or cat_rgba.height != self.H:
            cat_rgba = cat_rgba.resize(
                (int(cat_rgba.width * s), int(cat_rgba.height * s)), Image.BILINEAR)
        frame.paste(cat_rgba,
                    ((self.W - cat_rgba.width) // 2, (self.H - cat_rgba.height) // 2),
                    cat_rgba)
        for k in keys:
            img = self.cache.get(k['path'], (int(k['width']), int(k['height'])))
            if img is not None:
                frame.paste(img, (int(k['x']), int(k['y'])), img)
        self.frame = frame
        return frame

    # 脏矩形：一次遍历定位 bbox，比 np.nonzero 快一个数量级
    def dirty_rect(self, align=16, margin=16):
        cur = np.asarray(self.frame, dtype=np.uint8)
        ch = np.any(cur != self.prev, axis=2)
        if not ch.any():
            return None
        rows = np.flatnonzero(ch.any(axis=1))
        cols = np.flatnonzero(ch.any(axis=0))
        x0, x1 = cols[0], cols[-1] + 1
        y0, y1 = rows[0], rows[-1] + 1
        # 外扩 margin 再对齐到 MCU，避免 JPEG 块效应露在接缝上
        x0 = max(0, (int(x0) - margin) // align * align)
        y0 = max(0, (int(y0) - margin) // align * align)
        x1 = min(self.W, ((int(x1) + margin + align - 1) // align) * align)
        y1 = min(self.H, ((int(y1) + margin + align - 1) // align) * align)
        self.prev[:] = cur
        return x0, y0, x1 - x0, y1 - y0

# ---------------- 发送端 ----------------
class Esp32Link:
    def __init__(self, host, port=81):
        self.host, self.port = host, port
        self.sock = None
        self.backoff = 0.2

    async def ensure(self, loop):
        if self.sock is not None:
            return self.sock
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)   # ← 之前缺这个
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 64 * 1024)
        s.setblocking(False)
        try:
            await asyncio.wait_for(loop.sock_connect(s, (self.host, self.port)), 3)
        except Exception as e:
            s.close()
            print(f'⚠️ 连接失败: {e}，{self.backoff:.1f}s 后重试')
            await asyncio.sleep(self.backoff)
            self.backoff = min(self.backoff * 2, 2.0)
            return None
        print(f'✅ 已连接 {self.host}:{self.port}')
        self.backoff = 0.2
        self.sock = s
        return s

    async def send(self, loop, data):
        s = await self.ensure(loop)
        if s is None:
            return False
        try:
            await asyncio.wait_for(loop.sock_sendall(s, data), 2)
            return True
        except Exception as e:
            print(f'⚠️ 发送失败: {e}')
            s.close()
            self.sock = None
            return False

# ---------------- 主循环（替代 handler 里的发送段）----------------
    # 关键帧：每 2 s 或脏矩形超过屏幕 50% 时发全帧
```

---

## 5. 模块四：脏矩阵差分刷新

### 5.1 难度评估：**中低，而且你的架构已经准备好了**

| 环节 | 难度 | 说明 |
|---|---|---|
| Python 端 Diff | ★☆☆ | numpy 一次比较，0.2 ms |
| Python 端裁块+编码 | ★☆☆ | `frame.crop(rect)` + 编码 |
| 协议扩展 | ★☆☆ | 3.3 的头里已经有 `type/x/y/w/h` 了 |
| ESP32 端局部解码 | ★☆☆ | `jpeg.decode(x, y, ...)`，JPEGDEC 原生支持偏移 |
| ESP32 端局部写入 | ★☆☆ | `setAddrWindow` 已经按块设置，天然局部 |
| **坑：JPEG 接缝** | ★★☆ | 需要 16 px 对齐 + 外扩 margin |
| **坑：残影** | ★★☆ | 脏矩形没覆盖到旧位置时会留残影，需要关键帧兜底 |

**结论：不需要 framebuffer、不需要双缓冲、不需要改 TFT 驱动**——因为 ILI/ST 系列屏自带 GRAM，局部写天然成立。这是这个方案能落地的根本原因。

**一个重要的反直觉结论**：**不要用 `jpeg.setCropArea()` 来做这件事。** 读 `jpeg.inl:5143-5155` 可以看到，被 `iSkipMask` 标记跳过的 MCU **仍然会执行 `JPEGIDCT()`**，只是不写像素。而且 Huffman 解码必须整幅走完（熵编码无法跳读）。所以 `setCropArea` 只能省掉最后的写屏，**省不掉解码的大头**。

> ✅ 正确做法：**在 Python 端裁成独立的小 JPEG 再发**。解码量正比于 MCU 数量，这才是真省。

### 5.2 收益量化

BongoCat 的典型脏区域（爪子挥动）约 128×64 就能覆盖，且 16 对齐正好是 8×4 = **32 个 MCU**。

| 指标 | 全帧 240×240 | 单块 128×64 | 节省 |
|---|---|---|---|
| MCU 数 | 15×15 = **225** | 8×4 = **32** | **-86%** |
| JPEG 字节（q70） | ~9-12 KB | ~2-3.5 KB | **-70~75%** |
| 解码耗时（按 MCU 线性估） | ~35 ms | ~4-5 ms | **-85%** |
| SPI 推屏 115200 B→16384 B | 11.5 ms | 1.6 ms | -86% |
| **单帧总耗时** | **~52 ms（19 FPS）** | **~7 ms** | **→ 60 FPS 不再受 ESP32 限制** |
| 带宽 @20 FPS | 180-240 KB/s | 40-70 KB/s | **-70~80%** |

> 说明：解码耗时按 MCU 数线性外推是合理的一阶近似（Huffman 解析和 IDCT 都正比于块数），实际因为每帧有固定开销（`openRAM`、量化表加载）会略高于线性值。上表是量级判断，不是精确预测。

**额外的隐性收益**：带宽降下来之后，WiFi 的 airtime 占用从 ~2 Mbps 降到 ~0.5 Mbps，2.4 GHz 拥挤环境下的重传率和延迟抖动会明显改善。这对"投屏"这种实时场景的价值，往往比省 CPU 还大。

### 5.3 双端实现要点

**Python 端**（接 4.5 的 `Compositor.dirty_rect`）：

```python
rect = comp.dirty_rect()
force_key = (time.time() - last_key > 2.0)

if rect is None and not force_key:
    return                                    # 画面完全没变，一个字节都不发

if force_key or rect is None or rect[2] * rect[3] > comp.W * comp.H * 0.5:
    # 关键帧：全屏，或脏区太大（局部反而更亏）
    tile = comp.frame
    payload = simplejpeg.encode_jpeg(np.asarray(tile), quality=70, colorspace='RGB')
    pkt = pack_frame(FULL, payload, seq, 0, 0, comp.W, comp.H)
else:
    x, y, w, h = rect
    tile = comp.frame.crop((x, y, x + w, y + h))
    payload = simplejpeg.encode_jpeg(np.asarray(tile), quality=70, colorspace='RGB')
    pkt = pack_frame(TILE, payload, seq, x, y, w, h)
await link.send(loop, pkt)
seq += 1
```

**ESP32 端**：见 2.8 的 `decodeTile()`，在 `displayTask` 里按 `type` 分发：

```cpp
switch (s.type) {
case BC_FULL:  decodeFull(s.buf, s.len);  break;
case BC_TILE:  decodeTile(s.buf, s.len, s.x, s.y); break;
case BC_SOLID: tft.fillRect(s.x, s.y, s.w, s.h, (uint16_t)s.len); break;
case BC_PING:  break;
}
```

### 5.4 三个必须处理的坑

1. **MCU 对齐**：`x, y, w, h` 必须是 16 的倍数（4:2:0 的 MCU 是 16×16）。不对齐会导致：
   - JPEG 编码器内部补齐 → 解码后 `iWidthUsed < iWidth` → 右侧多出填充像素；
   - 显示窗口和图元错位 → 画面右侧出现竖线。
   已在 `dirty_rect(align=16)` 里处理。

2. **残影**：爪子从 A 移动到 B，脏区只覆盖 B 的话，A 处会留着旧爪子的像素。解决办法：
   - Diff 必须基于**上一帧合成结果**（`self.prev`），而不是基于背景——这样 A 处也会被标记为"变了"；
   - 上面 `dirty_rect` 的 `self.prev[:] = cur` 就是干这个的；
   - 再加**周期性关键帧**（2 s）兜底所有漏网之鱼。

3. **两块分离的脏区**：左右爪同时动，一个 bbox 会把中间大片静止区域也框进去。两种策略：
   - 简单：一个 bbox，接受浪费（BongoCat 的爪子通常靠得近，浪费不大）；
   - 进阶：分别求两个 bbox（用行列投影的连通段），发两个 `BC_TILE`。建议先做简单的，看实际数据再决定。

---

## 6. 模块五：结构 / 死锁 / 看门狗 / 配网

### 6.1 【P0】一次重连失败就抹掉用户 WiFi —— 最容易被用户投诉的 bug

```cpp
// v9_Better.ino:160-183
void handleWiFiReconnect() {
    if (WiFi.status() != WL_CONNECTED) {
        ...
        closeClient();
        if (connectWiFi()) {
            restartTcpServer();
            showWiFiSuccess(storedSSID);
        } else {
            Serial.println("WiFi 重连失败，清除配置并重启");
            clearWiFiCredentials();        // ← 抹掉 SSID/密码
            delay(1000);
            ESP.restart();
        }
    }
}
```

`connectWiFi()` 内部只等 **15 秒**（`wifi_manager.cpp:58-62`，30 × 500 ms）。也就是说：**路由器重启超过 15 秒 → 设备把用户的 WiFi 配置删了 → 重启进 AP 模式**。用户看到的现象是"用了一段时间，猫突然没了，还得重新配网"。

**改法**：区分"暂时连不上"和"配置确实不对"。

```cpp
// 连续失败 N 次（累计 > 90 s）才认定配置失效；否则一直重试
static uint8_t failCount = 0;
static const uint8_t FAIL_LIMIT = 6;          // 6 × 15 s = 90 s

if (connectWiFi()) { failCount = 0; ... }
else if (++failCount >= FAIL_LIMIT) {
    // 不删配置，直接进 AP 模式让用户重新配（AP 模式下仍然保留旧配置，
    // 用户只需输一次新密码；如果只是路由器重启，用户什么都不用做）
    enterApMode(false);                        // false = 不清空 Preferences
} else {
    vTaskDelay(pdMS_TO_TICKS(5000));           // 退避后再试
}
```

**并且**：`connectWiFi()` 那 15 秒阻塞必须去掉。改成状态机（`IDLE → CONNECTING → CONNECTED → BACKOFF`），在 `loop()` 里每次只推进一步，这样：
- 屏幕不会冻 15 秒；
- BOOT 长按仍然有效（现在 `loop()` 被 `connectWiFi()` 卡住时按键是没反应的）；
- 双核拆分后也不会拖住显示任务。

### 6.2 【P0】看门狗：现状是"喂了狗，但狗看不见你"

**实测配置**（`sdkconfig`）：

```
CONFIG_ESP_TASK_WDT=y
CONFIG_ESP_TASK_WDT_PANIC=y              ← 超时会 panic 重启
CONFIG_ESP_TASK_WDT_TIMEOUT_S=5
CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y   ← 只检查 CPU0
# CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1 is not set   ← CPU1 不管
```

**推论**：

| 场景 | 现在的行为 | 应该的行为 |
|---|---|---|
| `loop()` 于 CPU1 死循环（3.1 坑 3） | **永久冻结，不重启** | 5 s panic 重启 |
| `setup()` 里 `while(1);`（`v9_Better.ino:106`） | 永久冻结 | 可接受（有意），但无法按键恢复 |
| `startAPMode()` 的 `while(true)`（`wifi_manager.cpp:336`） | 正常（`delay(10)` 让出） | 正常 |
| `connectWiFi()` 阻塞 15 s | 正常（`delay(500)` 让出） | 正常，但业务全停 |

**改法**（三行）：

```cpp
// setup() 末尾
esp_task_wdt_add(NULL);        // 把 loop 任务也纳入 TWDT
// loop() 开头
esp_task_wdt_reset();
```

拆除任务后，同理给显示任务加：

```cpp
static void displayTask(void *) {
    esp_task_wdt_add(NULL);
    for (;;) {
        if (xQueueReceive(readyQ, &s, portMAX_DELAY) == pdTRUE) {
            esp_task_wdt_reset();
            ... decode & push ...
        }
    }
}
```

> ⚠ 注意：加了 `esp_task_wdt_add(NULL)` 之后，**任何超过 5 s 的阻塞都会变成重启**。所以 `connectWiFi()` 和 `startAPMode()` 必须先改成非阻塞，否则会把原本能跑的代码改成重启循环。两件事必须一起做。

### 6.3 【P2】AP 配网：名为 Captive Portal，实为普通网页

```cpp
// wifi_manager.cpp:320-344
void startAPMode() {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    ...
    configServer.on("/", handleRoot);
    configServer.on("/save", handleSave);
    configServer.onNotFound(handleNotFound);      // ← 返回 404
    configServer.begin();
    while (true) {                                 // ← 在 setup() 里永久阻塞
        configServer.handleClient();
        if (millis() - apStartTime > AP_TIMEOUT) { ESP.restart(); }
        delay(10);
    }
}
```

**四个问题**：

1. **没有 DNS 劫持** → 手机连上后不会自动弹窗，用户必须手动输入 `192.168.4.1`。这不是 Captive Portal，只是个本地网页。
2. **`onNotFound` 返回 404** → Android 的 `/generate_204`、iOS 的 `/hotspot-detect.html` 都拿不到 302，系统判定"无网络"，会弹"是否保持连接"的对话框。
3. **`while(true)` 在 `setup()` 里** → `loop()` 永不运行，BOOT 长按恢复失效（`v9_Better.ino:138-151`）。唯一的出口是 120 秒超时重启。
4. **120 秒超时无条件重启** → 用户正填着表单时到点，全丢。

**改法**（`DNSServer` 是核心自带库，直接可用）：

```cpp
#include <DNSServer.h>
static DNSServer dnsServer;

void startAPMode() {
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                      IPAddress(255, 255, 255, 0));
    WiFi.softAP(AP_SSID, AP_PASSWORD, 1, 0, 4);   // 固定信道 1，最多 4 个客户端

    // 关键：把所有域名解析到本机 → 手机自动弹窗
    dnsServer.start(53, "*", WiFi.softAPIP());

    configServer.on("/", handleRoot);
    configServer.on("/save", handleSave);
    configServer.onNotFound([]() {                 // 404 → 302 到首页
        configServer.sendHeader("Location", "http://192.168.4.1/", true);
        configServer.send(302, "text/plain", "");
    });
    configServer.begin();

    apMode = true;
    apStartTime = millis();
    lastApActivity = millis();
    // ❌ 不要在这里 while(true)，直接返回，让 loop() 继续跑
}

// 在 loop() 里（已拆任务后放在低优先级任务里）
void apLoop() {
    if (!apMode) return;
    dnsServer.processNextRequest();
    configServer.handleClient();
    // 只在"真的没人操作"时才超时
    if (millis() - lastApActivity > AP_TIMEOUT) ESP.restart();
}
```

`handleRoot` 里加一行 `<meta http-equiv="refresh" content="0; url=http://192.168.4.1/">` 对 iOS 的探测更稳。

### 6.4 【P2】重连后 mDNS 死掉

`startMDNS()` 只在 `setup()` 里调用一次（`v9_Better.ino:121`），`handleWiFiReconnect()` 重连成功后没有重新启动。WiFi 重连后 mDNS 的 socket 绑定会失效，`bongocat.local` 解析不了 → Python 端 `discover_esp32()` 失败 → 每次都要手动输 IP。

```cpp
// handleWiFiReconnect() 重连成功后
MDNS.end();
startMDNS();
```

顺带：`MDNS.addService("tcp", "tcp", 81)`（`mdns_service.cpp:7`）的服务类型写错了。mDNS 服务名应形如 `"_tcp"` 或更具体的 `"_bongocat"`，协议是 `"tcp"`。建议：

```cpp
MDNS.addService("_bongocat", "tcp", 81);
// Python 侧用 zeroconf 找 _bongocat._tcp.local
```

### 6.5 其它小问题清单

| # | 位置 | 问题 | 建议 |
|---|---|---|---|
| 1 | `tcp_server.cpp:66-70` | 没有客户端时每 5 s `restartTcpServer()`，里面还有 `delay(100)` | 只是在等 accept，不需要周期性重建；去掉 `tcpServer.close()/begin()`，直接 `accept()` |
| 2 | `tcp_server.cpp:110-112` | `client.write(0x01)` 发 ACK，但 **Python 端从来不读** | 二选一：① Python 端读掉并做流控；② 删掉。不读的话接收窗口迟早满，`write` 会走 10×1 s 重试（`WiFiClient.cpp:394-402`） |
| 3 | `tcp_server.cpp:42-47` | 客户端断开就 `showWaitPage()`，但下一个 `accept()` 可能立刻成功 → 闪一下 | 断开后 `vTaskDelay(300ms)` 再画，或直接在连接成功时才重画 |
| 4 | `config.h:9` `CLIENT_TIMEOUT 3000` | 3 s 无数据就断连。双核拆分后建议放宽到 5 s，避免发送端 GC/编码抖动误杀 | `#define CLIENT_TIMEOUT 5000` |
| 5 | `v9_Better.ino:106` | 内存分配失败 `while(1);` | 改为显示错误 + `delay(3000)` + `ESP.restart()`，让偶发的内存碎片能自愈 |
| 6 | `v9_Better.ino:118-119` | `delay(2000)` 等待 | 改成 `vTaskDelay`，或干脆去掉（用户不需要看 2 秒"连接成功"） |
| 7 | `wifi_manager.cpp:303-314` | `handleSave` 里 `send()` 后 `delay(500)` 就 `ESP.restart()`，响应可能没发完 | `configServer.send(...)` → `configServer.client().flush()` → `delay(1000)` → `restart` |
| 8 | `wifi_manager.cpp:25-33` | `saveWiFiCredentials` 每次都写 NVS，NVS 有擦写寿命（约 10 万次） | 配网是低频操作，可接受；但建议写前比较，相同就不写 |
| 9 | `v9_Better.ino:36` | `lastFpsPrint` 保留但不再使用，`frameCount` 同样 | 删掉，或者把 FPS 统计接回来（调试必备，见第 7 节） |
| 10 | `image.h` | 437 KB 的 `const uint8_t[]` 全在 flash | 如果 flash 紧张，可以改成 JPEG 存 flash，用 `openFLASH()` 解码，能压到 ~30 KB |
| 11 | `mdns_service.cpp:7` | `addService("tcp","tcp",81)` 类型不规范 | 改 `"_bongocat"` |
| 12 | `SMtool.py:229` | `websockets.serve(handler, ...)` 单参数 handler 属于 legacy API，websockets ≥14 行为可能变 | 锁定版本或用 new API（`handler(connection)`） |

---

## 7. 落地顺序（每一步都能独立验收）

**不要一次全改。** 按这个顺序，每步都能测出收益，出问题也能定位：

| 步骤 | 改什么 | 验收标准 |
|---|---|---|
| **1** | 协议头（3.3）+ Python 发送端（4.5 前半）| ESP32 串口打印 `seq` 连续、无 gap；连续跑 10 分钟不掉帧、不卡死 |
| **2** | `drawMCUs` 换 `pushPixelsDMA` + `iWidthUsed`（2.8）| 串口打印单帧耗时，应从 ~52 ms 降到 ~42 ms |
| **3** | Python 端图层缓存 + 预缩放（4.5）| Python 端单帧耗时从 8-12 ms 降到 &lt;2 ms；端到端 FPS 上升 |
| **4** | 双核任务分离（2.7）| FPS ≥ 25；WiFi 断开时不再卡死主循环 |
| **5** | 脏矩形（5.3）| FPS ≥ 45；WiFi 带宽占用（路由器上看）下降 70%+ |
| **6** | 重连逻辑 + 看门狗 + AP 配网（6.1/6.2/6.3）| 重启路由器 2 分钟，设备自动恢复且不丢配置 |

**建议在第 2 步就加上分段计时**，否则后面所有优化都是盲改：

```cpp
// 在 displayTask 里
int64_t t0 = esp_timer_get_time();
decodeFull(buf, len);
int64_t t1 = esp_timer_get_time();          // 解码结束（含 DMA 等待）
static int64_t acc_dec = 0, acc_n = 0;
acc_dec += (t1 - t0); acc_n++;
if (acc_n >= 20) {
    Serial.printf("[perf] avg %.1f ms/frame = %.1f FPS\n",
                  acc_dec / 1000.0 / acc_n, 1e6 * acc_n / (double)acc_dec);
    acc_dec = acc_n = 0;
}
```

---

## 8. 架构级建议（不改代码也值得记住）

1. **传输层应该是"帧"而不是"字节流"**。一旦引入了长度前缀，后面所有优化（脏矩形、多图层、音频同步、命令通道）都只是往 `type` 里加枚举，不需要再动传输层。这是这次重构里**最有长期价值的一步**。

2. **不要让显示设备的解码能力决定系统的帧率上限**。现在的设计是"PC 端无脑发全帧、ESP32 拼命解"。正确的分层是：**PC 端负责"只发变化的部分"，ESP32 负责"把收到的画上去"**。脏矩形只是这个思路的第一个应用；同样的架构以后可以支持多猫、多屏、远程控制。

3. **区分"控制平面"和"数据平面"**。现在 TCP 81 端口上只有图像。建议把 `BC_PING` 用起来做心跳（1 s 一次），这样：
   - ESP32 能区分"发送端卡住了"和"网络断了"，`CLIENT_TIMEOUT` 才有意义；
   - Python 能测 RTT，自适应 `SEND_INTERVAL`（网络差时自动降帧，而不是堆延迟）。

4. **配网和运行要彻底分开**。理想状态：`setup()` 只做硬件初始化，所有网络/配网逻辑都在任务里跑，这样 BOOT 长按恢复在任何状态下都有效。现在 `startAPMode()` 在 `setup()` 里 `while(true)` 是最典型的反模式。

5. **为"离线"设计**。ESP32 端现在完全依赖 PC 推流，PC 一关就是白屏。可以加一个 `BC_PING` 超时后自动播放 flash 里的默认动画（`image.h` 已经有 3 张图了），体验会好很多。

---

## 9. 本次审查未覆盖的部分

以下几块我看过但**没有深入**，需要时再单独看：

- `v1`-`v8` 的历史版本（只对照了 v7/v8 的协议部分，确认 EOI 方案是从 v1 一路继承下来的，没有中途变过）；
- TFT_eSPI 的 `ST7789_Init.h` 具体初始化序列（如果面板是 GC9A01，这里整个要对）；
- `bb_spi_lcd`、`TJpg_Decoder` 两个库（当前版本没用到）；
- 前端 BongoCat 的图层上传实现（工作区里没有这份代码，`Python/` 下只有 `SMtool.py`）。

> 如果前端的图层上传逻辑需要一起审，把对应目录放进工作区我再补一份。
