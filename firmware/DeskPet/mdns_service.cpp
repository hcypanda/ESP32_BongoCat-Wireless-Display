#include "mdns_service.h"
#include <ESPmDNS.h>
#include "config.h"

void startMDNS() {
    if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("tcp", "tcp", 81);
        Serial.printf("mDNS 已启动：%s.local\n", MDNS_HOSTNAME);
    } else {
        Serial.println("mDNS 启动失败");
    }
}