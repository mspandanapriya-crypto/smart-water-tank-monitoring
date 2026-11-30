/*
 * Smart Water Level Monitoring - firmware
 * -----------------------------------------------------------------
 * Target : ESP32 (recommended) or ESP8266 (NodeMCU / Wemos D1 mini)
 * Sensor : HC-SR04 ultrasonic sensor mounted at the top of the tank
 *
 * Features
 *   - 5-sample median-filtered distance reading
 *   - telemetry POST to a Node.js backend (/api/ingest)
 *   - backend-driven config GET (/api/device/config)
 *   - pump relay control: automatic (hysteresis) + manual/backend command
 *   - dry-run protection (empty tank / sensor error) and float-switch
 *     hardware overflow protection (always forces the pump OFF)
 *   - buzzer / LED alerts and a small local HTTP API on port 80
 *   - configuration persisted in EEPROM (emulated NVS on ESP32)
 *
 * WIRING NOTE (important!)
 *   The HC-SR04 ECHO pin outputs 5V. Use a voltage divider before the
 *   ESP pin:  ECHO -- 1k --+-- ESP ECHO pin -- 2k -- GND
 *   (the junction is ~3.3V). Power the sensor from 5V and common GND.
 *
 * No third-party libraries are used. Set WIFI_SSID / WIFI_PASSWORD and
 * BACKEND_URL / DEVICE_TOKEN below (or via -D build flags) before upload.
 * mDNS name when available: http://water-monitor.local
 */

#include <Arduino.h>
#include <EEPROM.h>
#include <math.h>
#include <string.h>

#if defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <ESP8266HTTPClient.h>
  #include <ESP8266WebServer.h>
  #include <ESP8266mDNS.h>
  using WebServerClass = ESP8266WebServer;
  #define LED_ACTIVE_LOW 1        // built-in LED on most ESP8266 boards
#else
  #include <WiFi.h>
  #include <HTTPClient.h>
  #include <WebServer.h>
  #include <ESPmDNS.h>
  using WebServerClass = WebServer;
  #define LED_ACTIVE_LOW 0
#endif

#ifndef PI
  #define PI 3.14159265358979323846f
#endif

// -------------------------------------------------------------------
// User configuration (override with compiler -D flags if desired)
// -------------------------------------------------------------------
#ifndef WIFI_SSID
  #define WIFI_SSID "YOUR_WIFI_SSID"
#endif
#ifndef WIFI_PASSWORD
  #define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"
#endif
#ifndef BACKEND_URL
  #define BACKEND_URL "http://192.168.1.10:3000"
#endif
#ifndef DEVICE_TOKEN
  #define DEVICE_TOKEN "change-me-device-token"
#endif
#ifndef POST_INTERVAL_MS
  #define POST_INTERVAL_MS 5000UL
#endif

#ifndef TANK_HEIGHT_CM
  #define TANK_HEIGHT_CM 100.0f
#endif
#ifndef TANK_WIDTH_CM
  #define TANK_WIDTH_CM 120.0f
#endif
#ifndef TANK_LENGTH_CM
  #define TANK_LENGTH_CM 80.0f
#endif
#ifndef TANK_RADIUS_CM
  #define TANK_RADIUS_CM 50.0f
#endif
#ifndef TANK_SHAPE
  #define TANK_SHAPE 0            // 0 = rectangular, 1 = cylindrical
#endif

#ifndef EMPTY_PCT
  #define EMPTY_PCT 5.0f
#endif
#ifndef LOW_PCT
  #define LOW_PCT 25.0f
#endif
#ifndef HIGH_PCT
  #define HIGH_PCT 90.0f
#endif
#ifndef CRITICAL_HIGH_PCT
  #define CRITICAL_HIGH_PCT 98.0f
#endif
#ifndef HYSTERESIS_PCT
  #define HYSTERESIS_PCT 5.0f
#endif
// 1 = the pump fills the tank, so start it at 0%; 0 = dry-run lockout.
#ifndef REFILL_AT_EMPTY
  #define REFILL_AT_EMPTY 1
#endif

// 1 = most common relay modules (IN low => relay ON). Set to 0 for
// active-high relay boards. Stored in EEPROM so it can be changed later.
#ifndef RELAY_ACTIVE_LOW
  #define RELAY_ACTIVE_LOW 1
#endif

// -------------------------------------------------------------------
// Pin map (change here to match your board / wiring)
// -------------------------------------------------------------------
// ESP8266 has no GPIO18, GPIO26 or GPIO27, so sensible equivalents are
// used there. Override any of these with -D flags if your wiring differs.
#if defined(ESP8266)
  #ifndef TRIG_PIN
    #define TRIG_PIN 5            // D1
  #endif
  #ifndef ECHO_PIN
    #define ECHO_PIN 4            // D2
  #endif
  #ifndef RELAY_PIN
    #define RELAY_PIN 16          // D0
  #endif
  #ifndef BUZZER_PIN
    #define BUZZER_PIN -1         // no spare pin by default (-1 disables)
  #endif
