# ESP32 BongoCat 无线投屏系统

基于 ESP32 的 BongoCat 无线投屏工具：把桌面上的 BongoCat（Live2D 桌宠）画面实时推送到一块 240×240 的 TFT 小屏幕上，按键图层、背景、镜像模式都会同步显示。

项目由三部分组成，全部源码都在本仓库：

| 目录 | 内容 |
| --- | --- |
| [`firmware/DeskPet`](firmware/DeskPet) | ESP32 固件（Arduino C++）：WiFi 配网 / TCP 接收 / JPEGDEC 解码 / SPI DMA 推屏 |
| [`bridge`](bridge) | Python 桥接程序 `桌宠投屏工具.py`：WebSocket 接前端，合成/差分/JPEG 编码后经 TCP 发给 ESP32 |
| [`bongocat`](bongocat) | 修改版 BongoCat **v2.4.2**（纯 Rust / GPUI / D3D11）：采集合成画面并推送给桥接程序 |

> 本仓库的 BongoCat 端基于开源项目 [ayangweb/BongoCat](https://github.com/ayangweb/BongoCat) `v2.4.2` 修改，遵循 **Apache License 2.0**，详见文末[开源协议与致谢](#开源协议与致谢)。

---

## 下载导航

> 发布页：<https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/latest>｜国内加速：<https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/latest>

| 下载内容 | GitHub Releases | 国内加速镜像 |
| --- | --- | --- |
| BongoCat 2.4.2 源码（压缩包） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2-source.zip) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2-source.zip) |
| 桌宠投屏工具源码（压缩包） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/%E6%A1%8C%E5%AE%A0%E6%8A%95%E5%B1%8F%E5%B7%A5%E5%85%B7-source.zip) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/%E6%A1%8C%E5%AE%A0%E6%8A%95%E5%B1%8F%E5%B7%A5%E5%85%B7-source.zip) |
| ESP32 固件源码（压缩包） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/ESP32-DeskPet-source.zip) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/ESP32-DeskPet-source.zip) |
| BongoCat 2.4.2 可执行文件（exe，需配合同目录 resources/models） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2.exe) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2.exe) |
| BongoCat 2.4.2 完整便携包（exe + 模型资源，推荐） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2-portable.zip) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/BongoCat-2.4.2-portable.zip) |
| 桌宠投屏工具可执行文件（exe） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/%E6%A1%8C%E5%AE%A0%E6%8A%95%E5%B1%8F%E5%B7%A5%E5%85%B7.exe) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/%E6%A1%8C%E5%AE%A0%E6%8A%95%E5%B1%8F%E5%B7%A5%E5%85%B7.exe) |
| ESP32 烧录文件（bin，烧录地址 0x0） | [下载](https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/ESP32-DeskPet-firmware.bin) | [国内下载](https://gh-proxy.com/https://github.com/hcypanda/ESP32_BongoCat-Wireless-Display/releases/download/v1.0.0/ESP32-DeskPet-firmware.bin) |

> 源码压缩包内只包含源码；`ESP32-DeskPet-firmware.bin` 为合并后的完整烧录镜像，使用 Flash Download Tools / esptool 烧录到地址 `0x0` 即可（ESP32-S3，Flash 4MB）。国内镜像为 GitHub 加速代理，若无法访问请改用 GitHub Releases 页面下载。

## 功能特性

- **无线投屏**：ESP32 与电脑连同一个 2.4G WiFi，无需数据线，最大约 240×240 显示。
- **高吞吐流水线**
  - ESP32 双核任务：`tcpRxTask`（CPU0）接收，`displayTask`（CPU1）解码并推屏；
  - 3 槽 PSRAM 帧池 + 空闲/就绪队列交接，TCP 自然反压；
  - JPEGDEC + TFT_eSPI SPI DMA（62.5 MHz）异步推屏，单帧约 6–9.5 ms。
- **自定义 BC v1 协议**：24 字节定长包头（magic/ver/type/x/y/w/h/seq/len/crc32），长度定界、CRC32 校验、可重同步、不扫描 EOI。
- **脏矩形差分**：Python 端按 16 像素对齐 + 外扩 16 像素求脏矩形，只发变化的瓦片（`BC_TILE`）；面积过大或每 2 秒回退全帧（`BC_FULL`），静止画面不发送。
- **首帧全屏修复**：重连时先建立 TCP 连接再计算差分，保证新连接第一包为全帧，覆盖 ESP32 上的 “Waiting for TCP” 页面，不出现残影重叠。
- **BongoCat 2.4.2 原生投屏**：在 D3D11 overlay 渲染器 `Present` 前回读合成帧（`CopyResource` → staging），等比缩放居中到 240×240 白底并编码为 PNG，经内置最小 WebSocket 客户端发送；约 16 FPS。
- **连接开关**：BongoCat 设置 →「应用与系统」→「连接后端服务」，默认关闭；关闭时断开 WebSocket、停止抓帧，开启后自动连接并在桥接未启动时每 2 秒重试。
- **配网与稳定性**
  - Captive Portal：ESP32 进入 AP 模式后手机连上即可弹窗配网（AP：`BongoCat`，密码：`12345678`）；
  - WiFi 断开自动重连，不再清除已保存配置；连续失败进入 AP 模式；BOOT 长按 5 秒恢复出厂；
  - TCP 断线自动重连；看门狗覆盖 loop / rx / display 三个任务；
  - 支持中英文输入法按键图层、镜像模式（整帧在 Rust/Python 端翻转）。

---

## 目录结构

```text
ESP32_BongoCat-Wireless-Display/
├── README.md
├── LICENSE                      # Apache License 2.0
├── NOTICE                       # 上游 BongoCat 归属与修改声明
├── firmware/
│   └── DeskPet/                 # ESP32 Arduino 工程（DeskPet.ino 等）
├── bridge/
│   ├── 桌宠投屏工具.py           # Python 桥接主程序
│   ├── 桌宠投屏工具.spec         # PyInstaller 打包配置
│   ├── hook_stdio.py            # 控制台编码兼容钩子
│   ├── blue-new.ico
│   └── requirements.txt
└── bongocat/                    # 修改版 BongoCat v2.4.2（Rust workspace）
    ├── crates/bongocat-overlay  # D3D11 overlay：新增合成帧回读接口
    ├── crates/bongocat-app      # 应用入口：新增 backend_cast 线程与开关轮询
    ├── crates/bongocat-config   # system.connect_backend 配置项
    ├── crates/bongocat-ui       # 设置界面「应用与系统」新增开关
    ├── crates/bongocat-ui-protocol
    ├── crates/bongocat-i18n
    └── ...                      # 其余为 BongoCat 上游代码与资源
```

---

## 硬件说明

- 主控：ESP32-S3（N16R8，带 PSRAM 最佳；无 PSRAM 会退回内部 RAM 并减少帧槽）
- 屏幕：1.54 寸 ST7789 240×240 TFT（SPI）
- 接线（与 `firmware/DeskPet` 中 TFT_eSPI 配置一致）：

| 屏幕 | ESP32 |
| --- | --- |
| GND | GND |
| VCC | 3V3 |
| SCL / SCLK | GPIO 4 |
| SDA / MOSI | GPIO 5 |
| RES | GPIO 6 |
| DC | GPIO 7 |
| CS | GPIO 15 |
| BLK | GPIO 16 |

---

## 快速开始

### 1. 编译并烧录 ESP32 固件

1. 安装 Arduino IDE 与 ESP32 Arduino Core（支持 ESP32-S3 的版本）。
2. 安装以下库：`JPEGDEC`、`TFT_eSPI`（需按上方引脚配置 `User_Setup`，开启 ST7789、DMA，SPI 频率建议 62.5 MHz）、以及 Core 自带的 `WiFi` / `WebServer` / `DNSServer` / `ESPmDNS`。
3. 打开 `firmware/DeskPet/DeskPet.ino`，选择 ESP32-S3 开发板，编译并烧录。
4. 首次启动若未配置 WiFi 会进入 AP 模式：手机连接热点 `BongoCat`（密码 `12345678`），打开浏览器进入配网页面（或等待 Captive Portal 自动弹出），输入 2.4G WiFi 名称与密码。
5. 配网成功后屏幕显示 `Waiting for TCP` 以及 ESP32 的 IP 地址。

> 长按 BOOT 键约 5 秒可清除 WiFi 配置并重启；删除配置不代表开箱即可连 5G 频段，ESP32 仅支持 2.4G。

### 2. 运行 Python 桥接程序

环境要求：Python 3.10+，Windows / macOS / Linux 均可（本项目在 Windows 实测）。

```bash
cd bridge
python -m pip install -r requirements.txt
python 桌宠投屏工具.py
```

- Windows 下建议以管理员身份运行控制台，便于 mDNS 发现 `bongocat.local`；
- 无法自动发现 ESP32 时，程序会提示手动输入屏幕上的 IP；
- 启动后监听 `ws://0.0.0.0:8765`，并连接 ESP32 的 TCP 81 端口；
- 也提供了 PyInstaller 打包配置 `桌宠投屏工具.spec`，可自行构建 `桌宠投屏工具.exe`。

> 也可使用 ESP32-Work 中的预编译 `桌宠投屏工具.exe`（与本仓库 `bridge/桌宠投屏工具.py` 对应的版本），但需注意不要同时运行多个桥接进程，否则会因 8765 端口被占用而失败。

### 3. 运行 BongoCat（修改版 2.4.2）

推荐直接使用已编译好的 Windows 便携版（如目录中有 `bongocat-app.exe` 与 `resources/models` 一起分发即可）；如需自行编译：

- 工具链：Rust `1.97.1`（见 `bongocat/rust-toolchain.toml`），Windows x64 MSVC；
- 不需要 Node.js / npm / Tauri（2.4.2 已完全改为 Rust）。

```bash
cd bongocat
cargo build --release -p bongocat-app --features production --offline
```

编译产物：`target/release/bongocat-app.exe`。

运行前请确保可执行文件同级目录存在 `resources/models/`（仓库内的 `bongocat/resources/models` 可直接复制过去）：

```text
BongoCat-2.4.2/
├── bongocat-app.exe
└── resources/
    └── models/ ...
```

### 4. 使用步骤

1. 先启动 `桌宠投屏工具.py`（或对应 `桌宠投屏工具.exe`），看到 `WebSocket 服务已启动` 并等待前端连接；
2. 启动 `bongocat-app.exe`；
3. 打开 BongoCat 设置窗口 →「应用与系统」→ 打开 **「连接后端服务」**（默认关闭）；
4. 桥接控制台出现 `Bongo Cat 已连接` / `前端投屏模式: 全合成帧` 后，ESP32 屏幕从 `Waiting for TCP` 切换到桌宠画面；
5. 关闭开关即断开投屏，不影响 BongoCat 本地显示；退出程序可在托盘/任务栏图标操作。

---

## 投屏协议说明

### WebSocket（BongoCat ⇄ Python，`127.0.0.1:8765`）

文本消息（JSON）：

| `type` | 字段 | 说明 |
| --- | --- | --- |
| `composite` | `enabled: bool` | 2.4.2 前端握手；启用后二进制帧视为最终合成画面 |
| `keys` | `keys: [{path,x,y,width,height}]`, `mirror: bool` | 图层模式：按键图层路径与画布坐标、镜像标志 |
| `background` | `path: string` | 图层模式：背景图片原始绝对路径；空字符串表示清除背景 |

二进制消息：图层模式下为透明背景 RGBA 猫咪画布（WebP/PNG）；composite 模式下为 RGB PNG 最终画面（240×240）。

### TCP（Python → ESP32，端口 81，协议 v1）

24 字节小端包头（`protocol.h` 与 `桌宠投屏工具.py` 的 `struct.Struct('<2sBBHHHHIII')` 逐字节对齐）：

```text
magic[2]='BC' | ver=1 | type | x(uint16) | y(uint16) | w(uint16) | h(uint16)
| seq(uint32) | len(uint32) | crc32(payload)(uint32)
```

- `type`: `0=BC_FULL` 全屏 JPEG，`1=BC_TILE` 局部 JPEG（坐标 x/y/w/h 描述脏矩形），`2=BC_SOLID` 纯色填充（预留），`3=BC_PING` 心跳（预留）；
- 全帧/瓦片均为 240×240 坐标系下的 JPEG，payload 上限 20 KB（编码端超限自动降质量重编）；
- ESP32 接收端按 `magic + len` 定界并校验 CRC32，CRC 错误仅丢该帧、保持连接。

---

## BongoCat 2.4.2 移植改动说明

BongoCat v2.4.2 已由上游从 Tauri/JS 重构为纯 Rust：GPUI 做设置界面，Windows 使用原生 D3D11 overlay 渲染 Live2D。旧版前端的 WebSocket 采集代码无法直接迁移，因此在本仓库的 `bongocat/` 中做了如下修改（均为本项目的修改，不是上游原有功能）：

1. `crates/bongocat-overlay`：
   - `Cover`/`CapturedFrame` 增加公开的 `CastFrame`；
   - Windows D3D11 渲染器新增 `draw_casting()`：在 `Present` 前把 back buffer 拷贝到 staging 并映射回读，转换 premultiplied BGRA 为 straight-alpha RGBA8；
   - `ProductOverlaySession` 新增按需 `request_cast_capture()` / `take_cast_frame()`，仅当应用请求时抓帧，避免持续 GPU 回读。
2. `crates/bongocat-app/src/backend_cast.rs`（新增）：
   - 独立工作线程把合成帧等比缩放居中到 240×240 白底并编码为 RGB PNG；
   - 内置最小 RFC 6455 WebSocket 客户端连接 `ws://127.0.0.1:8765`，发送 `composite` 握手与二进制帧，处理 ping/close，约 55 ms 发送节流；
   - 支持开关控制：关闭时断开连接、清空队列、停止抓帧。
3. `crates/bongocat-app/src/main.rs`：在 Windows 主帧循环中每约 48 ms 请求抓帧（仅开关开启且桥接已连接时），并每 400 ms 轻量读取开关状态。
4. 设置与配置：`SystemConfig` 新增 `connect_backend: bool`（`serde(default)`，兼容旧配置）；设置界面「应用与系统」新增「连接后端服务」开关；同步更新设置协议/客户端/服务、错误码、9 种语言文案与快照字段。
5. `bridge/桌宠投屏工具.py`：增加 `composite` 握手与全合成帧处理路径；修复重连首帧为 `BC_TILE` 导致与等待页重叠的问题；其余保持原图层模式兼容。

> 上游 BongoCat 的 `AGENTS.md`、`docs/`、`plugins/` 等未改动；本次未执行 `git commit`/发布上游插件等操作。

---

## 开源协议与致谢

- **BongoCat（`bongocat/`）**：基于 [ayangweb/BongoCat](https://github.com/ayangweb/BongoCat) v2.4.2（commit `06318a5ad34ddba5b21647be83b50e73f43ce5df`）修改，原项目及本项目修改均遵循 **Apache License 2.0**。原始 `LICENSE` 保留在 `bongocat/LICENSE`，根目录 `LICENSE` 为同一协议文本；归属与修改声明见 [`NOTICE`](NOTICE)。这些修改不代表上游作者认可或维护。
- **Live2D Cubism Core 与预置模型资源**：`bongocat/vendor/` 与 `bongocat/resources/models/` 来自上游仓库，其使用受 Live2D Cubism SDK 相关许可及模型各自协议约束（详见上游仓库与 `bongocat/docs/cubism/`）。分发或商用前请自行确认合规。
- **ESP32 固件（`firmware/DeskPet`）与 Python 桥接（`bridge/`）**：本项目原创部分，同样以 Apache License 2.0 提供（见根目录 `LICENSE`）。
- 依赖库：`JPEGDEC`、`TFT_eSPI`、`websockets`、`Pillow`、`simplejpeg` 等遵循各自许可证。
- 感谢 [ayangweb/BongoCat](https://github.com/ayangweb/BongoCat) 提供的优秀开源桌宠项目。
