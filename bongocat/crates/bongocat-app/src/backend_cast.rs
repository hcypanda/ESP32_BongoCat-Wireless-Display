//! Backend casting bridge for the ESP32 wireless screen.
//!
//! The overlay renderer hands over a composited RGBA frame on request. This
//! worker thread fits that frame onto a 240x240 white canvas, encodes it as
//! PNG, and pushes it to the local Python bridge (`ws://127.0.0.1:8765`) over
//! a minimal RFC 6455 client. The Python bridge keeps doing diffing, JPEG
//! encoding and the TCP/ESP32 protocol; it receives final composited frames
//! after the `composite` handshake instead of separate background/cat/key
//! layers.

use std::io::{self, Read, Write};
use std::net::{SocketAddr, TcpStream};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{RecvTimeoutError, SyncSender, TrySendError, sync_channel};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use bongocat_overlay::CastFrame;
use image::codecs::png::{CompressionType, FilterType, PngEncoder};
use image::imageops::FilterType as ResizeFilter;
use image::{ExtendedColorType, ImageEncoder, RgbaImage};

const BRIDGE_ADDR: ([u8; 4], u16) = ([127, 0, 0, 1], 8765);
const TARGET_SIDE: u32 = 240;
const RECONNECT_INTERVAL: Duration = Duration::from_secs(2);
/// Python accepts frames at ~50 ms arrival spacing; sending a little slower
/// keeps every frame inside its gate (same pacing as the old web frontend).
const SEND_INTERVAL: Duration = Duration::from_millis(55);
const MODE_MESSAGE: &str = r#"{"type":"composite","enabled":true}"#;

pub(crate) struct BackendCast {
    tx: SyncSender<CastFrame>,
    connected: Arc<AtomicBool>,
    enabled: Arc<AtomicBool>,
    shutdown: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

impl BackendCast {
    pub(crate) fn start() -> Self {
        let (tx, rx) = sync_channel(1);
        let connected = Arc::new(AtomicBool::new(false));
        let enabled = Arc::new(AtomicBool::new(false));
        let shutdown = Arc::new(AtomicBool::new(false));
        let thread = {
            let connected = Arc::clone(&connected);
            let enabled = Arc::clone(&enabled);
            let shutdown = Arc::clone(&shutdown);
            thread::Builder::new()
                .name("backend-cast".to_owned())
                .spawn(move || worker(rx, connected, enabled, shutdown))
                .ok()
        };
        Self {
            tx,
            connected,
            enabled,
            shutdown,
            thread,
        }
    }

    pub(crate) fn set_enabled(&self, enabled: bool) {
        self.enabled.store(enabled, Ordering::Release);
    }

    pub(crate) fn is_connected(&self) -> bool {
        self.connected.load(Ordering::Relaxed)
    }

