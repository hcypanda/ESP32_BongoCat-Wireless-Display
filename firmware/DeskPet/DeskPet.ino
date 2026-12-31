#include "config.h"
#include "globals.h"
#include "wifi_manager.h"
#include "tcp_server.h"
#include "jpeg_decoder.h"
#include "mdns_service.h"
#include "pipeline.h"
#include "image.h"
#include <esp_task_wdt.h>

// ---------- 全局变量定义 ----------
TFT_eSPI tft = TFT_eSPI();
JPEGDEC jpeg;

WebServer configServer(80);

String storedSSID;
String storedPassword;
bool hasWiFiConfig = false;

bool apMode = false;
unsigned long apStartTime = 0;

WiFiServer tcpServer(81);
WiFiClient client;

// 【阶段 2】原来的 bufferA/bufferB/currentRecv/currentDecode/recvIndex/frameSize/
// frameReady/decodeDone/receiving/receiveStartTime/lastClientDataTime/
// lastServerAcceptAttempt/lastFpsPrint/frameCount 已移除：
//   · 帧数据现在通过 pipeline 的帧槽池 + 队列交接，不再有共享可写缓冲；
//   · client / tcpServer 归 tcpRxTask 独占，jpeg / tft 归 displayTask 独占；
//   · 帧率统计移到了 displayTask（能同时算出丢帧数与单帧耗时）。
bool wifiConnected = false;

// ---------- 显示状态函数 ----------
void showState(const String& line1, const String& line2, const String& line3, const uint8_t* img) {
    // 阶段 2：tft 现在会被 displayTask 同时使用，所有画屏必须串行化。
    // 互斥量还没创建时（pipelineInit 之前）pipelineLock 是空操作。
    pipelineLock();

    tft.fillScreen(TFT_WHITE);
    tft.setTextColor(TFT_BLACK, TFT_WHITE);
    tft.setTextSize(2);
    tft.setCursor(10, 10);
    tft.println(line1);
    if (line2.length() > 0) {
        tft.setCursor(10, 40);
        tft.println(line2);
    }
    if (line3.length() > 0) {
        tft.setCursor(10, 70);
        tft.println(line3);
    }
    // 绘制图像（120x120）
    int imgX = 60;
    int imgY = 100;
    tft.pushImage(imgX, imgY, 120, 120, (uint16_t*)img);

    pipelineUnlock();
}



// WiFi 连接成功显示（带 SSID）
void showWiFiSuccess(const String& ssid) {
    showState("WiFi Connected", "SSID: " + ssid, "", success);
}

void showWaitPage() {
    // 显示等待 TCP 连接的提示
    String localIP = WiFi.localIP().toString();
    showState("Waiting for TCP", "IP: " + localIP, "", connect);
}

// ---------- 主程序 ----------
void setup() {
    Serial.begin(115200);

    // 背光
    pinMode(16, OUTPUT);
    digitalWrite(16, HIGH);

    // 屏幕初始化
    tft.init();
    tft.initDMA();          // 失败会走 ESP_ERROR_CHECK 直接 abort，返回 false 只表示"已启用过"
    Serial.printf("[tft] SPI %u MHz, 屏 %dx%d\n",
                  (unsigned)(SPI_FREQUENCY / 1000000), tft.width(), tft.height());
    tft.setRotation(0);
    tft.setSwapBytes(false);
    tft.fillScreen(TFT_WHITE);
    tft.setTextColor(TFT_BLACK, TFT_WHITE);
    tft.setTextSize(2);

    // 初始化流水线：帧槽池（PSRAM 优先）+ 队列 + 显示互斥量
    // 必须在任何画屏操作之前完成，因为 showState() 要拿互斥量
    if (!pipelineInit()) {
        showState("Memory Allocation", "Failed", "Please Restart", failure);
        Serial.println("帧槽分配失败！");
        while (1) { delay(100); }
    }

    // 【阶段 4】把 loop 任务纳入 Task WDT。
    // 默认配置只管 CPU0 的 IDLE 任务（CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y），
    // 而 loop() 跑在 CPU1 —— 也就是说死循环根本没人管。这里显式注册后，
    // 5 s 不喂狗就会 panic 重启，而不是永久冻死。
    // 放在这里（而不是 setup 最末尾）：这样后面 connectWiFi() 里的
    // esp_task_wdt_reset() 才有效；至于 delay(2000) 只有 2 s，不会误触发。
    esp_task_wdt_add(NULL);

    // 加载 WiFi 配置
    loadWiFiCredentials();

    // 尝试连接 WiFi
    if (hasWiFiConfig && connectWiFi()) {
        // 显示 WiFi 成功（带 SSID）
        showWiFiSuccess(storedSSID);
        delay(2000);  // 等待2秒
        // 显示等待 TCP 连接页面
        showWaitPage();
        startMDNS();
        tcpServerInit();          // 先建服务器（此时还没有任务在跑，无线程问题）
        pipelineStart();          // displayTask → CPU1（独占 jpeg + tft）
        tcpRxTaskStart();         // tcpRxTask   → CPU0（独占 client + tcpServer）
        wifiConnected = true;
    } else {
        // 连接失败，显示2秒提示后进入 AP 模式
        showState("WiFi Failed", "Enter AP Mode", "", failure);
        delay(2000);
        startAPMode();     // 阶段 4 起非阻塞：只初始化，由 loop() 里的 apLoop() 驱动
    }
}

