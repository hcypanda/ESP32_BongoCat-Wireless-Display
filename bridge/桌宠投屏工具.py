import asyncio
import websockets
import json
import time
import os
import io
import socket
import struct
import threading
import sys
import zlib
from PIL import Image, ImageChops, ImageOps

# ---------- 协议（必须与 ESP32 端 protocol.h 逐字节对齐）----------
#   线上格式：24 字节包头 + payload
#   magic[2] | ver | type | x | y | w | h | seq | len | crc
#   '<' = 小端且不带对齐填充，正好 2+1+1+2*4+4*3 = 24 字节
BC_MAGIC = b'BC'
BC_VERSION = 1
BC_FULL, BC_TILE, BC_SOLID, BC_PING = 0, 1, 2, 3
HDR = struct.Struct('<2sBBHHHHIII')


def pack_frame(ftype, payload, seq, x=0, y=0, w=0, h=0):
    """按 BC 协议打包一帧：24 字节包头 + payload，CRC32 覆盖 payload。"""
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    return HDR.pack(BC_MAGIC, BC_VERSION, ftype, x, y, w, h, seq, len(payload), crc) + payload


# ---------- 重采样滤镜（兼容 Pillow 9.1 前后的 API）----------
try:
    _RESAMPLE = Image.Resampling.BILINEAR
except AttributeError:          # Pillow < 9.1
    _RESAMPLE = Image.BILINEAR


# ---------- 快速 JPEG 编码（可选）----------
# simplejpeg 约 0.4 ms，Pillow 约 1.8 ms（240×240 q70）。
# 没装就自动回退 Pillow，不影响功能。
try:
    import numpy as np
    import simplejpeg
    _HAS_FAST_JPEG = True
except Exception:
    _HAS_FAST_JPEG = False


def encode_jpeg(img, quality=70):
    """把 RGB 图编码成 JPEG bytes。"""
    if _HAS_FAST_JPEG:
        return simplejpeg.encode_jpeg(np.asarray(img, dtype=np.uint8),
                                      quality=quality, colorspace='RGB')
    buf = io.BytesIO()
    img.save(buf, format='JPEG', quality=quality)
    return buf.getvalue()


# ESP32 端 MAX_JPG_SIZE = 20 KB（DeskPet/config.h），这里留 1 KB 余量。
# 超长的帧会被 ESP32 判为非法包头并丢弃（不会崩，但会掉帧），
# 所以在编码端兜一道：超了就自动降质量重编。
MAX_PAYLOAD = 19 * 1024


def encode_jpeg_capped(img, quality=None, cap=MAX_PAYLOAD):
    # 注意：quality 不能用 JPEG_QUALITY 做默认值 —— 默认参数在函数定义时求值，
    # 而 JPEG_QUALITY 定义在文件更下面，那样会直接 NameError。
    if quality is None:
        quality = JPEG_QUALITY
    data = encode_jpeg(img, quality=quality)
    if len(data) <= cap:
        return data
    for q in (60, 50, 40, 30):
        data = encode_jpeg(img, quality=q)
        if len(data) <= cap:
            print(f"⚠️ 一帧超过 {cap // 1024} KB，质量自动降到 q{q}（{len(data)} B）")
            return data
    print(f"⚠️ 即使 q30 仍超过 {cap // 1024} KB（{len(data)} B），ESP32 会丢弃该帧")
    return data


# ---------- 资源路径处理（支持 PyInstaller 打包） ----------
def resource_path(relative_path):
    """获取资源文件的绝对路径，支持开发环境和 PyInstaller 打包"""
    try:
        base_path = sys._MEIPASS
    except AttributeError:
        base_path = os.path.dirname(os.path.abspath(__file__))
    return os.path.join(base_path, relative_path)

# ---------- 自动发现 ESP32（使用系统 mDNS） ----------
def discover_esp32():
    try:
        ip = socket.gethostbyname('bongocat.local')
        print(f"✅ 发现 ESP32: {ip}")
        return ip
    except socket.gaierror:
        print("⚠️ 无法解析 bongocat.local")
        return None

