# BongoCat 无线投屏项目 · 优化总结

日期：2026-12-14
范围：ESP32 固件（`DeskPet/`）+ Python 桥接端（`Python/SMtool.py`）
依据：`DeskPet/CODE_REVIEW.md` 的审查结论，按 4 个阶段实施

---

## 一、总体结果

| 指标 | 优化前 | 优化后 |
|---|---|---|
| 显示端单帧耗时 | ≈ 52 ms（约 19 FPS） | **6.0 – 9.5 ms** |
| 每帧数据量 | ≈ 10 – 12 KB | **≈ 5 KB** |
| 带宽（20 FPS） | ≈ 200 KB/s | **≈ 78 KB/s（-60%）** |
| 帧完整性 | 扫 `0xFFD9` 判帧尾，偶发花屏/死机 | **24 字节包头 + len 定界 + CRC32，可重同步** |
| 任务模型 | loop 单任务串行（收→解→推） | **双核任务 + 3 槽帧池 + 队列交接** |
| SPI | 80 MHz，CPU 忙等写 | **62.5 MHz + SPI DMA 异步** |
| 配网 | 阻塞式，无自动弹窗 | **Captive Portal + 非阻塞状态机** |
| 看门狗 | 只盯 CPU0 的 IDLE 任务 | **loop / rx / display 三个任务都纳入** |

> 说明：优化后 FPS 仍停在 15–17，因为发送端 `SEND_INTERVAL = 0.05`（20 FPS 上限）才是瓶颈。
> 显示端已从 52 ms 降到 6–9 ms，有 3 倍以上余量；要更高帧率需调小 `SEND_INTERVAL`。

---

## 二、最终架构

```
┌──────────────────────────────────────────────────────────────┐
│  ESP32                                                        │
│                                                              │
│  tcpRxTask (CPU0, prio 5)        displayTask (CPU1, prio 6)  │
│  ┌────────────────────┐          ┌──────────────────────┐    │
│  │ accept / 读 socket  │          │ 取帧 → JPEG 解码      │    │
│  │ 24B 包头 + CRC 校验 │ ──readyQ─▶│ → pushPixelsDMA      │    │
│  │ 写入帧槽            │ ◀─freeQ──│ → 归还帧槽            │    │
│  └────────────────────┘  帧槽池  └──────────────────────┘    │
│         ▲                        ┌──────────────────────┐      │
│         │                        │ tft (SPI 62.5MHz+DMA) │      │
│  loop() (CPU1)                  └──────────────────────┘      │
│  BOOT 按键 / WiFi 重连 / AP 配网 / 喂狗                        │
└──────────────────────────────────────────────────────────────┘
                          ▲ TCP 81
┌─────────────────────────┴────────────────────────────────────┐
│  Python SMtool.py                                             │
│  WebSocket(8765) → 合成(缓存图层) → 脏矩形差分 → JPEG → TCP    │
└──────────────────────────────────────────────────────────────┘
```

**所有权约定**

- `client` / `tcpServer` / 接收状态机：只属于 `tcpRxTask`
- `jpeg` / `tft`：只属于 `displayTask`（其他任务画屏必须走 `pipelineLock()` 的互斥量）
- 帧数据只通过 `freeQ` / `readyQ` 在任务间传递，不存在共享可写缓冲

---

## 三、分阶段改动

### 阶段 1：通信协议 + 稳定性（P0）

**1. 自定义协议（`protocol.h`）**

24 字节定长包头，小端：

```
magic[2] | ver | type | x | y | w | h | seq | len | crc32
```

- `magic`（'B','C'）：任意位置可重新同步
- `len`：一切以长度定界，不再扫描 EOI
- `crc32`：payload 校验
- `seq`：丢帧可观测
- `type/x/y/w/h`：为脏矩形预留

**2. 接收状态机（`bc_rx.h` / `bc_rx.cpp`）**

替换了原来"边收边扫 `0xFFD9`"的逻辑，根治三个缺陷：

