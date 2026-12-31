#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <Arduino.h>
#include <WebServer.h>

extern WebServer configServer;

// 初始化 WiFi 管理
void wifiManagerInit();

// 加载存储的 WiFi 凭证
void loadWiFiCredentials();

// 保存 WiFi 凭证
void saveWiFiCredentials(const char* ssid, const char* pass);

// 清除 WiFi 凭证
void clearWiFiCredentials();

// 连接 WiFi
bool connectWiFi();

// 启动 AP 配网模式（阶段 4 起为非阻塞：只做初始化，由 apLoop() 驱动）
void startAPMode();

// 配网循环：由 loop() 调用（含 DNS 劫持与 WebServer 处理）
void apLoop();

// 处理配网 Web 请求
void handleRoot();
void handleSave();
void handleNotFound();

#endif