#else
  #ifndef TRIG_PIN
    #define TRIG_PIN 5            // GPIO5
  #endif
  #ifndef ECHO_PIN
    #define ECHO_PIN 18           // GPIO18 (via 1k/2k divider!)
  #endif
  #ifndef RELAY_PIN
    #define RELAY_PIN 26          // GPIO26, pump relay
  #endif
  #ifndef BUZZER_PIN
    #define BUZZER_PIN 27         // GPIO27, -1 to disable
  #endif
#endif
#ifndef ALERT_LED_PIN
  #define ALERT_LED_PIN 2         // built-in LED, -1 to disable
#endif
#ifndef OVERFLOW_FLOAT_PIN
  #define OVERFLOW_FLOAT_PIN 14   // INPUT_PULLUP, LOW = float tripped
#endif

static const uint32_t CFG_MAGIC    = 0x57415453UL;  // "WATS" (layout includes refillAtEmpty)
static const int      HISTORY_SIZE = 60;
static const uint32_t WIFI_TIMEOUT = 15000UL;
static const uint32_t CONFIG_FETCH_MS = 60000UL;
static const uint32_t WIFI_RETRY_MS   = 10000UL;

// -------------------------------------------------------------------
// Persistent configuration
// -------------------------------------------------------------------
struct Config {
  uint32_t magic;
  float    tankHeightCm;
  float    tankWidthCm;
  float    tankLengthCm;
  float    tankRadiusCm;
  uint8_t  shape;           // 0 = rectangular, 1 = cylindrical
  float    sensorOffsetCm;  // calibration offset subtracted from distance
  float    emptyPct;
  float    lowPct;
  float    highPct;
  float    criticalHighPct;
  float    hysteresisPct;
  uint32_t postIntervalMs;
  uint8_t  pumpMode;        // 0 = auto, 1 = manual
  uint8_t  refillAtEmpty;   // 1 = pump ON at 0%, 0 = dry-run lockout
  uint8_t  relayActiveLow;  // 1 = active-low relay
};

Config cfg;

void saveConfig();  // forward declaration used by loadConfig()

void resetConfig() {
  cfg.magic           = CFG_MAGIC;
  cfg.tankHeightCm    = TANK_HEIGHT_CM;
  cfg.tankWidthCm     = TANK_WIDTH_CM;
  cfg.tankLengthCm    = TANK_LENGTH_CM;
  cfg.tankRadiusCm    = TANK_RADIUS_CM;
  cfg.shape           = (uint8_t)TANK_SHAPE;
  cfg.sensorOffsetCm  = 0.0f;
  cfg.emptyPct        = EMPTY_PCT;
  cfg.lowPct          = LOW_PCT;
  cfg.highPct         = HIGH_PCT;
  cfg.criticalHighPct = CRITICAL_HIGH_PCT;
  cfg.hysteresisPct   = HYSTERESIS_PCT;
  cfg.postIntervalMs  = (uint32_t)POST_INTERVAL_MS;
  cfg.pumpMode        = 0;
  cfg.refillAtEmpty   = REFILL_AT_EMPTY ? 1 : 0;
  cfg.relayActiveLow  = RELAY_ACTIVE_LOW ? 1 : 0;
}

void loadConfig() {
  EEPROM.begin(sizeof(Config) + 16);
  EEPROM.get(0, cfg);
  if (cfg.magic != CFG_MAGIC) {
    Serial.println(F("EEPROM magic mismatch - loading defaults"));
    resetConfig();
    saveConfig();
    return;
  }
  // Basic sanity checks for corrupted / older EEPROM contents.
  if (cfg.tankHeightCm <= 0) cfg.tankHeightCm = TANK_HEIGHT_CM;
  if (cfg.postIntervalMs < 500) cfg.postIntervalMs = POST_INTERVAL_MS;
  if (cfg.shape > 1) cfg.shape = 0;
  if (cfg.pumpMode > 1) cfg.pumpMode = 0;
  if (cfg.relayActiveLow > 1) cfg.relayActiveLow = RELAY_ACTIVE_LOW ? 1 : 0;
}