def get_valid_esp32_ip():
    ip = discover_esp32()
    if ip:
        return ip

    print("⚠️ 未自动发现 ESP32，请手动输入 IP 地址")
    while True:
        user_input = input("请输入 IP 地址（输入 q 退出）: ").strip()
        if user_input.lower() == 'q':
            print("已退出")
            sys.exit(0)
        parts = user_input.split('.')
        if len(parts) == 4 and all(p.isdigit() and 0 <= int(p) <= 255 for p in parts):
            return user_input
        else:
            print("❌ IP 格式无效，请重新输入")

# ---------- 初始化全局变量 ----------
current_bg_path = None
keys_info = []
tcp_sock = None
tcp_lock = threading.Lock()

# 后台任务的强引用。
# asyncio 只对 create_task 的结果持弱引用，不保存引用的话任务可能在执行中途
# 被 GC 回收（官方文档明确警告）。
_bg_tasks = set()


def _spawn(coro):
    t = asyncio.create_task(coro)
    _bg_tasks.add(t)
    t.add_done_callback(_bg_tasks.discard)
    return t

ESP32_IP = get_valid_esp32_ip()
print(f"使用 ESP32 IP: {ESP32_IP}")

ESP32_PORT = 81

# ---------- 屏幕尺寸 ----------
DISPLAY_WIDTH = 240
DISPLAY_HEIGHT = 240
SEND_INTERVAL = 0.05  # 20 FPS
JPEG_QUALITY = 70

# ---------- 阶段 3：脏矩形差分 ----------
KEY_INTERVAL = 2.0    # 每 2 秒（且有变化时）强制一次全帧，兜住所有漏网的残影

# 运行期发送统计开关（每 2 秒一行 [tx]）。
# 关掉不影响任何功能。开着时注意 Windows 控制台的"快速编辑"：在窗口里
# 选中文本会让 print 阻塞，进而卡住整个 asyncio 事件循环（画面直接停住）。
TX_STATS = False
FULL_RATIO   = 0.75   # 脏区面积超过屏幕的 75% 才退回全帧。
                      # 定 0.55 会误伤"整只猫上下浮动"这种场景（约 57% 面积），
                      # 那时发瓦片仍然比全帧省 40%+，不该退化。
ALIGN        = 16     # 必须 16 对齐：4:2:0 的 MCU 是 16×16
MARGIN       = 16     # 脏区外扩一圈，让 JPEG 块效应的接缝落在"本来就不变"的像素上


# =============================================================================
#  图层缓存
#
#  旧实现每帧都做 Image.open(path) + convert('RGBA') + resize(LANCZOS)：
#  20 FPS × 2 个按键 = 每秒 40 次磁盘打开 + PNG 解码 + 高质量重采样，
#  单帧 3~10 ms 全耗在"读一个根本不会变的文件"上。
#
#  这里按 (路径, mtime, 目标尺寸) 缓存已经缩放好的图层，命中后是纯内存引用，
#  开销接近 0；文件被改写（mtime 变）会自动失效。
# =============================================================================
class LayerCache:
    def __init__(self, max_items=64):
        self._cache = {}
        self._max = max_items

    def get(self, path, size):
        if not path:
            return None
        try:
            st = os.stat(path)
        except OSError as e:
            print(f"⚠️ 图层不存在: {path} - {e}")
            return None

        key = (path, st.st_mtime_ns, size)
        img = self._cache.get(key)
        if img is not None:
            return img

        try:
            img = Image.open(path).convert('RGBA')
        except Exception as e:
            print(f"⚠️ 载入失败: {path} - {e}")
            return None

        # 只缩放一次；0.63 倍缩放下 BILINEAR 与 LANCZOS 肉眼几乎无差，但快 3~5 倍
        img = img.resize(size, _RESAMPLE)

        if len(self._cache) >= self._max:
            self._cache.clear()      # 图层数量很少，直接整体清空最简单
        self._cache[key] = img
        return img


