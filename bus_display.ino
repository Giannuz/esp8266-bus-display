// Bus Display - NodeMCU ESP8266
// 16x2 I2C LCD (SDA = D2, SCL = D1), buzzer on D5
// Libraries: LiquidCrystal I2C, ArduinoJson (v7), MQTT (Joel Gaehwiler / 256dpi)
// Tools -> Flash Size: choose an entry with a filesystem (for example 4MB FS:2MB)

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <MQTT.h>
#include <Wire.h>
#include <time.h>
#include <LittleFS.h>
#include <LiquidCrystal_I2C.h>
#include <ArduinoJson.h>

// ================= FIXED CONFIGURATION =================
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

const char* MQTT_HOST = "mqtt.example.local";  // MQTT broker address
const uint16_t MQTT_PORT = 1883;
const char* MQTT_USER = "";  // Leave empty for an anonymous broker
const char* MQTT_PASS = "";

const char* API_PATH = "/api/arrivals?stop=";  // Fixed URL path

// Topics
const char* T_SET       = "busdisplay/set/";          // Commands: busdisplay/set/<key>
const char* T_STATE     = "busdisplay/state";         // Current configuration (JSON, retained)
const char* T_BUS       = "busdisplay/bus";           // Next bus (JSON)
const char* T_AVAIL     = "busdisplay/availability";  // online / offline
const char* T_HA_STATUS = "homeassistant/status";     // "online" when HA starts

const int BUZZER_PIN = 14;  // D5
const unsigned long API_RESYNC_MS = 300000;  // Resync time from the API when NTP is unavailable
const char* TZ_INFO = "CET-1CEST,M3.5.0,M10.5.0/3";

// ================= SETTINGS MODIFIABLE THROUGH MQTT =================
String apiHost = "api.example.local:1873";  // API server (IP or hostname, with port)
String stopId = "STOP_ID";
String lineFilter = "";            // Empty means all lines
int displayMode = 0;               // 0 = AUTO, 1 = fixed ON, 2 = fixed OFF
int nightStartMin = 23 * 60;       // Display switches off at...
int nightEndMin   = 6 * 60;        // ...and back on at
bool buzzerEnabled = true;
bool buzzerWeekdaysOnly = true;
int buzzStartMin = 7 * 60 + 18;
int buzzEndMin   = 7 * 60 + 25;
int buzzThreshold = 3;             // Minutes
unsigned long refreshMs = 20000;
const unsigned long BUZZ_COOLDOWN_MS = 360000;

// ================= SETTINGS STORAGE =================
const char* SETTINGS_FILE = "/settings.json";
const bool SAVE_DISPLAY_MODE = false;       // false: AUTO/ON/OFF is not saved
const unsigned long SAVE_DELAY_MS = 5000;   // Write 5 seconds after the latest change
bool settingsDirty = false;
unsigned long lastSettingsChange = 0;
String lastSavedJson = "";

// ================= INTERNAL STATE =================
LiquidCrystal_I2C lcd(0x3F, 16, 2);

WiFiClient mqttNet;    // client dedicato a MQTT
WiFiClient httpNet;    // client dedicato alle richieste HTTP (NON condividere con MQTT)
MQTTClient mqtt(1024);

String deviceId;
bool discoveryPending = false;
bool statePending = false;

bool displayOn = true;
bool forceFetch = true;
unsigned long lastFetch = 0;
unsigned long lastMqttAttempt = 0;

bool apiTimeValid = false;
long apiSecondsOfDay = 0;
unsigned long apiSyncMillis = 0;
int apiWeekday = 0;

bool hasAlerted = false;
String lastAlertLine = "";
unsigned long lastAlertMillis = 0;

