#ifndef GLOBALS_H
#define GLOBALS_H

// 前向声明 File，解决 JPEGDEC.h 中 open(File&) 的编译问题
class File;

#include <WiFi.h>
#include <TFT_eSPI.h>
#include "JPEGDEC.h"


extern TFT_eSPI tft;
extern JPEGDEC jpeg;

// WiFi 凭证
extern String storedSSID;
extern String storedPassword;
extern bool hasWiFiConfig;

// TCP 客户端
// 【阶段 2】client / tcpServer 归 tcpRxTask 独占访问，
// 其他任务只能通过 requestTcpRestart() 投递请求，不要直接使用。
extern WiFiServer tcpServer;
extern WiFiClient client;

// 状态变量
// 【阶段 2】原来这里还有 bufferA/bufferB/currentRecv/currentDecode/recvIndex/
// frameSize/frameReady/decodeDone/receiving/receiveStartTime/lastClientDataTime/
// lastServerAcceptAttempt/lastFpsPrint/frameCount，已全部移除：
// 帧数据改为通过 pipeline 的帧槽池 + 队列交接，这些全局量不再有单一所有者。
extern bool wifiConnected;

// 添加显示函数声明
// 内部会拿 pipeline 的显示互斥量，任何任务都可以安全调用。
void showState(const String& line1, const String& line2, const String& line3, const uint8_t* img);
void showWiFiSuccess(const String& ssid);
void showWaitPage();


extern const uint8_t connect[];
extern const uint8_t failure[];
extern const uint8_t success[];

#endif
