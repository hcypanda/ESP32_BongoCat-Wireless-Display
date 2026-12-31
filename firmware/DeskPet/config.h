#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>

// WiFi 配网超时（毫秒）
#define AP_TIMEOUT          120000
// TCP 客户端超时（毫秒）
#define CLIENT_TIMEOUT      3000
// 服务器重启间隔（毫秒）
#define SERVER_RESTART_INTERVAL 5000
// 接收超时（毫秒）
#define RECEIVE_TIMEOUT     1500

// JPEG 缓冲区大小
#define MAX_JPG_SIZE        (20 * 1024)

// 屏幕尺寸
#define DISPLAY_WIDTH       240
#define DISPLAY_HEIGHT      240

// WiFi 配网 AP 名称和密码
#define AP_SSID             "BongoCat"
#define AP_PASSWORD         "12345678"

// mDNS 域名
#define MDNS_HOSTNAME       "bongocat"

// 运行期性能日志开关（pipeline.cpp 里的 [perf] 每秒一行）。
// 115200 下每行约 100 字节，占用 ≈0.9% 的串口发送时间，本身开销可忽略；
// 但 Windows 串口监视器一旦选中文本（快速编辑模式）会阻塞写入，
// 进而拖住 displayTask。日常运行关掉，排查问题时改回 1。
// （[rx] 的丢帧/CRC/连接事件属于错误诊断，不受此开关控制，始终保留。）
#define PERF_LOG            0

#endif