// ================= UTILITIES =================
void showLines(String l1, String l2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(l1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(l2.substring(0, 16));
}

// "017/" -> "17", " 045 " -> "45"
String normalizeLine(String s) {
  s.trim();
  s.replace("/", "");
  while (s.length() > 1 && s[0] == '0') s.remove(0, 1);
  s.toUpperCase();
  return s;
}

bool parseHHMM(const String& s, int& outMin) {
  int c = s.indexOf(':');
  if (c < 1 || c > 2 || s.length() < 4) return false;
  int h = s.substring(0, c).toInt();
  int m = s.substring(c + 1).toInt();
  if (h < 0 || h > 23 || m < 0 || m > 59) return false;
  outMin = h * 60 + m;
  return true;
}

String fmtHHMM(int minutes) {
  char b[6];
  snprintf(b, sizeof(b), "%02d:%02d", minutes / 60, minutes % 60);
  return String(b);
}

// Accepts values such as "server.example.local:1873" or "http://server.example.local:8080/"
// and returns "host[:port]". Returns "" if the value is invalid.
String normalizeHost(String s) {
  s.trim();
  if (s.startsWith("http://")) s.remove(0, 7);
  else if (s.startsWith("https://")) return "";  // HTTPS is not supported by this sketch
  while (s.endsWith("/")) s.remove(s.length() - 1);
  if (s.length() == 0 || s.length() > 64) return "";
  for (unsigned int i = 0; i < s.length(); i++) {
    char c = s[i];
    bool ok = isAlphaNumeric(c) || c == '.' || c == '-' || c == ':' || c == '_';
    if (!ok) return "";  // No spaces, slashes, or other characters
  }
  return s;
}

bool parseBool(const String& v) {
  return v.equalsIgnoreCase("ON") || v == "1" || v.equalsIgnoreCase("true");
}

// ================= SETTINGS STORAGE (LittleFS) =================
String settingsToJson() {
  JsonDocument doc;
  doc["api_host"] = apiHost;
  doc["stop"] = stopId;
  doc["line"] = lineFilter;
  if (SAVE_DISPLAY_MODE) doc["display_mode"] = displayMode;
  doc["night_start"] = nightStartMin;
  doc["night_end"] = nightEndMin;
  doc["buzzer_enabled"] = buzzerEnabled;
  doc["buzzer_weekdays_only"] = buzzerWeekdaysOnly;
  doc["buzzer_start"] = buzzStartMin;
  doc["buzzer_end"] = buzzEndMin;
  doc["buzzer_threshold"] = buzzThreshold;
  doc["refresh_s"] = refreshMs / 1000;
  String out;
  serializeJson(doc, out);
  return out;
}

bool validMinute(int v) { return v >= 0 && v < 1440; }

void loadSettings() {
  if (!LittleFS.exists(SETTINGS_FILE)) return;
  File f = LittleFS.open(SETTINGS_FILE, "r");
  if (!f) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return;  // Corrupt file: keep the default values

  if (doc["api_host"].is<const char*>()) {
    String h = normalizeHost(doc["api_host"].as<String>());
    if (h.length()) apiHost = h;
  }
  if (doc["stop"].is<const char*>() && strlen(doc["stop"].as<const char*>()) > 0)
    stopId = doc["stop"].as<String>();
  if (doc["line"].is<const char*>())
    lineFilter = doc["line"].as<String>();
  if (SAVE_DISPLAY_MODE && doc["display_mode"].is<int>()) {
    int m = doc["display_mode"];
    if (m >= 0 && m <= 2) displayMode = m;
  }
  if (doc["night_start"].is<int>() && validMinute(doc["night_start"])) nightStartMin = doc["night_start"];
  if (doc["night_end"].is<int>() && validMinute(doc["night_end"])) nightEndMin = doc["night_end"];
  if (doc["buzzer_enabled"].is<bool>()) buzzerEnabled = doc["buzzer_enabled"];
  if (doc["buzzer_weekdays_only"].is<bool>()) buzzerWeekdaysOnly = doc["buzzer_weekdays_only"];
  if (doc["buzzer_start"].is<int>() && validMinute(doc["buzzer_start"])) buzzStartMin = doc["buzzer_start"];
  if (doc["buzzer_end"].is<int>() && validMinute(doc["buzzer_end"])) buzzEndMin = doc["buzzer_end"];
  if (doc["buzzer_threshold"].is<int>()) {
    int n = doc["buzzer_threshold"];
    if (n >= 0 && n <= 60) buzzThreshold = n;
  }
  if (doc["refresh_s"].is<int>()) {
    int n = doc["refresh_s"];
    if (n >= 5 && n <= 600) refreshMs = (unsigned long)n * 1000;
  }

  lastSavedJson = settingsToJson();  // Avoid an unnecessary rewrite at startup
}

void markSettingsChanged() {
  settingsDirty = true;
  lastSettingsChange = millis();
}

// Write only when SAVE_DELAY_MS has elapsed since the latest change and the content differs
void saveSettingsIfNeeded() {
  if (!settingsDirty) return;
  if (millis() - lastSettingsChange < SAVE_DELAY_MS) return;
  settingsDirty = false;

  String json = settingsToJson();
  if (json == lastSavedJson) return;

  File f = LittleFS.open(SETTINGS_FILE, "w");
  if (!f) return;
  f.print(json);
  f.close();
  lastSavedJson = json;
}

// ================= WIFI / TIME =================
void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  showLines("Connecting to WiFi", "...");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
  }
}

