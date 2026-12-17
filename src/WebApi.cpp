// WebApi.cpp — HTTP handlers, bearer auth and the dashboard page.
#include "WebApi.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <utility>

#include "Config.h"
#include "Constants.h"
#include "Display.h"
#include "Globals.h"
#include "Network.h"

// /air payload: rebuilt once per sensor read by webApiPublishAir() on the
// loop task, handed out unchanged by handleAirData() on the web task.
static String            airJson;
static SemaphoreHandle_t airMutex = nullptr;

void webApiPublishAir() {
  JsonDocument doc;
  doc["temperature"]   = sensors.temperature;
  doc["humidity"]      = sensors.humidity;
  doc["eco2"]          = sensors.eco2;
  doc["tvoc"]          = sensors.tvoc;
  doc["aqi"]           = sensors.aqi;
  doc["aqi_label"]     = aqiLabel(sensors.aqi);
  doc["pressure_hpa"]  = sensors.pressure_hPa;
  doc["altitude_m"]    = sensors.altitude_m;
  doc["bmp_temp"]      = sensors.bmp_temp;
  doc["pm1_0"]         = sensors.pm1_0;
  doc["pm2_5"]         = sensors.pm2_5;
  doc["pm10"]          = sensors.pm10;
  doc["chip_temp"]     = sensors.chipTemp;
  doc["ready"]         = sensors.ready;
  doc["uptime_s"]      = (uint32_t)(uptimeMs() / 1000);  // millis() wraps at 49.7 days

  String json;
  serializeJson(doc, json);

  if (airMutex == nullptr) return;
  xSemaphoreTake(airMutex, portMAX_DELAY);
  airJson = std::move(json);
  xSemaphoreGive(airMutex);
}

//HTTP handlers

// Serves the latest snapshot to every client. This used to be guarded by a
// single 1 req/s limit shared by all callers, so the dashboard, the app and
// the history service took turns getting 429s. The readings only change once
// per sensor_interval, and sending a cached string costs no more than a 429.
void handleAirData() {
  String json;
  if (airMutex != nullptr) {
    xSemaphoreTake(airMutex, portMAX_DELAY);
    json = airJson;
    xSemaphoreGive(airMutex);
  }

  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->sendHeader("Cache-Control", "no-cache");
  if (json.isEmpty()) {
    // Only possible in the moment between boot and the first sensor read.
    server->send(503, "text/plain", "No reading yet");
    return;
  }
  server->send(200, "application/json", json);
}


const char* API_TOKEN = SECRET_API_TOKEN;

bool checkAuth() {
  if (!server->hasHeader("Authorization")) {
    server->sendHeader("WWW-Authenticate", "Bearer realm=\"ESP32\"");
    server->send(401, "text/plain", "Unauthorized");
    return false;
  }
  String auth = server->header("Authorization");
  String expected = String("Bearer ") + API_TOKEN;
  if (auth != expected) {
    server->send(403, "text/plain", "Forbidden");
    return false;
  }
  return true;
}

void handleConfigGet() {
  if (!checkAuth()) return;
  JsonDocument doc;
  doc["wifi_ssid"]       = cfg.wifi_ssid;
  doc["wifi_password"]   = "********";
  doc["server_port"]     = cfg.server_port;
  doc["temp_offset"]     = cfg.temp_offset;
  doc["hum_offset"]      = cfg.hum_offset;
  doc["warmup_ms"]       = cfg.warmup_ms;
  doc["sensor_interval"] = cfg.sensor_interval;
  doc["neo_brightness"]  = cfg.neo_brightness;
  doc["neo_enabled"]     = cfg.neo_enabled;
  // True when connected with the secrets.h credentials because the stored
  // ones never connected.
  doc["wifi_fallback"]   = wifiOnFallback();

  String json;
  serializeJson(doc, json);
  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(200, "application/json", json);
}

// /neo GET returns all NeoPixel state
void handleNeoGet() {
  JsonDocument doc;
  xSemaphoreTake(cfgMutex, portMAX_DELAY);
  doc["enabled"]    = cfg.neo_enabled;
  doc["brightness"] = cfg.neo_brightness;
  doc["manual"]     = cfg.neo_manual;
  doc["effect"]     = cfg.neo_effect;
  doc["r"]          = cfg.neo_r;
  doc["g"]          = cfg.neo_g;
  doc["b"]          = cfg.neo_b;
  doc["speed"]      = cfg.neo_speed;
  xSemaphoreGive(cfgMutex);

  String json;
  serializeJson(doc, json);
  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(200, "application/json", json);
}

// --- Request validation ------------------------------------------------------
// POST bodies are checked completely before anything is applied, so a request
// with one bad field changes nothing and gets a 400 naming that field.
// Absent (or null) fields are skipped; unknown keys are ignored.

