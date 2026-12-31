#include "wifi_manager.h"
#include "globals.h"
#include "config.h"
#include <Preferences.h>
#include <DNSServer.h>        // 阶段 4：Captive Portal 的 DNS 劫持
#include <esp_task_wdt.h>     // 阶段 4：connectWiFi() 的 15 s 阻塞期间要喂狗

Preferences preferences;
extern bool apMode;
extern unsigned long apStartTime;

// 阶段 4：Captive Portal
static DNSServer      dnsServer;
static unsigned long  lastApActivity = 0;

void wifiManagerInit() {
    // 配网服务器的路由在 startAPMode 中注册
}

void loadWiFiCredentials() {
    preferences.begin("wifi", true);
    storedSSID = preferences.getString("ssid", "");
    storedPassword = preferences.getString("pass", "");
    preferences.end();
    hasWiFiConfig = (storedSSID.length() > 0);
    if (hasWiFiConfig) {
        Serial.printf("Loaded WiFi: %s\n", storedSSID.c_str());
    }
}

void saveWiFiCredentials(const char* ssid, const char* pass) {
    preferences.begin("wifi", false);
    preferences.putString("ssid", ssid);
    preferences.putString("pass", pass);
    preferences.end();
    storedSSID = ssid;
    storedPassword = pass;
    hasWiFiConfig = true;
}

void clearWiFiCredentials() {
    preferences.begin("wifi", false);
    preferences.clear();
    preferences.end();
    hasWiFiConfig = false;
    storedSSID = "";
    storedPassword = "";
}

bool connectWiFi() {
    if (!hasWiFiConfig) return false;
    Serial.printf("Connecting to SSID: %s\n", storedSSID.c_str());

    // 显示连接中
    extern void showState(const String&, const String&, const String&, const uint8_t*);
    showState("Connecting WiFi...", "", "", connect);

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    WiFi.begin(storedSSID.c_str(), storedPassword.c_str());

    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 30) {
        delay(500);
        // 阶段 4：loop 任务已纳入 TWDT，15 s 的阻塞期间必须喂狗，
        // 否则 connectWiFi() 自己就会被看门狗判超时重启（5 s 超时）。
        esp_task_wdt_reset();
        Serial.print(".");
        attempts++;
    }
    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\nWiFi 连接成功!");
        Serial.print("IP: ");
        Serial.println(WiFi.localIP());
        wifiConnected = true;
        return true;
    } else {
        Serial.println("\nWiFi 连接失败");
        wifiConnected = false;
        return false;
    }
}