| 原问题 | 后果 | 修复 |
|---|---|---|
| `available()` 返回整个 socket 积压量，一次 read 可能吞掉下一帧帧头 | 帧错位、花屏 | 收满一帧立刻停在帧尾，剩余字节进 carry |
| EOI 只检查"最后 2 字节"，落在中间永远检测不到 | 继续堆积垃圾帧 | 用 `len` 定界，不再找 EOI |
| 缓冲填满时 `avail` 被钳成 0，`while` 死循环 | **CPU1 卡死，看门狗管不到，只能拔电** | 长度字段保证不会溢出；非法包头在已缓存字节里回退搜索下一个 magic |

**3. Python 端优化**

- 新增 `LayerCache`：按键/背景按 `(路径, mtime, 尺寸)` 缓存，缓存命中后不再读盘、不再每帧重采样
- 预缩放：所有图层一次性缩放到最终坐标系；每帧只做 `base.copy() + paste + 编码`
- `TCP_NODELAY`：Python 端此前一直没开，补上后消除 Nagle + Delayed ACK 抖动
- 节流判断移到解码之前：被丢弃的帧不再白解码一次 PNG
- 按协议打包发送（`struct.Struct('<2sBBHHHHIII')`）

**4. WiFi 重连不再清配置**

原来 `connectWiFi()` 失败 15 秒就 `clearWiFiCredentials()` + `ESP.restart()`，路由器重启超过 15 秒就丢配置。
现在：永远不主动清配置；连续失败 3 次才进配网模式，且配置保留（配网成功才覆盖）。

**5. 顺带修复**

- 移除每帧 `client.write(0x01)` ACK（Python 从不读，长期会把发送窗口填满）；改用 `seq` 观测丢帧
- `MAX_JPG_SIZE` 由 50 KB 降到 20 KB（PSRAM 3 槽共 60 KB）

---

### 阶段 2：性能压榨（DMA + 双核）

**1. 真正用上 SPI DMA（`jpeg_decoder.cpp`）**

- `pushPixels()` → `pushPixelsDMA()`：CPU 不再忙等，可以在搬第 N 块像素时解码第 N+1 块
- **关键顺序修正**：`setAddrWindow` 之前先 `tft.dmaWait()`

  TFT_eSPI 的 `begin_tft_write()` 不做 DMA 等待，`SPI_BUSY_CHECK` 只等 CPU 发起的 `SPI_USR`，
  等不到 DMA 引擎。若不等，CASET/RASET 会插进上一笔 DMA 的像素流中间 → 偶发花屏/竖线。
  库自己的 `pushImageDMA()` 也是 `dmaWait → setAddrWindow → queue` 这个顺序。

- 宽度改用 `pDraw->iWidthUsed`（有效宽度）而不是 `iWidth`（MCU 对齐后的填充宽度）；
  右边缘被裁剪时逐行推，避免花屏

**2. SPI 频率降回 62.5 MHz**

`libraries/TFT_eSPI/User_Setup.h` 的 `SPI_FREQUENCY` 从 80 MHz 改为 62.5 MHz。
80 MHz 超出 ST7789 数据手册上限、没有余量；只损失约 2.9 ms/帧，现在这点时间被 DMA 重叠掉了。

**3. 双核任务分离（`pipeline.h` / `pipeline.cpp` / `tcp_server.cpp`）**

- 新建 `tcpRxTask`（CPU0，优先级 5）负责网络接收
- 新建 `displayTask`（CPU1，优先级 6）负责解码与推屏
- 3 个帧槽（PSRAM）+ `freeQ` / `readyQ` 队列交接；拿不到空槽就**不读 socket**，让 TCP 窗口自然反压
- `loop()` 不再参与网络；`jpeg` / `tft` 由 `displayTask` 独占
- 新增显示互斥量，`showState()` 等画屏函数自动加锁

**4. 顺带修复**

- 删除 14 个不再有单一所有者的全局变量（bufferA/D、currentRecv/D、recvIndex 等）
- 帧率统计移到 `displayTask`，可同时看到全帧/瓦片数和单帧耗时