void saveConfig() {
  cfg.magic = CFG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

// -------------------------------------------------------------------
// Runtime state
// -------------------------------------------------------------------
struct Sample {
  uint32_t t;     // seconds since boot
  float    pct;   // level percentage (NAN on sensor error)
  float    dist;  // distance in cm (NAN on sensor error)
};

WebServerClass server(80);
Sample         history[HISTORY_SIZE];
int            historyCount = 0;
int            historyHead  = 0;

float        lastDistance  = NAN;
float        lastLevelCm   = NAN;
float        lastPct       = NAN;
float        lastVolumeL   = NAN;
bool         sensorOk      = false;
bool         pumpOn        = false;
const char*  lastStatus    = "STARTING";
char         deviceIp[16]  = "unknown";
bool         apMode        = false;

uint32_t lastReadingMs = 0;
uint32_t lastPostMs    = 0;
uint32_t lastConfigMs  = 0;
uint32_t lastWifiMs    = 0;

// -------------------------------------------------------------------
// Small general-purpose helpers
// -------------------------------------------------------------------
const char* fmtFloat(float value) {
  // Rotating buffers so several values can be used in one snprintf().
  static char buffers[12][24];
  static uint8_t idx = 0;
  char* out = buffers[idx++ % 12];
  if (isnan(value) || isinf(value)) {
    snprintf(out, 24, "null");
  } else {
    snprintf(out, 24, "%.2f", value);
  }
  return out;
}

uint32_t uptimeSeconds() {
  return (uint32_t)(millis() / 1000UL);
}

float levelFromDistance(float distance) {
  if (isnan(distance) || cfg.tankHeightCm <= 0) return NAN;
  float level = cfg.tankHeightCm - (distance - cfg.sensorOffsetCm);
  if (level < 0) level = 0;
  if (level > cfg.tankHeightCm) level = cfg.tankHeightCm;
  return level;
}

float percentFromLevel(float level) {
  if (isnan(level) || cfg.tankHeightCm <= 0) return NAN;
  float pct = level / cfg.tankHeightCm * 100.0f;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return pct;
}

float volumeFromLevel(float level) {
  if (isnan(level)) return NAN;
  float cm3;
  if (cfg.shape == 1) {
    cm3 = PI * cfg.tankRadiusCm * cfg.tankRadiusCm * level;
  } else {
    cm3 = cfg.tankWidthCm * cfg.tankLengthCm * level;
  }
  return cm3 / 1000.0f;  // 1000 cm3 = 1 litre
}

const char* statusFor(float pct) {
  if (!sensorOk || isnan(pct)) return "SENSOR_ERROR";
  if (pct <= cfg.emptyPct)     return "EMPTY";
  if (pct < cfg.lowPct)        return "LOW";
  if (pct >= cfg.criticalHighPct) return "OVERFLOW_RISK";
  if (pct >= cfg.highPct)      return "HIGH";
  return "NORMAL";
}

void recomputeDerived() {
  if (!sensorOk || isnan(lastDistance)) return;
  lastLevelCm = levelFromDistance(lastDistance);
  lastPct     = percentFromLevel(lastLevelCm);
  lastVolumeL = volumeFromLevel(lastLevelCm);
  lastStatus  = statusFor(lastPct);
}

bool overflowTripped() {
  // Float switch is wired to GND: LOW means the tank is full.
  return digitalRead(OVERFLOW_FLOAT_PIN) == LOW;
}

void pushHistory(uint32_t t, float pct, float dist) {
  history[historyHead].t    = t;
  history[historyHead].pct  = pct;
  history[historyHead].dist = dist;
  historyHead = (historyHead + 1) % HISTORY_SIZE;
  if (historyCount < HISTORY_SIZE) historyCount++;
}

// -------------------------------------------------------------------
// Pump relay + safety interlocks
// -------------------------------------------------------------------
int relayLevel(bool on) {
  // For an active-low relay the coil is energised by LOW.
  if (cfg.relayActiveLow) return on ? LOW : HIGH;
  return on ? HIGH : LOW;
}

void setPump(bool on) {
  // Hard safety interlocks: never pump with a failed sensor, a full tank,
  // or a tripped overflow float. An empty tank is allowed only when
  // refillAtEmpty is enabled (the pump fills the tank).
  bool tankFull = !isnan(lastPct) && lastPct >= 100.0f;
  bool safe = on && sensorOk && !tankFull && !overflowTripped();
  if (safe != pumpOn) {
    Serial.printf("Pump -> %s%s\n", safe ? "ON" : "OFF",
                  (on && !safe) ? " (blocked by safety interlock)" : "");
  }
  pumpOn = safe;
  digitalWrite(RELAY_PIN, relayLevel(pumpOn));
}

void setPumpMode(uint8_t mode, bool persist) {
  if (mode > 1) return;
  if (cfg.pumpMode != mode) {
    cfg.pumpMode = mode;
    if (persist) saveConfig();
    Serial.printf("Pump mode -> %s\n", mode == 0 ? "auto" : "manual");
  }
}

// Automatic control with hysteresis, used only when no backend command
// was supplied and the local mode is "auto".
void runAutoLogic() {
  if (!sensorOk || isnan(lastPct)) {
    setPump(false);                                   // sensor failure: always stop
  } else if (lastPct <= cfg.emptyPct) {
    setPump(cfg.refillAtEmpty != 0);                  // refill at 0% or dry-run lockout
  } else if (lastPct < cfg.lowPct - cfg.hysteresisPct) {
    setPump(true);                                    // refill starts here
  } else if (lastPct >= cfg.highPct) {
    setPump(false);                                   // tank full enough
  }
  // Otherwise keep the current relay state (hysteresis band).
}

void enforceSafety() {
  if (overflowTripped()) {
    if (pumpOn) Serial.println(F("OVERFLOW float tripped - forcing pump OFF"));
    setPump(false);
  } else if (!sensorOk && pumpOn) {
    Serial.println(F("Sensor error - forcing pump OFF"));
    setPump(false);
  }
}

// -------------------------------------------------------------------
// Ultrasonic measurement (median of 5 filtered samples)
// -------------------------------------------------------------------
float singleDistance() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  // 30 ms timeout ~= 5 m maximum useful range.
  unsigned long duration = pulseIn(ECHO_PIN, HIGH, 30000UL);
  if (duration == 0) return NAN;

  float distance = (float)duration * 0.0343f / 2.0f;  // ~ speed of sound
  if (distance < 2.0f || distance > 500.0f) return NAN;
  return distance;
}

