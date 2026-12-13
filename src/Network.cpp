// Network.cpp — WiFi bring-up, reconnection and the credential fallback.
#include "Network.h"

#include "Config.h"
#include "Constants.h"
#include "Globals.h"

namespace {

// Spacing of reconnect attempts while the link is down.
constexpr uint32_t RETRY_MS = 30000;
// How long stored credentials that have not connected since boot (or since
// they were changed) get before attempts alternate with the secrets.h ones.
constexpr uint32_t FALLBACK_AFTER_MS = 3UL * 60UL * 1000UL;
// While on the fallback, how often the stored credentials get another try.
// Each try costs one short reconnect.
constexpr uint32_t RETRY_STORED_MS = 10UL * 60UL * 1000UL;
// Lets the HTTP response that changed the credentials go out first.
constexpr uint32_t CHANGE_DELAY_MS = 500;

bool     storedOk     = false;  // stored creds connected since boot/change
bool     onFallback   = false;  // current attempt/connection uses secrets.h
uint32_t credsSinceMs = 0;      // boot, or the last credential change
uint32_t fallbackUpMs = 0;      // when the fallback connection came up

// Credential changes arrive on the web task; wifiCheck() acts on them.
portMUX_TYPE changeMux     = portMUX_INITIALIZER_UNLOCKED;
bool         changePending = false;
uint32_t     changeAtMs    = 0;

struct Creds {
  char ssid[sizeof(Config::wifi_ssid)];
  char pass[sizeof(Config::wifi_password)];
};

Creds storedCreds() {
  Creds c;
  xSemaphoreTake(cfgMutex, portMAX_DELAY);
  strlcpy(c.ssid, cfg.wifi_ssid, sizeof(c.ssid));
  strlcpy(c.pass, cfg.wifi_password, sizeof(c.pass));
  xSemaphoreGive(cfgMutex);
  return c;
}

bool storedDifferFromDefaults() {
  Creds c = storedCreds();
  return strcmp(c.ssid, DEFAULT_SSID) != 0 ||
         strcmp(c.pass, DEFAULT_PASSWORD) != 0;
}

void beginWith(bool fallback) {
  Creds c = storedCreds();
  const char* ssid = fallback ? DEFAULT_SSID     : c.ssid;
  const char* pass = fallback ? DEFAULT_PASSWORD : c.pass;
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  Serial.printf("WiFi: connecting to %s%s\n", ssid,
                fallback ? " (secrets.h fallback)" : "");
  WiFi.begin(ssid, pass);
  onFallback = fallback;
  wifiState.lastAttemptMs = millis();
}

}  // namespace

//WiFi

void wifiConnect() { beginWith(false); }

void wifiCredentialsChanged() {
  portENTER_CRITICAL(&changeMux);
  changePending = true;
  changeAtMs    = millis() + CHANGE_DELAY_MS;
  portEXIT_CRITICAL(&changeMux);
}

bool wifiOnFallback() { return onFallback; }

void wifiCheck() {
  const uint32_t now = millis();

  bool change = false;
  portENTER_CRITICAL(&changeMux);
  if (changePending && (int32_t)(now - changeAtMs) >= 0) {
    changePending = false;
    change = true;
  }
  portEXIT_CRITICAL(&changeMux);
  if (change) {
    Serial.println("WiFi credentials changed — reconnecting");
    storedOk     = false;
    credsSinceMs = now;
    wifiState.connected = false;
    WiFi.disconnect();
    beginWith(false);
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiState.connected) {
      wifiState.connected = true;
      Serial.println("WiFi connected: " + WiFi.localIP().toString());
      if (onFallback) {
        fallbackUpMs = now;
        Serial.println("WiFi: running on the secrets.h fallback; the stored "
                       "credentials have not connected. Fix them with POST /config.");
      } else {
        storedOk = true;
      }
    }
    if (onFallback && now - fallbackUpMs >= RETRY_STORED_MS) {
      Serial.println("WiFi: retrying the stored credentials");
      wifiState.connected = false;
      WiFi.disconnect();
      beginWith(false);
    }
    return;
  }

  wifiState.connected = false;
  if (now - wifiState.lastAttemptMs > RETRY_MS) {
    // A typo in credentials sent with POST /config used to lock the device
    // off the network until a USB flash erase: secrets.h only applied when
    // /config.json was missing. Credentials that have worked since boot never
    // trigger this, so a router outage can't move the device to another
    // network.
    bool fallbackAllowed = !storedOk && now - credsSinceMs >= FALLBACK_AFTER_MS &&
                           storedDifferFromDefaults();
    Serial.println("Reconnecting WiFi...");
    WiFi.disconnect();
    beginWith(fallbackAllowed && !onFallback);  // alternate while allowed
  }
}