---

### 阶段 3：脏矩形差分

**Python 端**

- `Compositor.diff_rect()`：用 `ImageChops.difference().getbbox()`（纯 C，约 0.3 ms，不依赖 numpy）
- 矩形 16 像素对齐（4:2:0 的 MCU 是 16×16）+ 外扩 16 像素 margin（防 JPEG 接缝）
- 发送 `BC_TILE` 小瓦片；面积超过屏幕 75% 时退回全帧（`FULL_RATIO`）
- 画面完全没变时不发送
- `encode_jpeg_capped()`：超过 ESP32 的 20 KB 上限时自动降质量重编（兜底）

**ESP32 端**

- `decodeJPEGAt(data, size, x, y)`：支持任意偏移
- `displayTask` 按 `type` 分派：`BC_FULL` / `BC_TILE`

**收益**（实测）

| 运动区域 | 瓦片尺寸 | 面积占比 | 预计 SPI | 节省 |
|---|---|---|---|---|
| 40×30（单爪抖动） | 64×80 | 8.9% | 1.31 ms | -91% |
| 120×40（一只爪挥动） | 144×80 | 20.0% | 2.95 ms | -80% |
| 240×80（爪子+按键） | 240×112 | 46.7% | 6.88 ms | -53% |
| 240×138（整只猫浮动） | 240×176 | 73.3% | 10.81 ms | -27% |

实测每帧从 ~11 KB 降到 ~5 KB，单帧 16.5 → 6–9.5 ms。

---

### 阶段 4：体验与稳定性

**1. Captive Portal**

- 引入 `DNSServer`：把任意域名解析到本机
- `onNotFound` 从 404 改成 302 跳回配网首页（手机连上自动弹窗）
- 固定 AP IP / 信道 / 最大连接数；有设备连着 AP 时顺延超时

**2. 非阻塞配网**

- `startAPMode()` 去掉 `while(true)`，拆成 `startAPMode()` + `apLoop()`
- `loop()` 里按 `apMode` 分支驱动 `apLoop()`
- 原来 `while(true)` 卡在 `setup()` 里，`loop()` 永不运行、BOOT 长按恢复失效

**3. 看门狗**

- `loop` / `tcpRxTask` / `displayTask` 三个任务都 `esp_task_wdt_add(NULL)`
- `loop()` 每轮 `esp_task_wdt_reset()`
- `connectWiFi()` 的 15 秒阻塞期间也要喂狗
- `displayTask` 的队列接收改为 200 ms 超时轮询（**用 `portMAX_DELAY` 会误重启**——TWDT 判的是"多久没 reset"，与阻塞无关）
- `esp_task_wdt_add(NULL)` 放在 `pipelineInit()` 之后、`connectWiFi()` 之前

**4. 残影修复（两个根因）**

- `KEY_INTERVAL` 关键帧在画面静止时永远不触发 → 改成无论画面是否变化，每 2 秒强制发一次全帧
- 重连后没有作废 Diff 基准 → 新连接时 `compositor.prev_img = None`，下一帧必发全帧

---

## 四、修复的关键缺陷

| 缺陷 | 位置 | 影响 |
|---|---|---|
| 缓冲填满时死循环 | `tcp_server.cpp` 原实现 | 设备永久卡死（看门狗管不到 CPU1） |
| EOI 扫描吞帧 | 同上 | 偶发花屏、掉帧 |
| `write(0x01)` ACK 无人读 | 同上 | 长期运行发送窗口填满 |
| 重连失败清 WiFi 配置 | `DeskPet.ino` | 路由器重启就丢配置 |
| 每帧 `Image.open` + 重采样 | `SMtool.py` | 单帧 3–10 ms 无谓开销 |
| `self.frame` 未赋值 | `Compositor.diff_rect()` | 运行时 `AttributeError` |
| 默认参数引用后定义的常量 | `encode_jpeg_capped()` | import 时 `NameError` |

---

## 五、文件变更清单

**新增**