template <typename T>
struct Field {
  bool set = false;
  T    value{};
};

static bool readInt(JsonVariantConst v, long lo, long hi, Field<long>& f) {
  if (v.isNull()) return true;
  if (!v.is<long>()) return false;  // rejects floats, strings, bools
  long n = v.as<long>();
  if (n < lo || n > hi) return false;
  f.set = true;
  f.value = n;
  return true;
}

static bool readBool(JsonVariantConst v, Field<bool>& f) {
  if (v.isNull()) return true;
  if (!v.is<bool>()) return false;
  f.set = true;
  f.value = v.as<bool>();
  return true;
}

static bool readFloat(JsonVariantConst v, float lo, float hi, Field<float>& f) {
  if (v.isNull()) return true;
  if (!v.is<float>()) return false;  // integers count as numbers too
  float x = v.as<float>();
  if (!(x >= lo && x <= hi)) return false;
  f.set = true;
  f.value = x;
  return true;
}

static bool readText(JsonVariantConst v, size_t minLen, size_t maxLen,
                     Field<const char*>& f) {
  if (v.isNull()) return true;
  if (!v.is<const char*>()) return false;
  const char* s = v.as<const char*>();
  size_t n = strlen(s);
  if (n < minLen || n > maxLen) return false;
  f.set = true;
  f.value = s;
  return true;
}

static void sendBadField(const char* field, const String& expected) {
  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(400, "text/plain",
               String("Invalid '") + field + "': expected " + expected);
}

// Parses the body into `doc`; sends a 400 and returns false if it isn't a
// JSON object.
static bool parseJsonBody(JsonDocument& doc) {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return false;
  }
  if (deserializeJson(doc, server->arg("plain")) || !doc.is<JsonObject>()) {
    server->send(400, "text/plain", "Invalid JSON: expected an object");
    return false;
  }
  return true;
}

// ── /neo POST — partial-update any NeoPixel field ───────────
void handleNeoSet() {
  if (!checkAuth()) return;
  JsonDocument doc;
  if (!parseJsonBody(doc)) return;

  // Out-of-range values used to be stored as-is or wrapped: effect 9 was
  // saved and froze the ring (no case for it), brightness 256 became 0.
  const String byteRange = "an integer 0-255";
  Field<bool> enabled, manual;
  Field<long> brightness, effect, r, g, b, speed;
  if (!readBool(doc["enabled"], enabled))
    return sendBadField("enabled", "true or false");
  if (!readInt(doc["brightness"], 0, 255, brightness))
    return sendBadField("brightness", byteRange);
  if (!readBool(doc["manual"], manual))
    return sendBadField("manual", "true or false");
  if (!readInt(doc["effect"], 0, FX_COUNT - 1, effect))
    return sendBadField("effect", String("an integer 0-") + (FX_COUNT - 1));
  if (!readInt(doc["r"], 0, 255, r))         return sendBadField("r", byteRange);
  if (!readInt(doc["g"], 0, 255, g))         return sendBadField("g", byteRange);
  if (!readInt(doc["b"], 0, 255, b))         return sendBadField("b", byteRange);
  if (!readInt(doc["speed"], 0, 255, speed)) return sendBadField("speed", byteRange);

  xSemaphoreTake(cfgMutex, portMAX_DELAY);
  if (enabled.set) cfg.neo_enabled = enabled.value;
  if (brightness.set) {
    cfg.neo_brightness = brightness.value;
    neo.setBrightness(cfg.neo_brightness);
  }
  if (manual.set) cfg.neo_manual = manual.value;
  if (effect.set && effect.value != cfg.neo_effect) {
    cfg.neo_effect       = effect.value;
    neoState.spinPos     = 0;
    neoState.rainbowHue  = 0;
    neoState.theaterStep = 0;
    neoState.strobeOn    = false;
    neoState.breathVal   = 0.0f;
    neoState.breathDir   = 1.0f;
  }
  if (r.set)     cfg.neo_r     = r.value;
  if (g.set)     cfg.neo_g     = g.value;
  if (b.set)     cfg.neo_b     = b.value;
  if (speed.set) cfg.neo_speed = speed.value;
  xSemaphoreGive(cfgMutex);

  saveConfig();
  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(200, "application/json", "{\"status\":\"ok\"}");
}

