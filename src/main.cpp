#include <Arduino.h>
#include <cmath>
#include <WiFi.h>
#include <atomic>
#include <mqtt_client.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"
#include "broker_ca.h"

// Room monitor with MQTT over verified TLS.
// Pipeline:
//   BMP280 + outdoor confirmation button --> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> EMQX Serverless broker
//                                                               |
//                          Node-RED on your laptop  <-----------+  (subscribes to iot/<TEAM_ID>/#)
//                          dashboard + offline alert
//
// Topics (replace T29 with your team ID):
//   iot/T29/room/telemetry  JSON, every PERIOD_MS, QoS 0, not retained
//   iot/T29/room/status     "online" / "offline", retained. "offline" is the Last Will:
//                      the BROKER publishes it for you when your device disappears.
//
// Secrets (Wi-Fi password, MQTT password) are NOT in this file. They are typed once in the
// Serial Monitor and stored in NVS flash with the Preferences library.
//
// Serial commands at startup:  PROVISION (re-enter credentials), FORGET (erase them)
// Serial commands while running: HELP, STATUS, PUB, PROVISION, FORGET

// ---------------- Team settings (not secret) ----------------
#define TEAM_ID "T29"   // your team number from Canvas, e.g. "T07"

constexpr uint16_t MQTT_PORT        = 8883;    // MQTT over TLS
constexpr uint16_t MQTT_KEEPALIVE_S = 15;      // broker declares us dead after ~1.5 x this
constexpr uint32_t WIFI_RETRY_MS    = 20000;   // call WiFi.begin() again if still down

// Thirty seconds gives 2,880 readings per day. Local alerts update once a second.
constexpr uint32_t PERIOD_MS = 30000;
constexpr float HOT_C = 28.0f;
constexpr uint32_t OUTSIDE_CONFIRM_MS = 30 * 60 * 1000;
bool outsideCooler = false;
uint32_t confirmedAt = 0;
uint32_t bootId = 0;
float roomTempC = NAN;

// ---------------- Globals ----------------
struct Credentials {
  String wifiSsid, wifiPass;   // network
  String mqttHost;             // e.g. abc123.s1.eu.hivemq.cloud (no "mqtts://", no port)
  String mqttUser, mqttPass;   // EMQX Serverless credential (Access Management tab)
};
Credentials creds;

Preferences prefs;
constexpr const char* NVS_NAMESPACE = "iot-room29";   // max 15 characters

esp_mqtt_client_handle_t mqtt = nullptr;
std::atomic<bool> mqttOnline{false};
std::atomic<uint32_t> reconnects{0};

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/room/telemetry";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/room/status";
String clientId;               // "iot-T29-<chip id>", unique per board

Adafruit_BMP280 bmp(&Wire);
bool bmpOk = false;

uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;      // message counter: gaps in seq = lost messages
uint32_t pubOk = 0, pubFail = 0;

// ============================================================================================
// Part B: credentials in NVS (Preferences)
// ============================================================================================

// Load credentials from NVS into `creds`. Returns true if the required ones are present.
bool loadCredentials() {
  if (!prefs.begin(NVS_NAMESPACE, true)) return false;
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();
  return creds.wifiSsid.length() && creds.mqttHost.length() && creds.mqttUser.length();
}

// Write `creds` to NVS.
void saveCredentials() {
  if (!prefs.begin(NVS_NAMESPACE, false)) {
    Serial.println("Could not open NVS for writing.");
    return;
  }
  prefs.putString("wifi_ssid", creds.wifiSsid);
  prefs.putString("wifi_pass", creds.wifiPass);
  prefs.putString("mqtt_host", creds.mqttHost);
  prefs.putString("mqtt_user", creds.mqttUser);
  prefs.putString("mqtt_pass", creds.mqttPass);
  prefs.end();
}

// Erase every key in our namespace (FORGET command). Given.
void forgetCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  creds = Credentials();
  Serial.println("Credentials erased from NVS.");
}

void printCredentials() {
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));
}