bool ntpValid() {
  return time(nullptr) > 1700000000UL;
}

void syncTime() {
  configTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  showLines("Synchronizing time", "...");
  unsigned long start = millis();
  while (!ntpValid() && millis() - start < 15000) {
    delay(300);
  }
  // If it fails, the core SNTP service continues retrying in the background
}

// Day of week (0 = Sunday ... 6 = Saturday)
int dayOfWeek(int y, int m, int d) {
  static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y -= 1;
  return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

// Parse "2026-11-08T16:06:16+01:00" and store the local date and time
void storeApiTime(const char* iso) {
  if (iso == nullptr || strlen(iso) < 19) return;
  String s(iso);
  int y   = s.substring(0, 4).toInt();
  int mo  = s.substring(5, 7).toInt();
  int d   = s.substring(8, 10).toInt();
  int h   = s.substring(11, 13).toInt();
  int m   = s.substring(14, 16).toInt();
  int sec = s.substring(17, 19).toInt();
  if (y < 2020 || mo < 1 || mo > 12 || d < 1 || d > 31) return;
  if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return;
  apiWeekday = dayOfWeek(y, mo, d);
  apiSecondsOfDay = (long)h * 3600 + m * 60 + sec;
  apiSyncMillis = millis();
  apiTimeValid = true;
}

// Seconds since midnight (local time), or -1 if unknown
long currentSecondsOfDay() {
  if (ntpValid()) {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return (long)t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
  }
  if (apiTimeValid) {
    long elapsed = (millis() - apiSyncMillis) / 1000;
    return (apiSecondsOfDay + elapsed) % 86400;
  }
  return -1;
}

// Day of week (0 = Sunday ... 6 = Saturday), or -1 if unknown
int currentWeekday() {
  if (ntpValid()) {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_wday;
  }
  if (apiTimeValid) {
    long elapsed = (millis() - apiSyncMillis) / 1000;
    long days = (apiSecondsOfDay + elapsed) / 86400;  // Handle midnight rollover
    return (apiWeekday + days) % 7;
  }
  return -1;
}

// ================= DISPLAY / BUZZER LOGIC =================
bool isNight() {
  long secs = currentSecondsOfDay();
  if (secs < 0) return false;  // Unknown time: leave the display on
  int mod = secs / 60;
  if (nightStartMin == nightEndMin) return false;
  if (nightStartMin > nightEndMin) return (mod >= nightStartMin || mod < nightEndMin);
  return (mod >= nightStartMin && mod < nightEndMin);
}

bool displayWanted() {
  if (displayMode == 1) return true;
  if (displayMode == 2) return false;
  return !isNight();
}

bool inBuzzWindow() {
  if (!buzzerEnabled) return false;
  long secs = currentSecondsOfDay();
  int wday = currentWeekday();
  if (secs < 0 || wday < 0) return false;    // Unknown time: do not buzz
  if (buzzerWeekdaysOnly && (wday == 0 || wday == 6)) return false;
  int mod = secs / 60;
  return (mod >= buzzStartMin && mod <= buzzEndMin);
}

void setDisplay(bool on) {
  if (on == displayOn) return;
  displayOn = on;
  if (on) {
    lcd.backlight();
    forceFetch = true;  // Redraw immediately
  } else {
    lcd.clear();
    lcd.noBacklight();
  }
  statePending = true;  // Update display state in MQTT/HA
}

// Active buzzer. For a passive buzzer: tone(BUZZER_PIN, 2000, 200); delay(350);
void beep(int times) {
  for (int i = 0; i < times; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(200);
    digitalWrite(BUZZER_PIN, LOW);
    delay(150);
  }
}

// ================= MQTT: STATE =================
void publishState() {
  JsonDocument doc;
  doc["api_host"] = apiHost;
  doc["stop"] = stopId;
  doc["line"] = lineFilter;
  const char* modes[] = {"AUTO", "ON", "OFF"};
  doc["display_mode"] = modes[displayMode];
  doc["display_on"] = displayOn;
  doc["night_start"] = fmtHHMM(nightStartMin);
  doc["night_end"] = fmtHHMM(nightEndMin);
  doc["buzzer_enabled"] = buzzerEnabled;
  doc["buzzer_weekdays_only"] = buzzerWeekdaysOnly;
  doc["buzzer_start"] = fmtHHMM(buzzStartMin);
  doc["buzzer_end"] = fmtHHMM(buzzEndMin);
  doc["buzzer_threshold"] = buzzThreshold;
  doc["refresh_s"] = refreshMs / 1000;
  doc["ntp_ok"] = ntpValid();

  String out;
  serializeJson(doc, out);
  mqtt.publish(T_STATE, out, true, 0);  // topic, payload, retained, qos
}

// ================= MQTT: DISCOVERY =================
// Common fields for all entities (name, unique id, availability, device)
void discCommon(JsonDocument& d, const char* obj, const char* name) {
  d["name"] = name;
  d["unique_id"] = deviceId + "_" + obj;
  d["has_entity_name"] = true;
  d["availability_topic"] = T_AVAIL;
  JsonObject dev = d["device"].to<JsonObject>();
  dev["identifiers"].to<JsonArray>().add(deviceId);
  dev["name"] = "Bus Display";
  dev["manufacturer"] = "DIY";
  dev["model"] = "NodeMCU ESP8266";
}

void discSend(const char* component, const char* obj, JsonDocument& d) {
  if (!mqtt.connected()) return;
  String topic = "homeassistant/" + String(component) + "/" + deviceId + "/" + obj + "/config";
  String payload;
  serializeJson(d, payload);
  mqtt.publish(topic, payload, true, 0);
  mqtt.loop();
  delay(10);
}

String tmplField(const char* field) {
  return "{{ value_json." + String(field) + " }}";
}

String tmplBool(const char* field) {
  return "{{ 'ON' if value_json." + String(field) + " else 'OFF' }}";
}

String cmdTopic(const char* key) {
  return String(T_SET) + key;
}

void discSensorBus(const char* obj, const char* name, const char* field, const char* unit, const char* icon) {
  JsonDocument d;
  discCommon(d, obj, name);
  d["state_topic"] = T_BUS;
  d["value_template"] = "{{ value_json." + String(field) + " if value_json.available else none }}";
  if (unit) d["unit_of_measurement"] = unit;
  if (icon) d["icon"] = icon;
  discSend("sensor", obj, d);
}

void discBinary(const char* obj, const char* name, const char* field, const char* icon) {
  JsonDocument d;
  discCommon(d, obj, name);
  d["state_topic"] = T_STATE;
  d["value_template"] = tmplBool(field);
  d["payload_on"] = "ON";
  d["payload_off"] = "OFF";
  d["entity_category"] = "diagnostic";
  if (icon) d["icon"] = icon;
  discSend("binary_sensor", obj, d);
}

void discSwitch(const char* obj, const char* name, const char* key, const char* field, const char* icon) {
  JsonDocument d;
  discCommon(d, obj, name);
  d["command_topic"] = cmdTopic(key);
  d["state_topic"] = T_STATE;
  d["value_template"] = tmplBool(field);
  d["payload_on"] = "ON";
  d["payload_off"] = "OFF";
  d["state_on"] = "ON";
  d["state_off"] = "OFF";
  d["retain"] = true;
  if (icon) d["icon"] = icon;
  discSend("switch", obj, d);
}

void discNumber(const char* obj, const char* name, const char* key, const char* field,
                int mn, int mx, const char* unit, const char* icon) {
  JsonDocument d;
  discCommon(d, obj, name);
  d["command_topic"] = cmdTopic(key);
  d["state_topic"] = T_STATE;
  d["value_template"] = tmplField(field);
  d["min"] = mn;
  d["max"] = mx;
  d["step"] = 1;
  d["mode"] = "box";
  d["unit_of_measurement"] = unit;
  d["retain"] = true;
  if (icon) d["icon"] = icon;
  discSend("number", obj, d);
}

void discText(const char* obj, const char* name, const char* key, const char* field,
              const char* pattern, int maxLen, const char* icon) {
  JsonDocument d;
  discCommon(d, obj, name);
  d["command_topic"] = cmdTopic(key);
  d["state_topic"] = T_STATE;
  d["value_template"] = tmplField(field);
  d["min"] = 0;
  d["max"] = maxLen;
  if (pattern) d["pattern"] = pattern;
  d["retain"] = true;
  if (icon) d["icon"] = icon;
  discSend("text", obj, d);
}

void discSelectDisplay() {
  JsonDocument d;
  discCommon(d, "display_mode", "Display mode");
  d["command_topic"] = cmdTopic("display");
  d["state_topic"] = T_STATE;
  d["value_template"] = tmplField("display_mode");
  JsonArray opts = d["options"].to<JsonArray>();
  opts.add("AUTO");
  opts.add("ON");
  opts.add("OFF");
  d["icon"] = "mdi:monitor";
  // no retain: an OFF retained would turn off the display at every restart
  discSend("select", "display_mode", d);
}

void discButtonTest() {
  JsonDocument d;
  discCommon(d, "buzzer_test", "Buzzer test");
  d["command_topic"] = cmdTopic("buzzer_test");
  d["payload_press"] = "1";
  d["icon"] = "mdi:bell-ring";
  discSend("button", "buzzer_test", d);
}

void publishDiscovery() {
  const char* HHMM = "^([01][0-9]|2[0-3]):[0-5][0-9]$";

  // Sensors (next bus)
  discSensorBus("bus_minutes", "Minutes to next bus", "minutes", "min", "mdi:bus-clock");
  discSensorBus("bus_line", "Next bus line", "line", nullptr, "mdi:bus");
  discSensorBus("bus_destination", "Next bus destination", "destination", nullptr, "mdi:map-marker");

  // Diagnostics
  discBinary("display_on", "Display on", "display_on", "mdi:monitor");
  discBinary("ntp_ok", "NTP synced", "ntp_ok", "mdi:clock-check");

  // Display
  discSelectDisplay();
  discText("night_start", "Display off time", "night_start", "night_start", HHMM, 5, "mdi:weather-night");
  discText("night_end", "Display on time", "night_end", "night_end", HHMM, 5, "mdi:weather-sunny");

  // Stop / line
  discText("line", "Monitored line", "line", "line", nullptr, 8, "mdi:bus-stop");
  discText("stop", "Stop", "stop", "stop", nullptr, 12, "mdi:bus-stop-covered");
  discText("api_host", "API server", "api_host", "api_host", nullptr, 64, "mdi:server-network");

  // Buzzer
  discSwitch("buzzer", "Buzzer", "buzzer", "buzzer_enabled", "mdi:bell");
  discSwitch("buzzer_weekdays", "Buzzer weekdays only", "buzzer_weekdays_only", "buzzer_weekdays_only", "mdi:calendar-week");
  discText("buzzer_start", "Buzzer start", "buzzer_start", "buzzer_start", HHMM, 5, "mdi:clock-start");
  discText("buzzer_end", "Buzzer end", "buzzer_end", "buzzer_end", HHMM, 5, "mdi:clock-end");
  discNumber("buzzer_threshold", "Buzzer threshold", "buzzer_threshold", "buzzer_threshold", 0, 60, "min", "mdi:timer-alert");
  discButtonTest();

  // Update
  discNumber("refresh", "Update interval", "refresh", "refresh_s", 5, 600, "s", "mdi:refresh");
}

// ================= MQTT: COMMANDS =================
// The callback does not publish anything: it sets flags handled by the loop()
void onMessage(String &t, String &payload) {
  String v = payload;
  v.trim();

  // Home Assistant has started: republish the entities
  if (t == T_HA_STATUS) {
    if (v == "online") discoveryPending = true;
    return;
  }

  if (!t.startsWith(T_SET)) return;
  String key = t.substring(strlen(T_SET));
  bool ok = true;
  int tmp;

  if (key == "api_host") {
    String h = normalizeHost(v);
    if (h.length()) apiHost = h; else ok = false;
  } else if (key == "line") {
    lineFilter = (v.equalsIgnoreCase("all") || v == "*") ? "" : normalizeLine(v);
  } else if (key == "stop") {
    if (v.length() == 0) ok = false; else stopId = v;
  } else if (key == "display") {
    if (v.equalsIgnoreCase("AUTO")) displayMode = 0;
    else if (v.equalsIgnoreCase("ON")) displayMode = 1;
    else if (v.equalsIgnoreCase("OFF")) displayMode = 2;
    else ok = false;
  } else if (key == "night_start") {
    if (parseHHMM(v, tmp)) nightStartMin = tmp; else ok = false;
  } else if (key == "night_end") {
    if (parseHHMM(v, tmp)) nightEndMin = tmp; else ok = false;
  } else if (key == "buzzer") {
    buzzerEnabled = parseBool(v);
  } else if (key == "buzzer_weekdays_only") {
    buzzerWeekdaysOnly = parseBool(v);
  } else if (key == "buzzer_start") {
    if (parseHHMM(v, tmp)) buzzStartMin = tmp; else ok = false;
  } else if (key == "buzzer_end") {
    if (parseHHMM(v, tmp)) buzzEndMin = tmp; else ok = false;
  } else if (key == "buzzer_threshold") {
    int n = v.toInt();
    if (n >= 0 && n <= 60) buzzThreshold = n; else ok = false;
  } else if (key == "refresh") {
    int n = v.toInt();
    if (n >= 5 && n <= 600) refreshMs = (unsigned long)n * 1000; else ok = false;
  } else if (key == "buzzer_test") {
    beep(1);
    return;
  } else if (key == "factory_reset") {
    LittleFS.remove(SETTINGS_FILE);
    delay(200);
    ESP.restart();
    return;
  } else {
    ok = false;
  }

  if (ok) {
    forceFetch = true;
    markSettingsChanged();
    statePending = true;
  }
}

void mqttEnsure() {
  if (mqtt.connected()) return;
  if (millis() - lastMqttAttempt < 5000 && lastMqttAttempt != 0) return;
  lastMqttAttempt = millis();

  String clientId = "busdisplay-" + String(ESP.getChipId(), HEX);
  bool useAuth = strlen(MQTT_USER) > 0;

  mqtt.setWill(T_AVAIL, "offline", true, 0);  // Must be set before connect()

  if (mqtt.connect(clientId.c_str(), useAuth ? MQTT_USER : "", useAuth ? MQTT_PASS : "")) {
    mqtt.publish(T_AVAIL, "online", true, 0);
    mqtt.subscribe(String(T_SET) + "#");
    mqtt.subscribe(T_HA_STATUS);
    statePending = true;
    discoveryPending = true;  // Publish entities immediately after connecting
  }
}

// ================= API / BUS =================
// Buzz if, during the configured window, a bus for the selected line arrives within the threshold
void checkBuzzer(JsonArray arrivals) {
  if (!inBuzzWindow()) return;

  for (size_t i = 0; i < arrivals.size(); i++) {
    String linea = arrivals[i]["Linea"].as<String>();
    if (lineFilter.length() && normalizeLine(linea) != lineFilter) continue;

    String prev = arrivals[i]["Prev"].as<String>();
    if (prev.length() == 0 || !isDigit(prev[0])) continue;  // Ignore non-numeric values
    if (prev.toInt() > buzzThreshold) continue;

    if (hasAlerted && linea == lastAlertLine &&
        millis() - lastAlertMillis < BUZZ_COOLDOWN_MS) {
      continue;  // Already alerted for this line
    }

    beep(3);
    hasAlerted = true;
    lastAlertLine = linea;
    lastAlertMillis = millis();
    return;
  }
}

// show = update the display; buzz = check the buzzer. The fallback clock is always refreshed.
void fetchArrivals(bool show, bool buzz) {
  HTTPClient http;
  String url = "http://" + apiHost + API_PATH + stopId;

  if (!http.begin(httpNet, url)) {
    if (show) showLines("Error", "Invalid URL");
    return;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    if (show) showLines("HTTP Error", String(code));
    http.end();
    return;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream());
  http.end();

  if (err) {
    if (show) showLines("JSON Error", err.c_str());
    return;
  }

  storeApiTime(doc["current_time"] | "");

  JsonArray arrivals = doc["arrivals"];

  // Closest bus, respecting the line filter
  int best = -1;
  int bestMin = 9999;
  if (!arrivals.isNull()) {
    for (size_t i = 0; i < arrivals.size(); i++) {
      String linea = arrivals[i]["Linea"].as<String>();
      if (lineFilter.length() && normalizeLine(linea) != lineFilter) continue;
      String prev = arrivals[i]["Prev"].as<String>();
      if (prev.length() == 0 || !isDigit(prev[0])) continue;
      int minutes = prev.toInt();
      if (minutes < bestMin) {
        bestMin = minutes;
        best = i;
      }
    }
  }

  if (best < 0) {
    if (show) {
      showLines("Stop " + stopId,
                lineFilter.length() ? String("No bus " + lineFilter) : String("No bus"));
    }
    if (mqtt.connected()) mqtt.publish(T_BUS, "{\"available\":false}");
  } else {
    String linea = arrivals[best]["Linea"].as<String>();
    String dest  = arrivals[best]["Destinazione"].as<String>();
    linea.replace("/", "");

    if (show) showLines(linea + " " + dest, "Arrival: " + String(bestMin) + " min");

    if (mqtt.connected()) {
      JsonDocument out;
      out["available"] = true;
      out["line"] = linea;
      out["destination"] = dest;
      out["minutes"] = bestMin;
      String s;
      serializeJson(out, s);
      mqtt.publish(T_BUS, s);
    }
  }

  if (buzz && !arrivals.isNull()) checkBuzzer(arrivals);  // Display first, then buzzer
}

// ================= SETUP / LOOP =================
void setup() {
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  deviceId = "busdisplay_" + String(ESP.getChipId(), HEX);

  Wire.begin(4, 5);  // SDA = GPIO4 (D2), SCL = GPIO5 (D1)
  lcd.init();
  lcd.backlight();

  LittleFS.begin();
  loadSettings();    // Before connecting, so retained messages receive already loaded values

  connectWifi();
  syncTime();

  mqtt.begin(MQTT_HOST, MQTT_PORT, mqttNet);
  mqtt.onMessage(onMessage);
  mqtt.setTimeout(1000);
  mqtt.setKeepAlive(30);
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWifi();
  mqttEnsure();
  mqtt.loop();
  saveSettingsIfNeeded();

  if (mqtt.connected()) {
    if (discoveryPending) {
      discoveryPending = false;
      publishDiscovery();
      statePending = true;
    }
    if (statePending) {
      statePending = false;
      publishState();
    }
  }

  bool wantDisplay = displayWanted();
  setDisplay(wantDisplay);

  bool buzzNeeded = inBuzzWindow();
  bool timeNeeded = !ntpValid() && (!apiTimeValid || millis() - apiSyncMillis > API_RESYNC_MS);
  unsigned long now = millis();

  if (wantDisplay || buzzNeeded) {
    if (forceFetch || now - lastFetch >= refreshMs) {
      lastFetch = now;
      forceFetch = false;
      fetchArrivals(wantDisplay, buzzNeeded);
    }
  } else if (timeNeeded && now - lastFetch >= API_RESYNC_MS) {
    lastFetch = now;
    fetchArrivals(false, false);  // Used only to keep the fallback clock aligned
  }

  delay(20);
}