void handleRoot() {
    String html = R"rawliteral(
<!DOCTYPE html>
<html lang="zh">
<head>
    <meta charset='UTF-8'>
    <meta name='viewport' content='width=device-width, initial-scale=1.0'>
    <title>BongoCat 配网</title>
    <style>
        * {
            margin: 0;
            padding: 0;
            box-sizing: border-box;
        }
        body {
            font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, sans-serif;
            background: linear-gradient(135deg, #1a1a2e 0%, #16213e 50%, #0f3460 100%);
            min-height: 100vh;
            display: flex;
            align-items: center;
            justify-content: center;
            padding: 20px;
        }
        .container {
            background: rgba(255, 255, 255, 0.95);
            border-radius: 24px;
            padding: 40px 35px 45px;
            width: 100%;
            max-width: 420px;
            box-shadow: 0 25px 60px rgba(0, 0, 0, 0.5);
            transition: transform 0.3s ease;
        }
        .container:hover {
            transform: translateY(-2px);
        }
        .logo {
            text-align: center;
            margin-bottom: 10px;
        }
        .logo h1 {
            font-size: 28px;
            font-weight: 700;
            color: #1a1a2e;
            letter-spacing: -0.5px;
        }
        .logo h1 span {
            color: #e94560;
        }
        .logo p {
            color: #888;
            font-size: 14px;
            margin-top: 4px;
        }
        .divider {
            height: 3px;
            width: 50px;
            background: linear-gradient(90deg, #e94560, #f5a623);
            margin: 16px auto 28px;
            border-radius: 2px;
        }
        .form-group {
            margin-bottom: 20px;
        }
        .form-group label {
            display: block;
            font-size: 14px;
            font-weight: 600;
            color: #333;
            margin-bottom: 6px;
        }
        .form-group label .icon {
            margin-right: 6px;
        }
        .form-group input {
            width: 100%;
            padding: 14px 16px;
            border: 2px solid #e0e0e0;
            border-radius: 12px;
            font-size: 16px;
            transition: all 0.3s ease;
            background: #f8f9fa;
            outline: none;
        }
        .form-group input:focus {
            border-color: #e94560;
            background: #fff;
            box-shadow: 0 0 0 4px rgba(233, 69, 96, 0.1);
        }
        .form-group input::placeholder {
            color: #aaa;
            font-size: 14px;
        }
        .form-group .hint {
            font-size: 12px;
            color: #999;
            margin-top: 4px;
        }
        .btn-submit {
            width: 100%;
            padding: 16px;
            background: linear-gradient(135deg, #e94560, #c23152);
            color: #fff;
            border: none;
            border-radius: 12px;
            font-size: 18px;
            font-weight: 600;
            cursor: pointer;
            transition: all 0.3s ease;
            letter-spacing: 0.5px;
            margin-top: 6px;
        }
        .btn-submit:hover {
            transform: translateY(-2px);
            box-shadow: 0 8px 25px rgba(233, 69, 96, 0.4);
        }
        .btn-submit:active {
            transform: translateY(0);
        }
        .btn-submit:disabled {
            opacity: 0.6;
            cursor: not-allowed;
            transform: none;
        }
        .footer {
            text-align: center;
            margin-top: 22px;
            font-size: 13px;
            color: #aaa;
        }
        .footer a {
            color: #e94560;
            text-decoration: none;
        }
        .status-msg {
            text-align: center;
            margin-top: 16px;
            font-size: 14px;
            padding: 10px;
            border-radius: 8px;
            display: none;
        }
        .status-msg.success {
            display: block;
            background: #d4edda;
            color: #155724;
        }
        .status-msg.error {
            display: block;
            background: #f8d7da;
            color: #721c24;
        }
        @media (max-width: 480px) {
            .container {
                padding: 30px 20px 35px;
            }
            .logo h1 {
                font-size: 24px;
            }
            .form-group input {
                padding: 12px 14px;
                font-size: 15px;
            }
            .btn-submit {
                padding: 14px;
                font-size: 16px;
            }
        }
    </style>
    <script>
        function handleSubmit() {
            const btn = document.querySelector('.btn-submit');
            btn.textContent = '⏳ 保存中...';
            btn.disabled = true;
            return true;
        }
        function showStatus(msg, type) {
            const el = document.getElementById('statusMsg');
            el.textContent = msg;
            el.className = 'status-msg ' + type;
            el.style.display = 'block';
        }
        // 检查 URL 参数
        window.onload = function() {
            const urlParams = new URLSearchParams(window.location.search);
            const status = urlParams.get('status');
            if (status === 'success') {
                showStatus('✅ 保存成功！设备正在重启...', 'success');
            } else if (status === 'error') {
                showStatus('❌ SSID 不能为空，请重新输入', 'error');
            }
        };
    </script>
</head>
<body>
    <div class="container">
        <div class="logo">
            <h1>🐱 <span>BongoCat</span></h1>
            <p>WiFi 配置</p>
        </div>
        <div class="divider"></div>

        <div id="statusMsg" class="status-msg"></div>

        <form action='/save' method='POST' onsubmit="return handleSubmit()">
            <div class="form-group">
                <label><span class="icon">📶</span> WiFi 名称</label>
                <input type='text' name='ssid' placeholder='请输入 WiFi 名称' required>
                <div class="hint">仅支持 2.4GHz 网络</div>
            </div>
            <div class="form-group">
                <label><span class="icon">🔒</span> WiFi 密码</label>
                <input type='password' name='pass' placeholder='请输入 WiFi 密码'>
                <div class="hint">密码可选，若网络无密码可留空</div>
            </div>
            <button type="submit" class="btn-submit">🚀 连接 WiFi</button>
        </form>

        <div class="footer">
            设备将自动重启并连接 WiFi
        </div>
    </div>
</body>
</html>
)rawliteral";
    configServer.send(200, "text/html", html);
}

void handleSave() {
    String ssid = configServer.arg("ssid");
    String pass = configServer.arg("pass");
    if (ssid.length() > 0) {
        saveWiFiCredentials(ssid.c_str(), pass.c_str());
        configServer.send(200, "text/html", "<script>window.location.href='/?status=success';</script>");
        delay(500);
        ESP.restart();
    } else {
        configServer.send(200, "text/html", "<script>window.location.href='/?status=error';</script>");
    }
}

void handleNotFound() {
    // 【阶段 4】Captive Portal：未匹配的路径一律 302 回配网首页。
    // Android 的 /generate_204、iOS 的 /hotspot-detect.html 等连通性探测
    // 都会走到这里。返回 404 时系统会判定"无网络"并弹"是否保持连接"，
    // 返回 302 才会自动弹出配网页面。
    configServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    configServer.send(302, "text/plain", "");
}

void startAPMode() {
    // 【阶段 4】改成非阻塞：原来这里 while(true) 卡在 setup() 里，
    // 导致 loop() 永不运行、BOOT 长按恢复失效。现在只做初始化，
    // 由 loop() 里的 apLoop() 驱动。
    apMode = true;
    apStartTime = millis();
    lastApActivity = millis();

    WiFi.mode(WIFI_AP);
    // 固定 IP + 固定信道 + 限制最大连接数
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                      IPAddress(255, 255, 255, 0));
    WiFi.softAP(AP_SSID, AP_PASSWORD, 1, 0, 4);
    Serial.println("AP 模式启动，IP: " + WiFi.softAPIP().toString());

    // DNS 劫持：任何域名都解析到本机 → 手机连上后自动弹窗
    dnsServer.start(53, "*", WiFi.softAPIP());

    // 显示 AP 界面（修改为 SSID 和 Password 提示）
    extern void showState(const String&, const String&, const String&, const uint8_t*);
    showState("SSID: " + String(AP_SSID), "Password: " + String(AP_PASSWORD), "IP: 192.168.4.1", connect);

    configServer.on("/", handleRoot);
    configServer.on("/save", handleSave);
    configServer.onNotFound(handleNotFound);
    configServer.begin();
}

// 【阶段 4】配网的驱动循环，由 loop() 调用（原来在 startAPMode 的 while(true) 里）
void apLoop() {
    if (!apMode) return;

    dnsServer.processNextRequest();
    configServer.handleClient();

    // 有手机连着 AP 就认为用户正在操作，顺延超时
    if (WiFi.softAPgetStationNum() > 0) lastApActivity = millis();

    // 只在"真的没人用"时才超时重启；原来是从进入 AP 就开始倒计时，
    // 用户正填表单时到点就全丢。
    if (millis() - lastApActivity > AP_TIMEOUT) {
        Serial.println("配网超时，重启");
        ESP.restart();
    }
}