    /// Offer a frame to the worker. A newer frame replaces an unsent older one;
    /// a full mailbox simply drops this frame so the loop never blocks.
    pub(crate) fn submit(&self, frame: CastFrame) {
        match self.tx.try_send(frame) {
            Ok(()) | Err(TrySendError::Full(_)) | Err(TrySendError::Disconnected(_)) => {}
        }
    }
}

impl Drop for BackendCast {
    fn drop(&mut self) {
        self.shutdown.store(true, Ordering::Release);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

fn worker(
    rx: std::sync::mpsc::Receiver<CastFrame>,
    connected: Arc<AtomicBool>,
    enabled: Arc<AtomicBool>,
    shutdown: Arc<AtomicBool>,
) {
    let mut socket: Option<WsClient> = None;
    let mut next_connect = Instant::now();
    let mut last_send = Instant::now() - SEND_INTERVAL;

    while !shutdown.load(Ordering::Acquire) {
        if !enabled.load(Ordering::Acquire) {
            if let Some(mut client) = socket.take() {
                let _ = client.send_close();
            }
            connected.store(false, Ordering::Relaxed);
            // Drop frames queued while disabled.
            while rx.try_recv().is_ok() {}
            thread::sleep(Duration::from_millis(30));
            continue;
        }
        if socket.is_none() {
            if Instant::now() >= next_connect {
                match WsClient::connect(BRIDGE_ADDR) {
                    Ok(mut client) => {
                        if client.send_text(MODE_MESSAGE).is_ok() {
                            connected.store(true, Ordering::Relaxed);
                            socket = Some(client);
                        } else {
                            next_connect = Instant::now() + RECONNECT_INTERVAL;
                        }
                    }
                    Err(_) => {
                        next_connect = Instant::now() + RECONNECT_INTERVAL;
                    }
                }
            }
            if socket.is_none() {
                thread::sleep(Duration::from_millis(50));
                continue;
            }
        }

        let incoming = rx.recv_timeout(Duration::from_millis(5));
        if let Some(client) = socket.as_mut() {
            if client.poll_incoming().is_err() {
                connected.store(false, Ordering::Relaxed);
                socket = None;
                next_connect = Instant::now() + RECONNECT_INTERVAL;
                continue;
            }
        }

        let Some(first) = (match incoming {
            Ok(frame) => Some(frame),
            Err(RecvTimeoutError::Timeout) => None,
            Err(RecvTimeoutError::Disconnected) => break,
        }) else {
            continue;
        };

        // Keep only the newest queued frame.
        let mut latest = first;
        while let Ok(frame) = rx.try_recv() {
            latest = frame;
        }

        let payload = match encode_frame(latest) {
            Ok(payload) => payload,
            Err(error) => {
                let _ = writeln!(io::stderr(), "backend cast encode failed: {error}");
                continue;
            }
        };

        // Pace from the previous send, after encoding: encoding time counts
        // toward the interval instead of stretching every frame by it.
        let elapsed = last_send.elapsed();
        if elapsed < SEND_INTERVAL {
            thread::sleep(SEND_INTERVAL - elapsed);
        }
        if shutdown.load(Ordering::Acquire) {
            break;
        }

        let mut failed = false;
        if let Some(client) = socket.as_mut() {
            if client.send_binary(&payload).is_err() || client.poll_incoming().is_err() {
                failed = true;
            }
        }
        if failed {
            connected.store(false, Ordering::Relaxed);
            socket = None;
            next_connect = Instant::now() + RECONNECT_INTERVAL;
        } else {
            last_send = Instant::now();
        }
    }

    connected.store(false, Ordering::Relaxed);
    if let Some(client) = socket.as_mut() {
        let _ = client.send_close();
    }
}

/// Flatten a straight-alpha RGBA frame onto a 240x240 white canvas, centered
/// and aspect-fitted, then encode it as a lossless PNG.
fn encode_frame(frame: CastFrame) -> Result<Vec<u8>, String> {
    let (width, height) = (frame.width, frame.height);
    if width == 0 || height == 0 {
        return Err("empty cast frame".to_owned());
    }
    let image = RgbaImage::from_raw(width, height, frame.pixels)
        .ok_or_else(|| "cast frame buffer does not match its dimensions".to_owned())?;

    let scale = f64::from(TARGET_SIDE) / f64::from(width.max(height));
    let target_width = ((f64::from(width) * scale).round() as u32).clamp(1, TARGET_SIDE);
    let target_height = ((f64::from(height) * scale).round() as u32).clamp(1, TARGET_SIDE);
    let resized = if (target_width, target_height) == (width, height) {
        image
    } else {
        image::imageops::resize(&image, target_width, target_height, ResizeFilter::Triangle)
    };

    let side = TARGET_SIDE as usize;
    let mut rgb = vec![255_u8; side * side * 3];
    let offset_x = (TARGET_SIDE - target_width) / 2;
    let offset_y = (TARGET_SIDE - target_height) / 2;
    for y in 0..target_height {
        for x in 0..target_width {
            let pixel = resized.get_pixel(x, y);
            let alpha = u32::from(pixel[3]);
            let blend = |channel: u8| -> u8 {
                ((u32::from(channel) * alpha + 255 * (255 - alpha) + 127) / 255) as u8
            };
            let index = ((offset_y + y) as usize * side + (offset_x + x) as usize) * 3;
            rgb[index] = blend(pixel[0]);
            rgb[index + 1] = blend(pixel[1]);
            rgb[index + 2] = blend(pixel[2]);
        }
    }

    let mut out = Vec::new();
    PngEncoder::new_with_quality(&mut out, CompressionType::Fast, FilterType::NoFilter)
        .write_image(
            &rgb,
            TARGET_SIDE,
            TARGET_SIDE,
            ExtendedColorType::Rgb8,
        )
        .map_err(|error| error.to_string())?;
    Ok(out)
}

/// Minimal masked client; only the handful of frame kinds the bridge server
/// sends (ping / close / text) are parsed.
struct WsClient {
    stream: TcpStream,
    read_buf: Vec<u8>,
    mask_seed: u64,
}

impl WsClient {
    fn connect((octets, port): ([u8; 4], u16)) -> io::Result<Self> {
        let address = SocketAddr::from((octets, port));
        let mut stream = TcpStream::connect_timeout(&address, Duration::from_millis(400))?;
        stream.set_nodelay(true)?;
        stream.set_read_timeout(Some(Duration::from_millis(60)))?;
        stream.set_write_timeout(Some(Duration::from_millis(1000)))?;

        let seed = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_or(0x9E37_79B9_7F4A_7C15, |time| {
                time.as_nanos() as u64 ^ (u64::from(std::process::id()) << 32)
            });
        let mut nonce = [0_u8; 16];
        let mut state = seed | 1;
        for byte in &mut nonce {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            *byte = (state & 0xff) as u8;
        }
        let key = base64(&nonce);
        let request = format!(
            "GET / HTTP/1.1\r\nHost: 127.0.0.1:8765\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        );
        stream.write_all(request.as_bytes())?;
        stream.flush()?;

        let mut read_buf = Vec::new();
        let deadline = Instant::now() + Duration::from_secs(1);
        let header_end = loop {
            if let Some(position) = read_buf
                .windows(4)
                .position(|window| window == b"\r\n\r\n")
            {
                break position + 4;
            }
            if Instant::now() >= deadline {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "websocket handshake timed out",
                ));
            }
            let mut chunk = [0_u8; 512];
            match stream.read(&mut chunk) {
                Ok(0) => {
                    return Err(io::Error::new(
                        io::ErrorKind::UnexpectedEof,
                        "bridge closed during handshake",
                    ));
                }
                Ok(count) => read_buf.extend_from_slice(&chunk[..count]),
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
                    ) => {}
                Err(error) => return Err(error),
            }
        };
        let head = String::from_utf8_lossy(&read_buf[..header_end]);
        if !head.starts_with("HTTP/1.1 101") {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "bridge rejected websocket upgrade",
            ));
        }
        let rest = read_buf.split_off(header_end);
        read_buf = rest;
        stream.set_read_timeout(Some(Duration::from_millis(1)))?;
        Ok(Self {
            stream,
            read_buf,
            mask_seed: seed,
        })
    }

    fn send_text(&mut self, text: &str) -> io::Result<()> {
        self.send_frame(0x1, text.as_bytes())
    }

    fn send_binary(&mut self, payload: &[u8]) -> io::Result<()> {
        self.send_frame(0x2, payload)
    }

    fn send_close(&mut self) -> io::Result<()> {
        self.send_frame(0x8, &[])
    }

    fn send_pong(&mut self, payload: &[u8]) -> io::Result<()> {
        self.send_frame(0xA, payload)
    }

    fn send_frame(&mut self, opcode: u8, payload: &[u8]) -> io::Result<()> {
        let mut frame = Vec::with_capacity(payload.len() + 14);
        frame.push(0x80 | opcode);
        let length = payload.len();
        if length < 126 {
            frame.push(0x80 | length as u8);
        } else if length <= u16::MAX as usize {
            frame.push(0x80 | 126);
            frame.extend_from_slice(&(length as u16).to_be_bytes());
        } else {
            frame.push(0x80 | 127);
            frame.extend_from_slice(&(length as u64).to_be_bytes());
        }
        let mut mask_state = self.mask_seed.rotate_left(17) | 1;
        let mut mask = [0_u8; 4];
        for byte in &mut mask {
            mask_state ^= mask_state << 13;
            mask_state ^= mask_state >> 7;
            mask_state ^= mask_state << 17;
            *byte = (mask_state & 0xff) as u8;
        }
        frame.extend_from_slice(&mask);
        let start = frame.len();
        frame.extend(payload.iter().enumerate().map(|(index, byte)| byte ^ mask[index % 4]));
        self.stream.write_all(&frame[..start])?;
        self.stream.write_all(&frame[start..])?;
        self.stream.flush()
    }

    /// Read whatever the server sent and answer control frames. Partial or
    /// interleaved TCP reads stay buffered for the next call.
    fn poll_incoming(&mut self) -> io::Result<()> {
        let mut chunk = [0_u8; 1024];
        loop {
            match self.stream.read(&mut chunk) {
                Ok(0) => {
                    return Err(io::Error::new(
                        io::ErrorKind::UnexpectedEof,
                        "bridge closed the connection",
                    ));
                }
                Ok(count) => self.read_buf.extend_from_slice(&chunk[..count]),
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
                    ) =>
                {
                    break;
                }
                Err(error) => return Err(error),
            }
        }
        loop {
            let Some(header) = parse_frame_header(&self.read_buf)? else {
                return Ok(());
            };
            if self.read_buf.len() < header.total {
                return Ok(());
            }
            let payload = self.read_buf[header.start..header.total].to_vec();
            self.read_buf.drain(..header.total);
            match header.opcode {
                0x9 => self.send_pong(&payload)?,
                0x8 => {
                    return Err(io::Error::new(
                        io::ErrorKind::ConnectionAborted,
                        "bridge sent close",
                    ));
                }
                _ => {}
            }
        }
    }
}