void handleConfigSet() {
  if (!checkAuth()) return;
  JsonDocument doc;
  if (!parseJsonBody(doc)) return;

  Field<const char*> ssid, pass;
  Field<long>  port, warmup, interval, brightness;
  Field<float> tempOff, humOff;
  Field<bool>  neoEnabled;
  if (!readText(doc["wifi_ssid"], 1, 32, ssid))
    return sendBadField("wifi_ssid", "1-32 characters");
  // WPA2 passphrases are 8-63 characters; empty means an open network.
  if (!readText(doc["wifi_password"], 0, 63, pass) ||
      (pass.set && pass.value[0] != '\0' && strlen(pass.value) < 8))
    return sendBadField("wifi_password", "empty or 8-63 characters");
  if (!readInt(doc["server_port"], 1, 65535, port))
    return sendBadField("server_port", "an integer 1-65535");
  if (!readFloat(doc["temp_offset"], -OFFSET_LIMIT, OFFSET_LIMIT, tempOff))
    return sendBadField("temp_offset", String("a number within +/-") + (int)OFFSET_LIMIT);
  if (!readFloat(doc["hum_offset"], -OFFSET_LIMIT, OFFSET_LIMIT, humOff))
    return sendBadField("hum_offset", String("a number within +/-") + (int)OFFSET_LIMIT);
  if (!readInt(doc["warmup_ms"], 0, WARMUP_MAX_MS, warmup))
    return sendBadField("warmup_ms", String("an integer 0-") + WARMUP_MAX_MS);
  if (!readInt(doc["sensor_interval"], SENSOR_INTERVAL_MIN_MS,
               SENSOR_INTERVAL_MAX_MS, interval))
    return sendBadField("sensor_interval", String("an integer ") +
                        SENSOR_INTERVAL_MIN_MS + "-" + SENSOR_INTERVAL_MAX_MS);
  if (!readInt(doc["neo_brightness"], 0, 255, brightness))
    return sendBadField("neo_brightness", "an integer 0-255");
  if (!readBool(doc["neo_enabled"], neoEnabled))
    return sendBadField("neo_enabled", "true or false");

  // Under the mutex: the loop task reads the credentials in wifiCheck() and
  // the NeoPixel task reads the ring fields.
  bool wifiChanged = false;
  xSemaphoreTake(cfgMutex, portMAX_DELAY);
  if (ssid.set && strcmp(ssid.value, cfg.wifi_ssid) != 0) {
    strlcpy(cfg.wifi_ssid, ssid.value, sizeof(cfg.wifi_ssid));
    wifiChanged = true;
  }
  if (pass.set && strcmp(pass.value, cfg.wifi_password) != 0) {
    strlcpy(cfg.wifi_password, pass.value, sizeof(cfg.wifi_password));
    wifiChanged = true;
  }
  if (port.set)     cfg.server_port     = port.value;  // applies after a reboot
  if (tempOff.set)  cfg.temp_offset     = tempOff.value;
  if (humOff.set)   cfg.hum_offset      = humOff.value;
  if (warmup.set)   cfg.warmup_ms       = warmup.value;
  if (interval.set) cfg.sensor_interval = interval.value;
  if (brightness.set) {
    cfg.neo_brightness = brightness.value;
    neo.setBrightness(cfg.neo_brightness);
  }
  if (neoEnabled.set) cfg.neo_enabled = neoEnabled.value;
  xSemaphoreGive(cfgMutex);

  saveConfig();

  if (wifiChanged) {
    server->sendHeader("Access-Control-Allow-Origin", "*");
    server->send(200, "application/json",
      "{\"status\":\"saved\",\"note\":\"WiFi changed — reconnecting\"}");
    // The loop task reconnects shortly, after this response has gone out.
    // If the new credentials don't connect within a few minutes, it starts
    // alternating with the secrets.h ones (see wifiCheck()).
    wifiCredentialsChanged();
  } else {
    server->sendHeader("Access-Control-Allow-Origin", "*");
    server->send(200, "application/json", "{\"status\":\"saved\"}");
  }
}

void handleConfigReset() {
  if (!checkAuth()) return;
  xSemaphoreTake(cfgMutex, portMAX_DELAY);
  applyDefaults();
  // The ring used to keep the old brightness until a reboot while /neo
  // already reported the default.
  neo.setBrightness(cfg.neo_brightness);
  xSemaphoreGive(cfgMutex);
  saveConfig();
  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(200, "application/json", "{\"status\":\"reset to defaults\"}");
}