void takeReading() {
  float samples[5];
  int count = 0;
  for (int i = 0; i < 5; i++) {
    float d = singleDistance();
    if (!isnan(d)) samples[count++] = d;
    delay(40);  // let the sensor settle between pings
  }

  if (count == 0) {
    sensorOk     = false;
    lastDistance = NAN;
    lastLevelCm  = NAN;
    lastPct      = NAN;
    lastVolumeL  = NAN;
    lastStatus   = "SENSOR_ERROR";
    Serial.println(F("Sensor error: no valid echo received"));
    setPump(false);  // sensor error: pump must stop
  } else {
    // Insertion sort then pick the middle value (median filter).
    for (int i = 1; i < count; i++) {
      float key = samples[i];
      int j = i - 1;
      while (j >= 0 && samples[j] > key) {
        samples[j + 1] = samples[j];
        j--;
      }
      samples[j + 1] = key;
    }

    sensorOk     = true;
    lastDistance = samples[count / 2];
    lastLevelCm  = levelFromDistance(lastDistance);
    lastPct      = percentFromLevel(lastLevelCm);
    lastVolumeL  = volumeFromLevel(lastLevelCm);
    lastStatus   = statusFor(lastPct);

    Serial.printf("[%lu s] distance=%s cm level=%s cm pct=%s%% volume=%s L status=%s\n",
                  (unsigned long)uptimeSeconds(), fmtFloat(lastDistance),
                  fmtFloat(lastLevelCm), fmtFloat(lastPct), fmtFloat(lastVolumeL),
                  lastStatus);
  }

  pushHistory(uptimeSeconds(), lastPct, lastDistance);
}

// -------------------------------------------------------------------
// Buzzer / LED alerts
// -------------------------------------------------------------------
void setAlarmOutput(bool on) {
  if (ALERT_LED_PIN >= 0) {
    #if LED_ACTIVE_LOW
      digitalWrite(ALERT_LED_PIN, on ? LOW : HIGH);
    #else
      digitalWrite(ALERT_LED_PIN, on ? HIGH : LOW);
    #endif
  }
  if (BUZZER_PIN >= 0) digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
}

void updateAlarm() {
  bool fast = !sensorOk || overflowTripped() ||
              strcmp(lastStatus, "EMPTY") == 0;
  bool slow = strcmp(lastStatus, "LOW") == 0 ||
              strcmp(lastStatus, "HIGH") == 0 ||
              (sensorOk && !isnan(lastPct) && lastPct >= cfg.criticalHighPct);

  static uint32_t lastToggle = 0;
  static bool outputOn = false;
  static bool alarming = false;

  if (!fast && !slow) {
    alarming = false;
    outputOn = false;
    lastToggle = millis();
    setAlarmOutput(false);
    return;
  }

  uint32_t period = fast ? 250UL : 1000UL;
  if (!alarming) {
    alarming = true;
    lastToggle = millis();
    outputOn = true;
    setAlarmOutput(true);
    return;
  }
  if (millis() - lastToggle >= period) {
    lastToggle = millis();
    outputOn = !outputOn;
    setAlarmOutput(outputOn);
  }
}

// -------------------------------------------------------------------
// Tiny JSON helpers (no ArduinoJson, just strstr / atof)
// -------------------------------------------------------------------
bool jsonStringField(const char* json, const char* key, char* out, size_t outLen) {
  if (!json || !key || !out || outLen == 0) return false;
  char needle[64];
  snprintf(needle, sizeof(needle), "\"%s\"", key);

  const char* p = strstr(json, needle);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p != '"') return false;  // e.g. null or a number

  p++;
  size_t n = 0;
  while (*p && *p != '"' && (n + 1) < outLen) out[n++] = *p++;
  out[n] = '\0';
  return true;
}

bool jsonNumber(const char* json, const char* key, float& out) {
  if (!json || !key) return false;
  char needle[64];
  snprintf(needle, sizeof(needle), "\"%s\"", key);

  const char* p = strstr(json, needle);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p == '"') return false;  // string value, not a number
  if (!((*p >= '0' && *p <= '9') || *p == '-' || *p == '+')) return false;

  out = atof(p);
  return true;
}