struct FrameHeader {
    opcode: u8,
    start: usize,
    total: usize,
}

fn parse_frame_header(buffer: &[u8]) -> io::Result<Option<FrameHeader>> {
    if buffer.len() < 2 {
        return Ok(None);
    }
    let opcode = buffer[0] & 0x0f;
    let masked = buffer[1] & 0x80 != 0;
    let short = buffer[1] & 0x7f;
    let (mut offset, length) = match short {
        126 => {
            if buffer.len() < 4 {
                return Ok(None);
            }
            (4, usize::from(u16::from_be_bytes([buffer[2], buffer[3]])))
        }
        127 => {
            if buffer.len() < 10 {
                return Ok(None);
            }
            let mut bytes = [0_u8; 8];
            bytes.copy_from_slice(&buffer[2..10]);
            (
                10,
                usize::try_from(u64::from_be_bytes(bytes))
                    .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "frame too large"))?,
            )
        }
        value => (2, usize::from(value)),
    };
    if masked {
        offset += 4;
    }
    if buffer.len() < offset {
        return Ok(None);
    }
    let start = offset;
    let total = start
        .checked_add(length)
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "frame length overflow"))?;
    Ok(Some(FrameHeader {
        opcode,
        start,
        total,
    }))
}

fn base64(data: &[u8]) -> String {
    const TABLE: &[u8; 64] =
        b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(data.len().div_ceil(3) * 4);
    for chunk in data.chunks(3) {
        let first = u32::from(chunk[0]);
        let second = chunk.get(1).map_or(0, |byte| u32::from(*byte));
        let third = chunk.get(2).map_or(0, |byte| u32::from(*byte));
        let triple = (first << 16) | (second << 8) | third;
        out.push(TABLE[((triple >> 18) & 0x3f) as usize] as char);
        out.push(TABLE[((triple >> 12) & 0x3f) as usize] as char);
        if chunk.len() > 1 {
            out.push(TABLE[((triple >> 6) & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
        if chunk.len() > 2 {
            out.push(TABLE[(triple & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
    }
    out
}