// ── Root page ──
void handleRoot() {
  String html = R"(
<!DOCTYPE html>
<html>
<head>
 <meta charset='UTF-8'>
 <meta name='viewport' content='width=device-width, initial-scale=1'>
 <title>Homelab Air Monitor</title>
 <style>
  *{margin:0;padding:0;box-sizing:border-box;}
  body{background:#000;color:#fff;font-family:'Courier New',monospace;min-height:100vh;display:flex;flex-direction:column;align-items:center;padding:30px 20px;}
  h1{color:#00ffff;font-size:1.4em;letter-spacing:3px;text-transform:uppercase;border-bottom:1px solid #00ffff;padding-bottom:10px;margin-bottom:25px;width:100%;max-width:500px;text-align:center;}
  #livestate{font-size:0.5em;vertical-align:middle;margin-left:10px;transition:color .3s;}
  .grid{display:grid;grid-template-columns:1fr 1fr;gap:12px;width:100%;max-width:500px;margin-bottom:25px;}
  .card{background:#0a0a0a;border:1px solid #1a1a1a;border-radius:8px;padding:14px;}
  .card .label{font-size:0.65em;color:#555;text-transform:uppercase;letter-spacing:2px;margin-bottom:5px;}
  .card .value{font-size:1.5em;font-weight:bold;}
  .temp .value{color:#fd8000;} .humid .value{color:#00ffff;}
  .eco2 .value{color:#00ff00;} .tvoc  .value{color:#ff00ff;}
  .aqi  .value{color:#00ff00;} .press .value{color:#ff00ff;}
  .pm25 .value{color:#00ff00;} .pm10  .value{color:#00e5ff;}
  .endpoints{width:100%;max-width:500px;background:#0a0a0a;border:1px solid #1a1a1a;border-radius:8px;padding:16px;margin-bottom:20px;}
  .endpoints .title{color:#555;font-size:0.65em;letter-spacing:2px;text-transform:uppercase;margin-bottom:12px;}
  .endpoint{display:flex;align-items:center;gap:10px;margin-bottom:8px;font-size:0.85em;}
  .method{background:#001a1a;color:#00ffff;padding:2px 8px;border-radius:4px;font-size:0.75em;min-width:40px;text-align:center;}
  .method.post{background:#1a0a00;color:#fd8000;}
  .path{color:#fff;} .desc{color:#444;font-size:0.8em;margin-left:auto;}
  .footer{color:#222;font-size:0.7em;text-align:center;}
  .footer span{color:#333;}
  /* ── NeoPixel control styles ─────────────── */
  .neo-card{width:100%;max-width:500px;margin-bottom:20px;}
  .neo-title{color:#00ffff;font-size:0.65em;letter-spacing:2px;text-transform:uppercase;margin-bottom:2px;}
  .neo-sub{color:#888;font-size:0.7em;margin-bottom:14px;}
  .neo-row{display:flex;align-items:center;justify-content:space-between;margin-bottom:14px;}
  .neo-section{color:#444;font-size:0.6em;letter-spacing:2px;text-transform:uppercase;margin:12px 0 6px;}
  .mode-btn{flex:1;padding:7px 0;background:#0a0a0a;border:1px solid #1a1a1a;border-radius:4px;color:#555;font-family:'Courier New',monospace;font-size:0.8em;cursor:pointer;transition:all .2s;margin:0 3px;}
  .mode-btn.active{background:#001a1a;border-color:#00ffff;color:#00ffff;}
  .mode-btn:hover:not(.active){border-color:#333;color:#aaa;}
  .slider-row{display:flex;align-items:center;gap:10px;margin-bottom:10px;}
  .slider-row input[type=range]{flex:1;accent-color:#00ffff;}
  .slider-val{color:#fff;font-weight:bold;min-width:30px;text-align:right;font-size:0.9em;}
  .color-row{display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:10px;}
  .color-swatch{width:44px;height:34px;border:2px solid #1a3a3a;border-radius:6px;cursor:pointer;padding:0;background:none;}
  .preset-btn{background:#0a0a0a;border:1px solid #1a1a1a;border-radius:4px;padding:4px 9px;cursor:pointer;font-family:'Courier New',monospace;font-size:0.72em;color:#777;transition:all .15s;}
  .preset-btn:hover{border-color:#00ffff;color:#00ffff;}
  .preset-btn.selected{border-color:#00ffff;color:#00ffff;background:#001a1a;}
  .fx-select{width:100%;background:#0a0a0a;color:#00ffff;border:1px solid #1a3a3a;border-radius:6px;padding:7px 10px;font-family:'Courier New',monospace;font-size:0.88em;cursor:pointer;margin-bottom:10px;}
  .scene-grid{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;margin-bottom:4px;}
  .scene-btn{background:#0a0a0a;border:1px solid #1a1a1a;border-radius:5px;padding:7px 4px;cursor:pointer;font-family:'Courier New',monospace;font-size:0.72em;color:#666;transition:all .15s;text-align:center;}
  .scene-btn:hover{border-color:#fd8000;color:#fd8000;}
  .toggle-wrap{display:flex;align-items:center;gap:8px;}
  .toggle-wrap input[type=checkbox]{accent-color:#00ffff;width:15px;height:15px;}
  .manual-section{border-top:1px solid #1a1a1a;padding-top:14px;margin-top:4px;}
 </style>
</head>
<body>
 <h1>&#127756; Homelab Air Monitor <span id='livestate' style='color:#1a3a1a;'>&#9679;</span></h1>
 <div class='grid'>
  <div class='card temp'><div class='label'>Temperature</div><div class='value' id='val-temp'>)";
  html += String(sensors.temperature, 1);
  html += R"(&#8451;</div></div>
  <div class='card humid'><div class='label'>Humidity</div><div class='value' id='val-hum'>)";
  html += String(sensors.humidity, 1);
  html += R"(%</div></div>
  <div class='card eco2'><div class='label'>eCO2</div><div class='value' id='val-eco2'>)";
  html += String(sensors.eco2);
  html += R"( ppm</div></div>
  <div class='card tvoc'><div class='label'>TVOC</div><div class='value' id='val-tvoc'>)";
  html += String(sensors.tvoc);
  html += R"( ppb</div></div>
  <div class='card aqi'><div class='label'>AQI</div><div class='value' id='val-aqi'>)";
  html += String(sensors.aqi);
  html += R"( &mdash; )";
  html += String(aqiLabel(sensors.aqi));
  html += R"(</div></div>
  <div class='card press'><div class='label'>Pressure</div><div class='value' id='val-press'>)";
  html += String(sensors.pressure_hPa, 1);
  html += R"( hPa</div></div>
  <div class='card pm25'><div class='label'>PM2.5</div><div class='value' id='val-pm25'>)";
  html += String(sensors.pm2_5);
  html += R"( &mu;g</div></div>
  <div class='card pm10'><div class='label'>PM10</div><div class='value' id='val-pm10'>)";
  html += String(sensors.pm10);
  html += R"( &mu;g</div></div>
 </div>

 <!-- ── NeoPixel Control ───────────────────────────────── -->
 <div class='neo-card'>
  <div class='card' style='padding:16px;'>
   <div class='neo-row' style='margin-bottom:10px;'>
    <div>
     <div class='neo-title'>NeoPixel Ring</div>
     <div class='neo-sub'>16-LED WS2812B control</div>
    </div>
    <div class='toggle-wrap'>
     <input type='checkbox' id='neoToggle'>
     <span style='color:#888;font-size:0.85em;'>Enabled</span>
    </div>
   </div>

   <!-- Mode selector -->
   <div style='display:flex;margin-bottom:14px;'>
    <button class='mode-btn' id='btnSensor' onclick='setMode(false)'>&#127912; SENSOR</button>
    <button class='mode-btn' id='btnManual' onclick='setMode(true)'>&#127899; MANUAL</button>
   </div>

   <!-- Brightness — always visible -->
   <div class='neo-section'>Brightness</div>
   <div class='slider-row'>
    <input type='range' id='neoBrightness' min='0' max='255' value='175'
     oninput='document.getElementById("neoBrightVal").textContent=this.value'
     onchange='sendNeo({brightness:parseInt(this.value)})'>
    <span class='slider-val' id='neoBrightVal'>175</span>
   </div>

   <!-- Manual controls -->
   <div class='manual-section' id='manualControls'>

    <!-- Scene presets -->
    <div class='neo-section'>Quick Scenes</div>
    <div class='scene-grid'>
     <button class='scene-btn' onclick='applyScene("relax")'>&#127772; RELAX</button>
     <button class='scene-btn' onclick='applyScene("focus")'>&#128161; FOCUS</button>
     <button class='scene-btn' onclick='applyScene("party")'>&#127881; PARTY</button>
     <button class='scene-btn' onclick='applyScene("alert")'>&#9888; ALERT</button>
     <button class='scene-btn' onclick='applyScene("chill")'>&#10052; CHILL</button>
     <button class='scene-btn' onclick='applyScene("fire")'>&#128293; FIRE</button>
    </div>

    <!-- Color picker + presets -->
    <div class='neo-section'>Color</div>
    <div class='color-row'>
     <input type='color' id='neoColor' class='color-swatch' value='#00c864'
      oninput='onColorPick(this.value)'>
     <button class='preset-btn' data-hex='#ff2200' onclick='pickPreset(this)'>RED</button>
     <button class='preset-btn' data-hex='#00ff44' onclick='pickPreset(this)'>GREEN</button>
     <button class='preset-btn' data-hex='#0088ff' onclick='pickPreset(this)'>BLUE</button>
     <button class='preset-btn' data-hex='#ff8800' onclick='pickPreset(this)'>AMBER</button>
     <button class='preset-btn' data-hex='#cc00ff' onclick='pickPreset(this)'>PURPLE</button>
     <button class='preset-btn' data-hex='#ffffff' onclick='pickPreset(this)'>WHITE</button>
    </div>

    <!-- Effect selector -->
    <div class='neo-section'>Effect</div>
    <select class='fx-select' id='neoEffect' onchange='onEffectChange(parseInt(this.value))'>
     <option value='0'>-- Static</option>
     <option value='1' selected>~~ Breathing</option>
     <option value='2'>-&gt; Chase / Spin</option>
     <option value='3'>** Rainbow Cycle</option>
     <option value='4'>!! Strobe</option>
     <option value='5'>^^ Fire</option>
     <option value='6'>.&gt; Theater Chase</option>
     <option value='7'>** Sparkle</option>
     <option value='8'>@@ Color Cycle</option>
    </select>

    <!-- Speed — hidden for static -->
    <div id='speedSection'>
     <div class='neo-section'>Speed</div>
     <div class='slider-row'>
      <input type='range' id='neoSpeed' min='0' max='255' value='128'
       oninput='document.getElementById("neoSpeedVal").textContent=this.value'
       onchange='sendNeo({speed:parseInt(this.value)})'>
      <span class='slider-val' id='neoSpeedVal'>128</span>
     </div>
    </div>

   </div><!-- /manualControls -->
  </div>
 </div><!-- /neo-card -->

 <!-- API endpoints -->
 <div class='endpoints'>
  <div class='title'>API Endpoints</div>
  <div class='endpoint'><span class='method'>GET</span><span class='path'>/air</span><span class='desc'>sensor JSON</span></div>
  <div class='endpoint'><span class='method'>GET</span><span class='path'>/neo</span><span class='desc'>neopixel state</span></div>
  <div class='endpoint'><span class='method post'>POST</span><span class='path'>/neo</span><span class='desc'>update any neo field</span></div>
  <div class='endpoint'><span class='method'>GET</span><span class='path'>/config</span><span class='desc'>get config</span></div>
  <div class='endpoint'><span class='method post'>POST</span><span class='path'>/config</span><span class='desc'>update config</span></div>
  <div class='endpoint'><span class='method post'>POST</span><span class='path'>/config/reset</span><span class='desc'>reset defaults</span></div>
 </div>

 <div class='footer'>
  uptime: <span id='ft-uptime'>)";
  html += String((uint32_t)(uptimeMs() / 1000));
  html += R"(s</span> &nbsp;|&nbsp;
  cpu: <span id='ft-cpu'>)";
  html += String((int)sensors.chipTemp);
  html += R"(&#8451;</span> &nbsp;|&nbsp;
  ip: <span id='ft-ip'>)";
  html += WiFi.localIP().toString();
  html += R"(</span>
 </div>

 <div id='token-bar' style='width:100%;max-width:500px;margin-bottom:16px;background:#0a0a0a;border:1px solid #1a1a1a;border-radius:8px;padding:12px;display:flex;align-items:center;gap:8px;'>
  <span style='color:#555;font-size:0.65em;letter-spacing:2px;text-transform:uppercase;white-space:nowrap;'>API Token</span>
  <input id='tokenInput' type='password' placeholder='Enter bearer token...'
   style='flex:1;background:#000;border:1px solid #1a3a3a;border-radius:4px;padding:6px 10px;color:#00ffff;font-family:Courier New,monospace;font-size:0.8em;outline:none;'
   oninput='saveToken(this.value)'>
  <span id='tokenStatus' style='font-size:0.65em;color:#555;white-space:nowrap;'>not set</span>
 </div>

 <script>
  function saveToken(v){localStorage.setItem('aqi_token',v);var s=document.getElementById('tokenStatus');s.textContent=v?'saved ✓':'not set';s.style.color=v?'#00ff00':'#555';}
  function loadToken(){var t=localStorage.getItem('aqi_token')||'';document.getElementById('tokenInput').value=t;var s=document.getElementById('tokenStatus');s.textContent=t?'saved ✓':'not set';s.style.color=t?'#00ff00':'#555';}
  document.addEventListener('DOMContentLoaded',loadToken);
  //Sensor color helpers
  const co2Col = v => v<600?'#00ff00':v<1000?'#ffff00':v<1500?'#fd8000':'#ff0000';
  const pmCol  = v => v<12 ?'#00ff00':v<35  ?'#ffff00':v<55  ?'#fd8000':'#ff0000';
  const aqiCol = {1:'#00ff00',2:'#00ffff',3:'#ffff00',4:'#fd8000',5:'#ff0000'};

  function sv(id, text, color) {
   const el = document.getElementById(id);
   if (!el) return;
   el.textContent = text;
   if (color) el.style.color = color;
  }

  // Live sensor polling every 2s
  let dotTimer = null;
  async function pollSensors() {
   try {
    const d = await fetch('/air').then(r => r.json());
    sv('val-temp',  d.temperature.toFixed(1) + '\u2103');
    sv('val-hum',   d.humidity.toFixed(1) + '%');
    sv('val-eco2',  d.eco2 + ' ppm',  co2Col(d.eco2));
    sv('val-tvoc',  d.tvoc + ' ppb');
    const lbl = (d.aqi_label || '').trim() || 'Warmup';
    sv('val-aqi',   d.aqi + ' \u2014 ' + lbl, aqiCol[d.aqi] || '#7bef7b');
    sv('val-press', d.pressure_hpa.toFixed(1) + ' hPa');
    sv('val-pm25',  d.pm2_5 + ' \u00b5g', pmCol(d.pm2_5));
    sv('val-pm10',  d.pm10  + ' \u00b5g', pmCol(d.pm10));
    sv('ft-uptime', d.uptime_s + 's');
    sv('ft-cpu',    Math.round(d.chip_temp) + '\u2103');
    const dot = document.getElementById('livestate');
    if (dot) {
     dot.style.color = '#00ff00';
     clearTimeout(dotTimer);
     dotTimer = setTimeout(() => { dot.style.color = '#1a3a1a'; }, 400);
    }
   } catch(e) {
    const dot = document.getElementById('livestate');
    if (dot) dot.style.color = '#ff0000';
   }
  }
  setInterval(pollSensors, 2000);
  pollSensors();

  // NeoPixel controls
  const SCENES = {
   relax: {effect:1, r:255, g:140, b:0,   speed:55,  brightness:120},
   focus: {effect:0, r:180, g:210, b:255,  speed:128, brightness:210},
   party: {effect:3, r:0,   g:0,   b:0,    speed:220, brightness:255},
   alert: {effect:4, r:255, g:0,   b:0,    speed:210, brightness:255},
   chill: {effect:1, r:0,   g:80,  b:255,  speed:35,  brightness:100},
   fire:  {effect:5, r:0,   g:0,   b:0,    speed:160, brightness:200}
  };
  // Debounced changes are merged, not replaced: a colour drag followed by
  // a speed change within 120 ms used to send only the speed.
  let debounce = null, pending = {};
  function sendNeo(patch, immediate) {
   pending = Object.assign(pending, patch);
   clearTimeout(debounce);
   const flush = () => { const p = pending; pending = {}; _doSend(p); };
   if (immediate) flush(); else debounce = setTimeout(flush, 120);
  }
  function _doSend(patch) {
   const token = localStorage.getItem('aqi_token') || '';
   fetch('/neo', {method:'POST', headers:{'Content-Type':'application/json','Authorization':'Bearer '+token}, body:JSON.stringify(patch)}).catch(() => {});
  }
  function hexToRgb(hex) {
   return {r:parseInt(hex.slice(1,3),16), g:parseInt(hex.slice(3,5),16), b:parseInt(hex.slice(5,7),16)};
  }
  function rgbToHex(r,g,b) {
   return '#'+[r,g,b].map(x=>x.toString(16).padStart(2,'0')).join('');
  }
  function setMode(manual) {
   document.getElementById('btnSensor').classList.toggle('active', !manual);
   document.getElementById('btnManual').classList.toggle('active', manual);
   document.getElementById('manualControls').style.display = manual ? 'block' : 'none';
   sendNeo({manual: manual}, true);
  }
  function onColorPick(hex) {
   const {r,g,b} = hexToRgb(hex);
   document.querySelectorAll('.preset-btn').forEach(b => b.classList.remove('selected'));
   sendNeo({r,g,b});
  }
  function pickPreset(btn) {
   const hex = btn.dataset.hex;
   document.getElementById('neoColor').value = hex;
   document.querySelectorAll('.preset-btn').forEach(b => b.classList.remove('selected'));
   btn.classList.add('selected');
   const {r,g,b} = hexToRgb(hex);
   sendNeo({r,g,b}, true);
  }
  function onEffectChange(fx) {
   document.getElementById('speedSection').style.display = (fx === 0) ? 'none' : 'block';
   sendNeo({effect: fx}, true);
  }
  function applyScene(name) {
   const s = SCENES[name];
   if (!s) return;
   setMode(true);
   document.getElementById('neoEffect').value = s.effect;
   document.getElementById('speedSection').style.display = (s.effect === 0) ? 'none' : 'block';
   document.getElementById('neoSpeed').value = s.speed;
   document.getElementById('neoSpeedVal').textContent = s.speed;
   document.getElementById('neoBrightness').value = s.brightness;
   document.getElementById('neoBrightVal').textContent = s.brightness;
   if (s.r || s.g || s.b) document.getElementById('neoColor').value = rgbToHex(s.r, s.g, s.b);
   document.querySelectorAll('.preset-btn').forEach(b => b.classList.remove('selected'));
   _doSend({manual:true, effect:s.effect, r:s.r, g:s.g, b:s.b, speed:s.speed, brightness:s.brightness});
  }
  function loadNeoState() {
   fetch('/neo').then(r => r.json()).then(j => {
    document.getElementById('neoToggle').checked = !!j.enabled;
    document.getElementById('neoToggle').onchange = e => sendNeo({enabled: e.target.checked}, true);
    document.getElementById('btnSensor').classList.toggle('active', !j.manual);
    document.getElementById('btnManual').classList.toggle('active', !!j.manual);
    document.getElementById('manualControls').style.display = j.manual ? 'block' : 'none';
    // ?? not ||: 0 is a real value here (blue 0, brightness 0, effect 0).
    document.getElementById('neoBrightness').value = j.brightness ?? 175;
    document.getElementById('neoBrightVal').textContent = j.brightness ?? 175;
    document.getElementById('neoColor').value = rgbToHex(j.r ?? 0, j.g ?? 200, j.b ?? 100);
    document.getElementById('neoEffect').value = j.effect ?? 0;
    document.getElementById('speedSection').style.display = (j.effect === 0) ? 'none' : 'block';
    document.getElementById('neoSpeed').value = j.speed ?? 128;
    document.getElementById('neoSpeedVal').textContent = j.speed ?? 128;
   }).catch(() => {});
  }
  document.addEventListener('DOMContentLoaded', loadNeoState);
 </script>
</body>
</html>
)";

  server->sendHeader("Access-Control-Allow-Origin", "*");
  server->send(200, "text/html", html);
}

void handleNotFound() {
  server->send(404, "text/plain", "Not found");
}


// --- Request log ---------------------------------------------------------
// Counts requests per client/method/path and prints a summary to serial once
// a minute, to identify who is behind recurring "Connection reset by peer"
// errors (a client that hangs up before the reply is written).
struct ReqStat {
  uint32_t ip = 0;
  uint8_t  method = 0;
  char     path[24] = "";
  uint16_t count = 0;
};
static ReqStat  reqStats[10];
static uint32_t reqStatsSinceMs = 0;

static const char* methodName(uint8_t m) {
  switch (m) {
    case HTTP_GET:  return "GET";
    case HTTP_POST: return "POST";
    case HTTP_HEAD: return "HEAD";
    default:        return "OTHER";
  }
}

static void printRequestStats() {
  Serial.println("HTTP clients, last 60 s:");
  bool any = false;
  for (auto& r : reqStats) {
    if (!r.count) continue;
    any = true;
    Serial.printf("  %s %s %s x%u\n", IPAddress(r.ip).toString().c_str(),
                  methodName(r.method), r.path, r.count);
    r = ReqStat();
  }
  if (!any) Serial.println("  (none)");
}

static void trackRequest() {
  uint32_t now = millis();
  if (now - reqStatsSinceMs >= 60000) {
    if (reqStatsSinceMs != 0) printRequestStats();
    reqStatsSinceMs = now;
  }
  uint32_t ip = (uint32_t)server->client().remoteIP();
  uint8_t  m  = (uint8_t)server->method();
  String   u  = server->uri();
  ReqStat* slot = nullptr;
  for (auto& r : reqStats) {
    if (r.count && r.ip == ip && r.method == m && u == r.path) { slot = &r; break; }
    if (!r.count && !slot) slot = &r;
  }
  if (!slot) return;  // table full until the next summary
  if (!slot->count) {
    slot->ip = ip;
    slot->method = m;
    strlcpy(slot->path, u.c_str(), sizeof(slot->path));
  }
  slot->count++;
}

// Every route goes through trackRequest() first.
#define TRACKED(fn) [] { trackRequest(); fn(); }

void webServerBegin() {
  airMutex = xSemaphoreCreateMutex();
  if (airMutex == nullptr) Serial.println("FATAL: airMutex alloc failed");

  server = new WebServer(cfg.server_port);
  server->on("/",             HTTP_GET,  TRACKED(handleRoot));
  server->on("/air",          HTTP_GET,  TRACKED(handleAirData));
  server->on("/config",       HTTP_GET,  TRACKED(handleConfigGet));
  server->on("/config",       HTTP_POST, TRACKED(handleConfigSet));
  server->on("/config/reset", HTTP_POST, TRACKED(handleConfigReset));
  server->on("/neo",          HTTP_GET,  TRACKED(handleNeoGet));
  server->on("/neo",          HTTP_POST, TRACKED(handleNeoSet));
  const char* headerKeys[] = {"Authorization"};
  server->collectHeaders(headerKeys, 1);
  server->onNotFound(TRACKED(handleNotFound));
  server->begin();
  Serial.printf("HTTP server on port %d\n", cfg.server_port);
}