// Ask for every value over Serial and save it. Blocking on purpose (setup / on request). Given.
void runProvisioning() {
  Serial.println();
  Serial.println("=== Provisioning ===");
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");
  Serial.println("Type each value and press Enter.");
  do {
    creds.wifiSsid = iotAsk("Wi-Fi SSID:");
  } while (creds.wifiSsid.length() == 0);
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");
  do {
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (EMQX deployment address):"));
  } while (creds.mqttHost.length() == 0);
  do {
    creds.mqttUser = iotAsk("MQTT username:");
  } while (creds.mqttUser.length() == 0);
  creds.mqttPass = iotAsk("MQTT password:");

  saveCredentials();
  Serial.println("Saved to NVS:");
  printCredentials();
  Serial.println("Tip: type FORGET at startup to erase them (do this before you return the kit).");
}

// ============================================================================================
// Part C: MQTT over TLS
// ============================================================================================

void mqttEvent(void*, esp_event_base_t, int32_t id, void* data) {
  const auto* event = static_cast<esp_mqtt_event_t*>(data);
  if (id == MQTT_EVENT_CONNECTED) {
    const int queued = esp_mqtt_client_enqueue(event->client, TOPIC_STATUS.c_str(),
                                                "online", 0, 1, 1, true);
    mqttOnline.store(true);
    ++reconnects;
    Serial.println(queued >= 0 ? "MQTT: connected, queued online (retained)"
                               : "MQTT: connected, online status queue failed");
  }
  if (id == MQTT_EVENT_DISCONNECTED) {
    mqttOnline.store(false);
    Serial.println("MQTT: disconnected, retrying");
  }
  if (id == MQTT_EVENT_ERROR && event->error_handle) {
    const auto& error = *event->error_handle;
    Serial.printf("MQTT error: type=%d TLS=%d socket=%d broker=%d\n",
                  error.error_type, error.esp_tls_last_esp_err, error.esp_transport_sock_errno,
                  error.connect_return_code);
  }
}

void configureMqtt() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
}

bool startMqtt() {
  esp_mqtt_client_config_t config{};
  config.host = creds.mqttHost.c_str();
  config.port = MQTT_PORT;
  config.transport = MQTT_TRANSPORT_OVER_SSL;
  config.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  config.cert_pem = BROKER_CA;
  config.client_id = clientId.c_str();
  config.username = creds.mqttUser.c_str();
  config.password = creds.mqttPass.c_str();
  config.keepalive = MQTT_KEEPALIVE_S;
  config.lwt_topic = TOPIC_STATUS.c_str();
  config.lwt_msg = "offline";
  config.lwt_qos = 1;
  config.lwt_retain = true;
  mqtt = esp_mqtt_client_init(&config);
  if (!mqtt) return false;
  if (esp_mqtt_client_register_event(mqtt, MQTT_EVENT_ANY, mqttEvent, nullptr) == ESP_OK
      && esp_mqtt_client_start(mqtt) == ESP_OK) return true;
  esp_mqtt_client_destroy(mqtt);
  mqtt = nullptr;
  return false;
}

void maintainWiFi() {
  static uint32_t lastBegin = 0;
  static bool started = false, wasUp = false;
  const bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !wasUp) { Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP()); }
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");
  wasUp = up;
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.print("Wi-Fi: connecting to ");
    Serial.println(creds.wifiSsid);
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  }
}

void maintainMqtt() {
  if (mqtt || WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) return;
  // Once started, the MQTT task owns reconnects and keepalive.
  if (millis() - lastMqttTry < 5000) return;
  lastMqttTry = millis();
  if (!startMqtt()) Serial.println("MQTT: could not start client");
}

const char* recommendation() {
  if (!std::isfinite(roomTempC)) return "sensor_error";
  if (roomTempC <= HOT_C) return "comfortable";
  if (outsideCooler) return "open_window_if_safe";
  return "use_fan";
}

