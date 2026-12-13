// Network.cpp — WiFi bring-up and reconnection.
#include "Network.h"

#include "Config.h"
#include "Constants.h"
#include "Globals.h"
#include "Display.h"

//WiFi

void wifiConnect() {
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  Serial.printf("WiFi: connecting to %s\n", cfg.wifi_ssid);
  WiFi.begin(cfg.wifi_ssid, cfg.wifi_password);
  wifiState.lastAttemptMs = millis();
}

void wifiCheck() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiState.connected) {
      wifiState.connected = true;
      Serial.println("WiFi connected: " + WiFi.localIP().toString());
    }
    return;
  }
  wifiState.connected = false;
  if (millis() - wifiState.lastAttemptMs > 30000) {
    Serial.println("Reconnecting WiFi...");
    WiFi.disconnect();
    wifiConnect();
  }
}