void loop() {
    // 阶段 4：loop 任务已纳入 TWDT（5 s 超时），每轮喂一口。
    // 下面的 handleWiFiReconnect()/connectWiFi() 内部也会喂（那段会阻塞 15 s）。
    esp_task_wdt_reset();

    // 检测 BOOT 按钮长按（GPIO 0）
    static unsigned long pressStartTime = 0;
    static bool pressDetected = false;
    
    if (digitalRead(0) == LOW) {
        if (!pressDetected) {
            pressStartTime = millis();
            pressDetected = true;
        } else if (millis() - pressStartTime > 5000) {
            // 长按 5 秒
            Serial.println("长按 BOOT 键，清除 WiFi 配置...");
            clearWiFiCredentials();
            delay(500);
            ESP.restart();
        }
    } else {
        pressDetected = false;
    }

    if (apMode) {
        // 阶段 4：配网模式已改成非阻塞，DNS 劫持 + WebServer 由 loop 驱动。
        // 这样 BOOT 长按恢复在任何状态下都有效，也不会因为 while(true) 把 loop 饿死。
        apLoop();
    } else {
        // WiFi 状态机留在 loop；TCP 收发已移入 tcpRxTask，loop 不再参与网络
        handleWiFiReconnect();
    }
    delay(1);
}

// ---------- WiFi 重连处理 ----------
// 【阶段 1 变更】旧实现在 connectWiFi() 失败一次后就 clearWiFiCredentials() + 重启。
// connectWiFi() 只等 15 秒（30 × 500 ms），也就是说：路由器重启超过 15 秒，
// 设备就会把用户的 WiFi 配置删掉，逼用户重新配网 —— 这是最容易被投诉的行为。
// 现在：永远不主动清配置；只有连续多次失败才进配网模式，且配置仍然保留
// （用户在配网页重新输入才会覆盖）。
void handleWiFiReconnect() {
    static uint8_t wifiFailCount = 0;
    const uint8_t WIFI_FAIL_BEFORE_AP = 3;   // 3 次 × 15 s ≈ 45 s

    if (WiFi.status() != WL_CONNECTED) {
        if (wifiConnected) {
            Serial.println("WiFi 断开，尝试重连...");
            wifiConnected = false;
        }
        // 阶段 2：不能在这里直接摸 client/tcpServer（归 tcpRxTask 独占），
        // 只投递重建请求，由接收任务自己关闭 socket。
        requestTcpRestart();
        if (connectWiFi()) {
            wifiFailCount = 0;
            requestTcpRestart();
            showWiFiSuccess(storedSSID);
        } else {
            wifiFailCount++;
            // 这里不再 clearWiFiCredentials()：路由器重启/断电是常态，
            // 抹掉配置会让用户看到"设备莫名失联、要重新配网"。
            Serial.printf("WiFi 重连失败（第 %u/%u 次），保留配置继续重试\n",
                          (unsigned)wifiFailCount, (unsigned)WIFI_FAIL_BEFORE_AP);
            if (wifiFailCount >= WIFI_FAIL_BEFORE_AP) {
                wifiFailCount = 0;
                showState("WiFi Lost", "Enter AP Mode", "", failure);
                delay(1500);
                // 进配网模式让用户有机会改密码；已保存的配置不清空。
                // 阶段 4 会把 startAPMode() 的 while(true) 改成非阻塞状态机。
                startAPMode();
            } else {
                delay(1000);
            }
        }
        delay(1);
        return;
    } else if (!wifiConnected) {
        wifiConnected = true;
        wifiFailCount = 0;
        requestTcpRestart();
        showWiFiSuccess(storedSSID);
    }
}