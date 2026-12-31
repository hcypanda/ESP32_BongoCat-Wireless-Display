#ifndef TCP_SERVER_H
#define TCP_SERVER_H

#include <Arduino.h>

// 初始化 TCP 服务器。在 setup() 里、启动 tcpRxTask 之前调用一次。
void tcpServerInit();

// 启动接收任务（CPU0）。此后 client / tcpServer 只允许该任务访问。
void tcpRxTaskStart();

// 请求接收任务断开当前客户端并重建服务器。
//
// 【跨任务安全】只置一个标志位，不要在其他任务里直接摸 client / tcpServer ——
// 阶段 2 之后它们归 tcpRxTask 独占，跨任务访问会踩坏 lwIP 的 socket 状态。
void requestTcpRestart();

#endif