# =============================================================================
#  合成器
#
#  旧流程（每帧）：
#      380×220 新建 RGB → 贴背景 → 贴猫 → 逐个按键"开文件+重采样"+贴
#      → 整体 LANCZOS 缩到 240×139 → 贴到 240×240 白底 → JPEG
#  新流程（每帧）：
#      base.copy() → 猫缩放一次(BILINEAR) → 贴已缓存的按键(预缩放) → JPEG
#
#  base（背景底板）只在"背景变化 / 画布尺寸变化"时重建。
#  按键的几何按"画布 → 屏幕"的同一比例换算（含居中偏移），视觉效果与原实现一致。
# =============================================================================
class Compositor:
    def __init__(self, w, h):
        self.W, self.H = w, h
        self.cw, self.ch = 380, 220      # 画布尺寸，收到第一帧后以实际为准
        self.scale = 1.0
        self.cat_w = self.cat_h = 0
        self.cat_x = self.cat_y = 0
        self.layers = LayerCache()
        self._bg = None                  # 原始背景 RGBA（未缩放）
        self._base = None
        self._layout_dirty = True
        self.frame = None                # 最近一次 compose() 的结果（diff_rect 的"当前帧"）
        self.prev_img = None             # 上一帧"已经发到屏幕上"的画面（阶段 3 的 Diff 基准）
        self.mirror = False              # 镜像开关，由前端的 keys 消息同步过来
        self._recompute_layout()
        self._rebuild_base()

    # ---------------- 布局 ----------------
    def _recompute_layout(self):
        self.scale = min(self.W / self.cw, self.H / self.ch)
        self.cat_w = int(self.cw * self.scale)
        self.cat_h = int(self.ch * self.scale)
        self.cat_x = (self.W - self.cat_w) // 2
        self.cat_y = (self.H - self.cat_h) // 2
        self._layout_dirty = True

    def _rebuild_base(self):
        base = Image.new('RGB', (self.W, self.H), (255, 255, 255))
        if self._bg is not None:
            bg = self._bg
            if bg.size != (self.cat_w, self.cat_h):
                bg = bg.resize((self.cat_w, self.cat_h), _RESAMPLE)
            base.paste(bg, (self.cat_x, self.cat_y), bg)
        self._base = base
        self._layout_dirty = False

    def set_background(self, rgba):
        """传入原始（未缩放）背景 RGBA，缩放在这里只做一次。"""
        self._bg = rgba
        self._rebuild_base()

    def clear_background(self):
        self._bg = None
        self._rebuild_base()

    def _ensure_layout(self, cw, ch):
        if (cw, ch) != (self.cw, self.ch):
            self.cw, self.ch = cw, ch
            self.prev_img = None          # 尺寸变了，旧基准作废 → 下一帧发全帧
            self._recompute_layout()
        if self._layout_dirty:
            self._rebuild_base()

    # ---------------- 每帧合成 ----------------
    def compose(self, cat_rgba, keys):
        self._ensure_layout(cat_rgba.width, cat_rgba.height)

        frame = self._base.copy()        # 172 KB memcpy，约 30 µs

        cat = cat_rgba
        if cat.size != (self.cat_w, self.cat_h):
            cat = cat.resize((self.cat_w, self.cat_h), _RESAMPLE)
        frame.paste(cat, (self.cat_x, self.cat_y), cat)

        for k in keys:
            path = k.get('path')
            if not path:
                continue
            try:
                dw = int(int(k['width']) * self.scale)
                dh = int(int(k['height']) * self.scale)
                if dw <= 0 or dh <= 0:
                    continue
                img = self.layers.get(path, (dw, dh))
                if img is None:
                    continue
                dx = int(int(k['x']) * self.scale) + self.cat_x
                dy = int(int(k['y']) * self.scale) + self.cat_y
                frame.paste(img, (dx, dy), img)
            except (KeyError, ValueError, TypeError) as e:
                print(f"⚠️ 按键合成失败: {path} - {e}")

        # 【mirror】整帧水平翻转放在最后一步：背景、猫、按键都是在"未翻转"的
        # 坐标系里拼好的（前端传的按键坐标也还原到了未翻转空间），最后整体翻转，
        # 效果就等于桌面上外层容器 -scale-x-100 的镜像显示。
        if self.mirror:
            frame = ImageOps.mirror(frame)

        self.frame = frame               # 供 diff_rect() 使用
        return frame

    def set_mirror(self, enabled):
        """镜像开关。切换时整帧翻转，diff_rect 会自然检测到全屏差异 → 下一帧发全帧。"""
        enabled = bool(enabled)
        if enabled != self.mirror:
            self.mirror = enabled
            print(f"🪞 镜像模式: {'开' if enabled else '关'}")

    # ---------------- 脏矩形差分（阶段 3）----------------
    def diff_rect(self, align=ALIGN, margin=MARGIN):
        """
        和"上一帧已发送的画面"比较，返回 16 对齐、外扩 margin 之后的矩形
        (x, y, w, h)；画面完全没变返回 None。

        实现上用 ImageChops.difference + getbbox()（都是 C 实现，约 0.3 ms），
        不依赖 numpy —— 只有可选的 simplejpeg 才需要 numpy。

        注意：这里**不更新** prev_img。只有发送成功后才能 commit()，
        否则一旦这一帧发送失败，这块差异就永远补不上了（屏幕上留残影）。
        """
        if self.prev_img is None or self.frame is None:
            return None
        if self.prev_img.size != self.frame.size:
            return None                      # 画布尺寸变了，Diff 没有意义，强制全帧

        bbox = ImageChops.difference(self.frame, self.prev_img).getbbox()
        if bbox is None:
            return None                      # 逐像素完全相同

        x0, y0, x1, y1 = bbox
        # 向外对齐到 MCU 网格，再外扩 margin
        x0 = max(0, ((x0 - margin) // align) * align)
        y0 = max(0, ((y0 - margin) // align) * align)
        x1 = min(self.W, -((-(x1 + margin)) // align) * align)
        y1 = min(self.H, -((-(y1 + margin)) // align) * align)
        # 保底：至少一个 MCU 宽/高，避免退化成长条
        if x1 - x0 < align:
            x1 = min(self.W, x0 + align)
        if y1 - y0 < align:
            y1 = min(self.H, y0 + align)
        return x0, y0, x1 - x0, y1 - y0

    def commit(self):
        """记录"这一帧已经发到屏幕上了"，作为下一帧 Diff 的基准（不拷贝，只存引用）。"""
        self.prev_img = self.frame


compositor = Compositor(DISPLAY_WIDTH, DISPLAY_HEIGHT)


# ---------- TCP 连接与发送 ----------
def get_tcp_socket():
    global tcp_sock
    with tcp_lock:
        if tcp_sock is None:
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                # 阶段 1 修复：Python 端此前一直没开 TCP_NODELAY。
                # 一帧 JPEG 会被拆成多个 MSS 段，最后一段小于 MSS 时 Nagle 会等
                # 前一段的 ACK；对端 lwIP 若延迟 ACK，单帧最多多 40 ms 抖动。
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                s.settimeout(2)
                s.connect((ESP32_IP, ESP32_PORT))
                tcp_sock = s
                print(f"✅ TCP 连接到 ESP32 成功: {ESP32_IP}:{ESP32_PORT}")
                # 【阶段 4 残影修复】新连接时作废 Diff 基准。
                # 重连期间 ESP32 可能刚画过"等待 TCP"/"WiFi 已连接"状态页，
                # 屏幕内容和 prev_img 已经不是一回事了 —— 必须让下一帧发全帧。
                compositor.prev_img = None
            except Exception as e:
                print(f"❌ TCP 连接失败: {e}")
                tcp_sock = None
        return tcp_sock

_UNSET = object()


def send_to_esp32(packet, sock=_UNSET):
    """
    把已打包好的帧发到指定的 TCP 连接。

    【修复“Waiting for TCP 与投屏画面重叠”】
    旧逻辑在 send_to_esp32() 内部才调用 get_tcp_socket()：重连时 get_tcp_socket()
    会把 compositor.prev_img 置 None（新连接首帧必须发全帧），但调用方早在此之前
    就已经按旧基准把这一帧算成了 BC_TILE 脏矩形。于是新连接上的第一包是一块
    小瓦片，只覆盖脏区，ESP32 上残留的“Waiting for TCP”文字与投屏画面重叠。

    现在由调用方在计算 diff/force_full **之前**先调用 get_tcp_socket() 并传入，
    重连后 prev_img 已作废 → 本帧必然走全帧路径，第一包就是 BC_FULL。
    不传 sock 时保持旧行为（内部自行获取）。
    """
    global tcp_sock
    if sock is _UNSET:
        sock = get_tcp_socket()
    if sock is None:
        return False
    try:
        sock.sendall(packet)
        return True
    except Exception as e:
        print(f"⚠️ 发送失败: {e}, 尝试重连")
        with tcp_lock:
            if tcp_sock is sock:
                try:
                    tcp_sock.close()
                except OSError:
                    pass
                tcp_sock = None
        return False

# ---------- 路径解析（直接返回原始路径，不再尝试从 assets 加载） ----------
def resolve_resource_path(full_path):
    """
    直接返回原始路径，不进行 assets 映射。
    注意：如果路径是相对路径，打包后 exe 的工作目录可能不在文件所在处，
    建议使用绝对路径或将资源文件放在 exe 同目录下。
    """
    if not full_path:
        return None
    # 直接返回原始路径
    return full_path

# ---------- 背景加载 ----------
def load_background_sync(bg_path):
    """
    在后台线程里读图（大图解码慢，不能卡事件循环）。
    注意：这里不再做缩放 —— 缩放到最终坐标系的工作交给 Compositor，
    因为只有它知道当前画布尺寸和居中偏移。
    """
    try:
        if not bg_path or not os.path.exists(bg_path):
            return None
        return Image.open(bg_path).convert('RGBA')
    except Exception as e:
        print(f"❌ 加载背景失败: {bg_path} - {e}")
        return None

async def update_background(bg_path):
    global current_bg_path
    actual_path = resolve_resource_path(bg_path)  # 现在就是原始路径
    if not actual_path or not os.path.exists(actual_path):
        print(f"⚠️ 背景文件不存在，使用白色背景")
        compositor.clear_background()
        current_bg_path = None
        return

    loop = asyncio.get_running_loop()
    bg = await loop.run_in_executor(None, load_background_sync, actual_path)
    if bg is not None:
        compositor.set_background(bg)
        current_bg_path = actual_path
        print(f"✅ 背景已更新: {actual_path}")
    else:
        compositor.clear_background()
        current_bg_path = None

# ---------- WebSocket 处理器 ----------
async def handler(websocket):
    global keys_info, current_bg_path
    print("Bongo Cat 已连接")

    last_send_time = 0.0
    last_key_time = 0.0
    seq = 0
    # 新版纯 Rust BongoCat 会在连接后发送 {"type":"composite","enabled":true}，
    # 之后二进制消息就是已经合成好（背景+猫+按键+镜像）的 240×240 完整画面；
    # 旧版 Tauri 前端不发这条消息，仍走下面的图层合成路径，两者互不影响。
    composite_mode = False

    # 阶段 3：发送统计（每 2 秒一行，和 ESP32 的 [perf] 对照看）
    tx_win_start = time.time()
    tx_bytes = 0
    tx_full = 0
    tx_tile = 0

    try:
        async for message in websocket:
            if isinstance(message, str):
                try:
                    data = json.loads(message)
                    msg_type = data.get('type')
                    if msg_type == 'composite':
                        composite_mode = bool(data.get('enabled', True))
                        print("🖼️ 前端投屏模式:", "全合成帧" if composite_mode else "图层合成")
                    elif msg_type == 'keys':
                        keys_info = data.get('keys', [])
                        # 【mirror 协议】前端在每个 keys 消息里带 mirror 标志
                        compositor.set_mirror(data.get('mirror', False))
                    elif msg_type == 'background':
                        bg_path = data.get('path')
                        if bg_path:
                            _spawn(update_background(bg_path))
                        else:
                            compositor.clear_background()
                            current_bg_path = None
                except json.JSONDecodeError:
                    print("⚠️ 无效 JSON")
                continue

            if isinstance(message, bytes):
                # 先做节流判断再解码：旧代码先 Image.open 再判断间隔，
                # 每个被丢弃的帧都白解码一次 PNG。
                now = time.time()
                if now - last_send_time < SEND_INTERVAL:
                    continue

                # 【重连首帧必须是全帧】先确保 TCP 连接（重连时 get_tcp_socket()
                # 会把 compositor.prev_img 置 None），再做下面基于 prev_img 的
                # diff_rect()/force_full 判断 —— 否则新连接第一包可能是 BC_TILE，
                # 只覆盖脏区，ESP32 的“Waiting for TCP”页面残影会与画面重叠。
                sock = get_tcp_socket()

                if composite_mode:
                    # 新版纯 Rust 前端发来的已经是最终合成画面（RGB，240×240 或任意尺寸），
                    # 直接作为当前帧参与下面的差分/JPEG/ESP32 发送流程。
                    frame = Image.open(io.BytesIO(message)).convert('RGB')
                    if frame.size != (compositor.W, compositor.H):
                        fitted = ImageOps.contain(frame, (compositor.W, compositor.H), _RESAMPLE)
                        canvas = Image.new('RGB', (compositor.W, compositor.H), (255, 255, 255))
                        canvas.paste(fitted, ((compositor.W - fitted.width) // 2,
                                              (compositor.H - fitted.height) // 2))
                        frame = canvas
                    compositor.frame = frame
                else:
                    cat_img = Image.open(io.BytesIO(message)).convert('RGBA')
                    actual_w, actual_h = cat_img.size

                    if actual_w != compositor.cw or actual_h != compositor.ch:
                        print(f"📏 Canvas 尺寸更新为: {actual_w}x{actual_h}")
                        if current_bg_path is not None:
                            # 画布尺寸变了，背景与按键缓存都要按新比例重建
                            _spawn(update_background(current_bg_path))

                    frame = compositor.compose(cat_img, keys_info)

                # ---- 阶段 3：脏矩形差分 ----
                rect = compositor.diff_rect()
                need_key = (now - last_key_time) >= KEY_INTERVAL

                # 【阶段 4 残影修复】画面没变也要每 KEY_INTERVAL 发一次全帧。
                # 旧逻辑在这里直接 continue，于是只要"屏幕内容和 prev_img 不一致"
                # （ESP32 画过配网页/等待页、或某一帧解码失败），而猫又不动，
                # 就永远没有机会纠正 —— 残影会一直挂在那里直到下次有动作。
                if compositor.prev_img is not None and rect is None and not need_key:
                    # 画面逐像素完全没变：什么都不发（既省带宽，也省 ESP32 一次解码）
                    last_send_time = now
                    continue

                force_full = (rect is None) or need_key \
                    or (rect[2] * rect[3] > compositor.W * compositor.H * FULL_RATIO)

                if force_full:
                    payload = encode_jpeg_capped(frame)
                    packet = pack_frame(BC_FULL, payload, seq,
                                        0, 0, compositor.W, compositor.H)
                else:
                    x, y, w, h = rect
                    tile = frame.crop((x, y, x + w, y + h))
                    payload = encode_jpeg_capped(tile)
                    packet = pack_frame(BC_TILE, payload, seq, x, y, w, h)

                if send_to_esp32(packet, sock):
                    compositor.commit()      # 只有发成功才更新 Diff 基准
                    seq += 1
                    tx_bytes += len(packet)
                    if force_full:
                        tx_full += 1
                        last_key_time = now
                    else:
                        tx_tile += 1
                else:
                    print("⚠️ 发送失败，等待重连")

                last_send_time = now

                # 每 2 秒打印一次发送统计，方便和 ESP32 的 [perf] 对照
                if TX_STATS and (now - tx_win_start >= 2.0):
                    span = now - tx_win_start
                    n = tx_full + tx_tile
                    print(f"[tx] {n / span:.1f} fps  全帧 {tx_full}  瓦片 {tx_tile}  "
                          f"平均 {tx_bytes / max(n, 1) / 1024:.1f} KB/帧  "
                          f"{tx_bytes / span / 1024:.0f} KB/s")
                    tx_win_start = now
                    tx_bytes = 0
                    tx_full = 0
                    tx_tile = 0

    except websockets.exceptions.ConnectionClosed:
        print("Bongo Cat 断开连接")
    except Exception as e:
        print(f"❌ 处理异常: {e}")

# ---------- 主函数 ----------
async def main():
    async with websockets.serve(handler, "0.0.0.0", 8765, ping_interval=20, ping_timeout=60):
        print("WebSocket 服务已启动，监听 ws://0.0.0.0:8765")
        print("等待前端连接...")
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())