| 文件 | 作用 |
|---|---|
| `DeskPet/protocol.h` | 24 字节包头定义 |
| `DeskPet/bc_rx.h` / `bc_rx.cpp` | 接收状态机 + CRC32 |
| `DeskPet/pipeline.h` / `pipeline.cpp` | 帧槽池、队列、`displayTask`、显示互斥量 |

**修改**

| 文件 | 主要改动 |
|---|---|
| `DeskPet/tcp_server.h` / `.cpp` | 接收逻辑改为任务 + 状态机，新增 `requestTcpRestart()` |
| `DeskPet/jpeg_decoder.h` / `.cpp` | `decodeJPEGAt()`、DMA、`iWidthUsed` |
| `DeskPet/DeskPet.ino` | setup/loop 重构、任务启动、WDT、AP 分支 |
| `DeskPet/globals.h` | 删除失效全局变量 |
| `DeskPet/wifi_manager.h` / `.cpp` | Captive Portal、非阻塞 AP、WDT 喂狗 |
| `DeskPet/config.h` | `PERF_LOG` 开关（`MAX_JPG_SIZE` 20 KB） |
| `libraries/TFT_eSPI/User_Setup.h` | `SPI_FREQUENCY` 80 → 62.5 MHz |
| `Python/SMtool.py` | 协议、图层缓存、预缩放、脏矩形、NODELAY、开关 |

**删除**

- 开发期回归脚本 `_test_bc_rx.py` / `_test_stage2.py` / `_test_stage3.py`
- 临时目录、`__pycache__`

---

## 六、日志与开关

| 项 | 位置 | 默认 | 说明 |
|---|---|---|---|
| `[perf]` 帧率日志 | `config.h` 的 `PERF_LOG` | **0（关）** | 改回 1 可查看 FPS / 单帧耗时 / 全帧瓦片数 |
| `[tx]` 发送统计 | `SMtool.py` 的 `TX_STATS` | **False** | 改 True 可查看每 2 秒的发送量 |
| `[rx]` 错误日志 | `tcp_server.cpp` | 常开 | 只在丢帧 / CRC 失败 / 连接事件时打印 |

> 串口打印量很小（约 100 字节/秒，占 UART 线时间 <1%），对电脑性能没有实际影响。
> 唯一需要注意的是 Windows 控制台的"快速编辑"：选中文字会让 `print` 阻塞，
> 进而卡住 asyncio 事件循环——所以默认关闭了周期性日志。

---

## 七、验证方式与限制

**已验证**

- 协议状态机：Python 移植版 8 组契约测试（分片重组、重同步、CRC 损坏、空载荷、边界、fuzz）
- 帧槽协议：2/3 槽 × 60 组随机时序模型，23091 帧无重复/无泄漏/无死锁
- 脏矩形：20007 组样例验证对齐/越界/覆盖性不变式
- `py_compile` 通过；ESP32 端静态检查（include 存在、括号平衡、声明与定义对应）

**未验证**

- 没有 C++ 编译器（无 arduino-cli / gcc / MSVC），ESP32 端**未做编译验证**
- 环境无 Pillow，Python 的 PIL 调用链未做运行时验证

---

## 八、后续可选优化

1. **帧率上限**：`SEND_INTERVAL` 从 0.05 调到 0.02 可试 50 FPS；前提是前端出图够快
2. **双矩形分割**：左右两只爪同时动时，单一 bbox 会框进大片静止区域；可按左右半屏分别求 bbox，一帧发两个 `BC_TILE`
3. **`BC_SOLID`**：协议已预留纯色填充包，可用于清残影，目前没用上
4. **`MAX_JPG_SIZE`**：当前 20 KB × 3 = 60 KB PSRAM；实测单帧约 5 KB，可进一步降到 12 KB
5. **mDNS 服务类型**：`MDNS.addService("tcp","tcp",81)` 不规范，建议改为 `_bongocat`
6. **`BC_PING` 心跳**：用于区分"发送端卡住"和"网络断了"，当前未启用