bool updateFloatField(const char* json, const char* key, float& field,
                      float lo, float hi) {
  float value;
  if (!jsonNumber(json, key, value)) return false;
  if (value < lo) value = lo;
  if (value > hi) value = hi;
  if (fabsf(field - value) < 0.001f) return false;
  field = value;
  return true;
}

// -------------------------------------------------------------------
// Backend: POST /api/ingest and command handling
// -------------------------------------------------------------------
void applyBackendCommand(const char* response) {
  if (!response) response = "";

  char cmd[16];
  char mode[16];
  bool hasCmd = jsonStringField(response, "pumpCommand", cmd, sizeof(cmd));

  // Fast literal strstr() path for the fixed backend contract.
  if (!hasCmd && strstr(response, "\"pumpCommand\":\"on\"")) {
    hasCmd = true;
    strncpy(cmd, "on", sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';
  } else if (!hasCmd && strstr(response, "\"pumpCommand\":\"off\"")) {
    hasCmd = true;
    strncpy(cmd, "off", sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';
  }

  bool hasMode = jsonStringField(response, "mode", mode, sizeof(mode));
  if (!hasMode && strstr(response, "\"mode\":\"auto\"")) {
    hasMode = true;
    strncpy(mode, "auto", sizeof(mode) - 1);
    mode[sizeof(mode) - 1] = '\0';
  } else if (!hasMode && strstr(response, "\"mode\":\"manual\"")) {
    hasMode = true;
    strncpy(mode, "manual", sizeof(mode) - 1);
    mode[sizeof(mode) - 1] = '\0';
  }

  if (hasMode) {
    if (strcmp(mode, "auto") == 0)         setPumpMode(0, true);
    else if (strcmp(mode, "manual") == 0)  setPumpMode(1, true);
  }

  if (hasCmd) {
    // Backend command wins over local logic.
    if (strcmp(cmd, "on") == 0)       setPump(true);
    else if (strcmp(cmd, "off") == 0) setPump(false);
    Serial.printf("Backend pumpCommand=%s\n", cmd);
  } else if (cfg.pumpMode == 0) {
    runAutoLogic();  // no command => local automatic control
  } else {
    // Manual mode with no command: keep the current relay state.
  }

  enforceSafety();  // overflow / sensor error always win
}

void postTelemetry() {
  if (apMode || WiFi.status() != WL_CONNECTED) {
    Serial.println(F("Telemetry skipped: no STA connection"));
    return;
  }

  char body[512];
  snprintf(body, sizeof(body),
           "{\"ts\":%lu,\"distance_cm\":%s,\"level_cm\":%s,\"level_pct\":%s,"
           "\"volume_l\":%s,\"sensor_ok\":%s,\"pump\":\"%s\",\"mode\":\"%s\","
           "\"uptime_s\":%lu,\"ip\":\"%s\"}",
           (unsigned long)uptimeSeconds(),
           fmtFloat(lastDistance), fmtFloat(lastLevelCm), fmtFloat(lastPct),
           fmtFloat(lastVolumeL), sensorOk ? "true" : "false",
           pumpOn ? "on" : "off", cfg.pumpMode == 0 ? "auto" : "manual",
           (unsigned long)uptimeSeconds(), deviceIp);

  HTTPClient http;
  http.begin(String(BACKEND_URL) + "/api/ingest");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  http.setTimeout(4000);
  int code = http.POST(body);
  String response = http.getString();
  http.end();

  Serial.printf("POST /api/ingest -> HTTP %d, response: %s\n",
                code, response.substring(0, 200).c_str());

  // Any failed / non-200 request is treated as "no command": local
  // automatic logic (or manual hold) still runs.
  applyBackendCommand(code == 200 ? response.c_str() : "");
}

// -------------------------------------------------------------------
// Backend: GET /api/device/config
// -------------------------------------------------------------------
void applyDeviceConfig(const char* json) {
  if (!json) return;
  bool changed = false;

  if (updateFloatField(json, "heightCm", cfg.tankHeightCm, 10, 1000)) changed = true;
  if (updateFloatField(json, "widthCm", cfg.tankWidthCm, 1, 1000)) changed = true;
  if (updateFloatField(json, "lengthCm", cfg.tankLengthCm, 1, 1000)) changed = true;
  if (updateFloatField(json, "radiusCm", cfg.tankRadiusCm, 1, 1000)) changed = true;
  if (updateFloatField(json, "emptyPct", cfg.emptyPct, 0, 50)) changed = true;
  if (updateFloatField(json, "lowPct", cfg.lowPct, 1, 99)) changed = true;
  if (updateFloatField(json, "highPct", cfg.highPct, 2, 100)) changed = true;
  if (updateFloatField(json, "criticalHighPct", cfg.criticalHighPct, 2, 100)) changed = true;

  uint8_t shape = cfg.shape;
  if (strstr(json, "\"shape\":\"cylindrical\""))       shape = 1;
  else if (strstr(json, "\"shape\":\"rectangular\""))  shape = 0;
  if (shape != cfg.shape) { cfg.shape = shape; changed = true; }

  uint8_t mode = cfg.pumpMode;
  char modeStr[16];
  if (jsonStringField(json, "mode", modeStr, sizeof(modeStr))) {
    if (strcmp(modeStr, "auto") == 0)        mode = 0;
    else if (strcmp(modeStr, "manual") == 0) mode = 1;
  }
  if (mode != cfg.pumpMode) { cfg.pumpMode = mode; changed = true; }

  uint8_t refill = cfg.refillAtEmpty;
  if (strstr(json, "\"refillAtEmpty\":true"))       refill = 1;
  else if (strstr(json, "\"refillAtEmpty\":false")) refill = 0;
  if (refill != cfg.refillAtEmpty) { cfg.refillAtEmpty = refill; changed = true; }

  // Keep thresholds ordered after applying remote values.
  if (cfg.lowPct <= cfg.emptyPct) { cfg.lowPct = cfg.emptyPct + 1; changed = true; }
  if (cfg.highPct <= cfg.lowPct) { cfg.highPct = cfg.lowPct + 5; changed = true; }
  if (cfg.highPct > 100) { cfg.highPct = 100; changed = true; }
  if (cfg.criticalHighPct < cfg.highPct) { cfg.criticalHighPct = cfg.highPct; changed = true; }
  if (cfg.criticalHighPct > 100) { cfg.criticalHighPct = 100; changed = true; }

  if (changed) {
    saveConfig();
    recomputeDerived();
    Serial.println(F("Configuration updated from backend and saved"));
  }
}

void fetchDeviceConfig() {
  if (apMode || WiFi.status() != WL_CONNECTED) {
    Serial.println(F("Config fetch skipped: no STA connection"));
    return;
  }

  HTTPClient http;
  http.begin(String(BACKEND_URL) + "/api/device/config");
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  http.setTimeout(4000);
  int code = http.GET();
  String payload = http.getString();
  http.end();

  Serial.printf("GET /api/device/config -> HTTP %d\n", code);
  if (code == 200) applyDeviceConfig(payload.c_str());
}

// -------------------------------------------------------------------
// Local HTTP API
// -------------------------------------------------------------------
void corsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, X-Device-Token");
  server.sendHeader("Cache-Control", "no-store");
}

String configJson() {
  String json = "{";
  json += "\"ok\":true,";
  json += "\"tankHeightCm\":" + String(cfg.tankHeightCm, 2) + ",";
  json += "\"tankWidthCm\":" + String(cfg.tankWidthCm, 2) + ",";
  json += "\"tankLengthCm\":" + String(cfg.tankLengthCm, 2) + ",";
  json += "\"tankRadiusCm\":" + String(cfg.tankRadiusCm, 2) + ",";
  json += "\"shape\":" + String(cfg.shape) + ",";
  json += "\"sensorOffsetCm\":" + String(cfg.sensorOffsetCm, 2) + ",";
  json += "\"emptyPct\":" + String(cfg.emptyPct, 2) + ",";
  json += "\"lowPct\":" + String(cfg.lowPct, 2) + ",";
  json += "\"highPct\":" + String(cfg.highPct, 2) + ",";
  json += "\"criticalHighPct\":" + String(cfg.criticalHighPct, 2) + ",";
  json += "\"hysteresisPct\":" + String(cfg.hysteresisPct, 2) + ",";
  json += "\"postIntervalMs\":" + String(cfg.postIntervalMs) + ",";
  json += "\"mode\":\"" + String(cfg.pumpMode == 0 ? "auto" : "manual") + "\",";
  json += "\"refillAtEmpty\":" + String(cfg.refillAtEmpty ? "true" : "false") + ",";
  json += "\"pump\":\"" + String(pumpOn ? "on" : "off") + "\",";
  json += "\"relayActiveLow\":" + String(cfg.relayActiveLow);
  json += "}";
  return json;
}

void handleStatus() {
  corsHeaders();
  char body[640];
  snprintf(body, sizeof(body),
           "{\"ok\":%s,\"distance_cm\":%s,\"level_cm\":%s,\"level_percent\":%s,"
           "\"volume_l\":%s,\"status\":\"%s\",\"sensor_ok\":%s,"
           "\"pump\":\"%s\",\"mode\":\"%s\",\"ip\":\"%s\",\"timestamp\":%lu}",
           sensorOk ? "true" : "false",
           fmtFloat(lastDistance), fmtFloat(lastLevelCm), fmtFloat(lastPct),
           fmtFloat(lastVolumeL), lastStatus, sensorOk ? "true" : "false",
           pumpOn ? "on" : "off", cfg.pumpMode == 0 ? "auto" : "manual",
           deviceIp, (unsigned long)uptimeSeconds());
  server.send(200, "application/json", body);
}

void handleHistory() {
  corsHeaders();
  String json = "{\"ok\":true,\"count\":" + String(historyCount) + ",\"samples\":[";
  for (int i = 0; i < historyCount; i++) {
    int index = (historyHead - historyCount + i + HISTORY_SIZE) % HISTORY_SIZE;
    if (i > 0) json += ",";
    // fmtFloat() emits either a number or the literal `null` — never quote it.
    json += "{\"t\":" + String(history[index].t) +
            ",\"p\":" + String(fmtFloat(history[index].pct)) +
            ",\"d\":" + String(fmtFloat(history[index].dist)) + "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

void handleGetConfig() {
  corsHeaders();
  server.send(200, "application/json", configJson());
}

float argFloat(const char* name, float current) {
  if (!server.hasArg(name)) return current;
  String value = server.arg(name);
  if (value.length() == 0) return current;
  return value.toFloat();  // clamped by the caller
}

void handlePostConfig() {
  corsHeaders();

  Config next = cfg;
  next.tankHeightCm    = constrain(argFloat("tankHeightCm", cfg.tankHeightCm), 10, 1000);
  next.tankWidthCm     = constrain(argFloat("tankWidthCm", cfg.tankWidthCm), 1, 1000);
  next.tankLengthCm    = constrain(argFloat("tankLengthCm", cfg.tankLengthCm), 1, 1000);
  next.tankRadiusCm    = constrain(argFloat("tankRadiusCm", cfg.tankRadiusCm), 1, 1000);
  next.sensorOffsetCm  = constrain(argFloat("sensorOffsetCm", cfg.sensorOffsetCm), -100, 100);
  next.emptyPct        = constrain(argFloat("emptyPct", cfg.emptyPct), 0, 50);
  next.lowPct          = constrain(argFloat("lowPct", cfg.lowPct), 1, 99);
  next.highPct         = constrain(argFloat("highPct", cfg.highPct), 2, 100);
  next.criticalHighPct = constrain(argFloat("criticalHighPct", cfg.criticalHighPct), 2, 100);

  if (server.hasArg("shape")) {
    next.shape = (server.arg("shape").toInt() == 1) ? 1 : 0;
  }
  if (server.hasArg("postIntervalMs")) {
    long interval = server.arg("postIntervalMs").toInt();
    if (interval >= 500 && interval <= 60000) next.postIntervalMs = (uint32_t)interval;
  }
  if (server.hasArg("refillAtEmpty")) {
    next.refillAtEmpty = (server.arg("refillAtEmpty").toInt() != 0) ? 1 : 0;
  }

  if (next.lowPct <= next.emptyPct) next.lowPct = next.emptyPct + 1;
  if (next.highPct <= next.lowPct) next.highPct = next.lowPct + 5;
  if (next.highPct > 100) next.highPct = 100;
  if (next.criticalHighPct < next.highPct) next.criticalHighPct = next.highPct;
  if (next.criticalHighPct > 100) next.criticalHighPct = 100;

  cfg = next;
  saveConfig();
  recomputeDerived();
  enforceSafety();

  server.send(200, "application/json", configJson());
}

void handlePump() {
  corsHeaders();
  if (!server.hasArg("command")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"missing command\"}");
    return;
  }

  String command = server.arg("command");
  if (command == "on") {
    setPumpMode(1, true);  // direct relay control implies manual mode
    setPump(true);
  } else if (command == "off") {
    setPumpMode(1, true);
    setPump(false);
  } else if (command == "auto") {
    setPumpMode(0, true);
    runAutoLogic();
  } else {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"use on, off or auto\"}");
    return;
  }

  enforceSafety();

  char body[160];
  snprintf(body, sizeof(body),
           "{\"ok\":true,\"pump\":\"%s\",\"mode\":\"%s\",\"overflow\":%s}",
           pumpOn ? "on" : "off", cfg.pumpMode == 0 ? "auto" : "manual",
           overflowTripped() ? "true" : "false");
  server.send(200, "application/json", body);
}

void handleOptions() {
  corsHeaders();
  server.send(204);
}

void handleNotFound() {
  corsHeaders();
  server.send(404, "text/plain", "Not found. Try /api/status");
}

const char ROOT_PAGE[] PROGMEM = R"rawliteral(
<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Water Monitor</title>
<style>
body{font-family:system-ui,sans-serif;background:#0b1220;color:#e6f1ff;margin:0;display:grid;place-items:center;min-height:100vh}
.card{background:#121d33;border:1px solid #233357;border-radius:16px;padding:32px;min-width:280px;text-align:center}
h1{margin:0 0 8px;font-size:22px}p{color:#8ea6c8;margin:6px 0}
#v{font-size:56px;font-weight:700;color:#38bdf8;margin:16px 0}
a{color:#38bdf8;text-decoration:none;font-size:14px}code{background:#0b1220;padding:2px 6px;border-radius:5px}
</style></head><body>
<div class="card"><h1>Water Monitor</h1><p>Live tank level</p>
<div id="v">--%</div><p id="s">connecting...</p>
<p id="p">pump: --</p>
<p><a href="/api/status">status</a> &nbsp; <a href="/api/history">history</a> &nbsp; <a href="/api/config">config</a></p>
<p><code id="ip"></code></p></div>
<script>
async function tick(){
 try{
  const r=await fetch('/api/status',{cache:'no-store'});const d=await r.json();
  document.getElementById('v').textContent=d.level_percent==null?'--%':d.level_percent.toFixed(1)+'%';
  document.getElementById('s').textContent=d.status;
  document.getElementById('p').textContent='pump: '+d.pump+' ('+d.mode+')';
  document.getElementById('ip').textContent=d.ip;
 }catch(e){document.getElementById('s').textContent='offline';}
}
tick();setInterval(tick,3000);
</script></body></html>
)rawliteral";

void handleRoot() {
  corsHeaders();
  server.send_P(200, "text/html", ROOT_PAGE);
}

void registerRoutes() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/history", HTTP_GET, handleHistory);
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handlePostConfig);
  server.on("/api/pump", HTTP_POST, handlePump);
  server.on("/", HTTP_OPTIONS, handleOptions);
  server.on("/api/status", HTTP_OPTIONS, handleOptions);
  server.on("/api/history", HTTP_OPTIONS, handleOptions);
  server.on("/api/config", HTTP_OPTIONS, handleOptions);
  server.on("/api/pump", HTTP_OPTIONS, handleOptions);
  server.onNotFound(handleNotFound);
}

// -------------------------------------------------------------------
// WiFi setup / watchdog
// -------------------------------------------------------------------
void setupWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print(F("Connecting to WiFi: "));
  Serial.println(WIFI_SSID);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT) {
    delay(500);
    Serial.print('.');
  }

  if (WiFi.status() == WL_CONNECTED) {
    snprintf(deviceIp, sizeof(deviceIp), "%s", WiFi.localIP().toString().c_str());
    Serial.println();
    Serial.print(F("Connected. IP: "));
    Serial.println(deviceIp);
  } else {
    Serial.println();
    Serial.println(F("WiFi failed - starting AP WaterMonitor-AP (192.168.4.1)"));
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                      IPAddress(255, 255, 255, 0));
    WiFi.softAP("WaterMonitor-AP", "12345678");
    apMode = true;
    snprintf(deviceIp, sizeof(deviceIp), "%s", WiFi.softAPIP().toString().c_str());
    Serial.print(F("AP IP: "));
    Serial.println(deviceIp);
  }

  // ESP8266mDNS::begin() wants a mutable char*, so use an array.
  char mdnsName[] = "water-monitor";
  if (MDNS.begin(mdnsName)) {
    Serial.println(F("mDNS: http://water-monitor.local"));
  }
}