bool publishTelemetry() {
  if (!mqttOnline.load() || !std::isfinite(roomTempC)) return false;
  char buf[192];
  const int length = snprintf(buf, sizeof buf,
      "{\"boot_id\":\"%08lX\",\"seq\":%lu,\"temp_c\":%.2f,\"outside_cooler\":%s,\"advice\":\"%s\",\"uptime_s\":%lu}",
      static_cast<unsigned long>(bootId), static_cast<unsigned long>(++seqNo), roomTempC,
      outsideCooler ? "true" : "false", recommendation(), static_cast<unsigned long>(millis() / 1000));
  if (length < 0 || length >= static_cast<int>(sizeof buf)) return false;
  const bool sent = esp_mqtt_client_publish(mqtt, TOPIC_TELEMETRY.c_str(), buf, length, 0, 0) >= 0;
  if (sent) Serial.printf("PUB %s %s\n", TOPIC_TELEMETRY.c_str(), buf);
  return sent;
}

// ============================================================================================
// Serial console (given)
// ============================================================================================

void printHelp() {
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PROVISION | FORGET");
}

void printStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttOnline.load() ? "connected" : "retrying");
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  reconnects: "); Serial.println(reconnects.load());
  Serial.print("  period: "); Serial.print(PERIOD_MS); Serial.println(" ms");
}

// A clean DISCONNECT tells the broker "I left on purpose", so it does NOT send the Last Will.
// That is why we publish "offline" ourselves before a planned disconnect.
void goOfflineCleanly() {
  if (mqttOnline.load()) {
    esp_mqtt_client_publish(mqtt, TOPIC_STATUS.c_str(), "offline", 0, 0, 1);
    esp_mqtt_client_disconnect(mqtt);
  }
}

void handleCommand(String line) {
  line.trim();
  line.toUpperCase();
  if (line.length() == 0) return;
  if (line == "HELP")   { printHelp(); return; }
  if (line == "STATUS") { printStatus(); return; }
  if (line == "PUB") {
    if (!mqttOnline.load()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning(); Serial.println("Rebooting..."); ESP.restart(); return; }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() {
  iotStartSerial("Group 29: Room Monitor");
  iotInitI2C();
  pinMode(IoTPins::LORA_CS, OUTPUT);
  digitalWrite(IoTPins::LORA_CS, HIGH);
  iotInitSPI();
  iotInitDisplay();
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);
  pinMode(IoTPins::LED_1, OUTPUT);
  bootId = esp_random();

  bmpOk = bmp.begin(IoTPins::BMP280_ADDR);
  Serial.println(bmpOk ? "BMP280 OK at 0x76" : "BMP280 not found (temp/pressure will be null)");

  uint64_t chip = ESP.getEfuseMac();
  char idbuf[32];
  snprintf(idbuf, sizeof idbuf, "room-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  // Startup window: 3 s to type PROVISION or FORGET.
  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");
  iotDisplayLines("Room Monitor", "PROVISION/FORGET?", "(3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") forgetCredentials();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("Room Monitor", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    Serial.println("Credentials loaded from NVS:");
    printCredentials();
  }

  WiFi.mode(WIFI_STA);
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  static uint32_t lastButton = 0;
  static bool wasPressed = false;
  if (iotEvery(40, lastButton)) {
    const bool pressed = digitalRead(IoTPins::BUTTON_1) == LOW;
    if (pressed && !wasPressed) {
      outsideCooler = !outsideCooler;
      confirmedAt = millis();
      Serial.println(outsideCooler ? "Outside is cooler: confirmed" : "Outside cooler confirmation cleared");
    }
    wasPressed = pressed;
  }
  if (outsideCooler && millis() - confirmedAt >= OUTSIDE_CONFIRM_MS) outsideCooler = false;
  maintainWiFi();
  maintainMqtt();

  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) {
    if (mqttOnline.load()) {
      if (publishTelemetry()) pubOk++; else pubFail++;
    }
  }

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) {
    const bool w = (WiFi.status() == WL_CONNECTED);
    roomTempC = bmpOk ? bmp.readTemperature() : NAN;
    const bool valid = std::isfinite(roomTempC);
    digitalWrite(IoTPins::LED_1, valid && roomTempC > HOT_C ? HIGH : LOW);
    const String t = valid ? String(roomTempC, 1) + " C" : String("no BMP280");
    iotDisplayLines(String("Room ") + TEAM_ID,
                    w ? "WiFi " + String((int)WiFi.RSSI()) + " dBm" : String("WiFi: down"),
                    mqttOnline.load() ? String("MQTT: online") : String("MQTT: retrying"),
                    t + " " + recommendation());
  }
}