void checkWifi() {
  if (apMode) return;  // never tear down the fallback AP
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWifiMs < WIFI_RETRY_MS) return;

  lastWifiMs = millis();
  Serial.println(F("WiFi link lost - reconnecting"));
  WiFi.reconnect();
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(deviceIp, sizeof(deviceIp), "%s", WiFi.localIP().toString().c_str());
    Serial.print(F("Reconnected. IP: "));
    Serial.println(deviceIp);
  }
}

// -------------------------------------------------------------------
// setup() / loop()
// -------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(100);

  pinMode(TRIG_PIN, OUTPUT);
  digitalWrite(TRIG_PIN, LOW);
  pinMode(ECHO_PIN, INPUT);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW);  // ensure pump OFF
  pinMode(OVERFLOW_FLOAT_PIN, INPUT_PULLUP);
  if (ALERT_LED_PIN >= 0) {
    pinMode(ALERT_LED_PIN, OUTPUT);
    #if LED_ACTIVE_LOW
      digitalWrite(ALERT_LED_PIN, HIGH);
    #else
      digitalWrite(ALERT_LED_PIN, LOW);
    #endif
  }
  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT);
    digitalWrite(BUZZER_PIN, LOW);
  }

  loadConfig();
  digitalWrite(RELAY_PIN, relayLevel(false));  // pump starts OFF

  setupWifi();
  fetchDeviceConfig();  // boot-time config sync (skipped in AP mode)

  registerRoutes();
  server.begin();
  Serial.println(F("Local HTTP API listening on port 80"));

  takeReading();
  lastReadingMs = millis();
  lastPostMs    = millis();
  lastConfigMs  = millis();
  lastWifiMs    = millis();

  postTelemetry();  // immediate first telemetry frame
}

void loop() {
  server.handleClient();
  #if defined(ESP8266)
    MDNS.update();
  #endif

  enforceSafety();   // float switch / sensor error override everything
  updateAlarm();
  checkWifi();

  uint32_t now = millis();
  if (now - lastPostMs >= cfg.postIntervalMs) {
    lastPostMs = now;
    takeReading();
    postTelemetry();
  }

  if (now - lastConfigMs >= CONFIG_FETCH_MS) {
    lastConfigMs = now;
    fetchDeviceConfig();
  }
}
