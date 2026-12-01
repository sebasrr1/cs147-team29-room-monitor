#include <Arduino.h>  // Loads the Arduino board functions.
#include <cmath>  // Provides the check for a valid number.
#include <WiFi.h>  // Provides WiFi connection functions.
#include <atomic>  // Provides values shared safely between tasks.
#include <mqtt_client.h>  // Provides the ESP MQTT client.
#include <Preferences.h>  // Provides storage that survives reboots.
#include <Wire.h>  // Provides the I2C bus for the sensor.
#include <Adafruit_BMP280.h>  // Provides the BMP280 sensor driver.
#include "iot_common.h"  // Loads shared timing and board helpers.
#include "iot_display.h"  // Loads the OLED display helpers.
#include "iot_provision.h"  // Loads the serial setup prompts.
#include "broker_ca.h"  // Loads the trusted broker certificate.

// Room monitor with MQTT over verified TLS.
// Pipeline:
//   BMP280 + outdoor confirmation button --> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> EMQX Serverless broker
//                                                               |
//                          Node-RED on your laptop  <-----------+  (subscribes to the two room topics)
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
constexpr uint32_t PERIOD_MS = 30000;  // Sends one reading every 30 seconds.
constexpr float HOT_C = 28.0f;  // Sets the alert threshold in Celsius.
constexpr uint32_t OUTSIDE_CONFIRM_MS = 30 * 60 * 1000;  // Keeps the outdoor confirmation for 30 minutes.
bool outsideCooler = false;  // Tracks whether the resident confirmed it was cooler outside.
uint32_t confirmedAt = 0;  // Stores when the button was last pressed.
uint32_t bootId = 0;  // Identifies this run of the board.
float roomTempC = NAN;  // Starts with no valid temperature.

// ---------------- Globals ----------------
struct Credentials {  // Groups the values needed to connect.
  String wifiSsid, wifiPass;  // Local WiFi name and password.
  String mqttHost;            // EMQX hostname without a scheme or port.
  String mqttUser, mqttPass;  // Login used by the ESP32 at the broker.
};
Credentials creds;  // Keeps the current settings in memory.

Preferences prefs;  // Opens and reads the board's flash storage.
constexpr const char* NVS_NAMESPACE = "iot-room29";   // max 15 characters

esp_mqtt_client_handle_t mqtt = nullptr;  // Holds the MQTT client once it starts.
std::atomic<bool> mqttOnline{false};  // Tracks whether MQTT is connected.
std::atomic<uint32_t> reconnects{0};  // Counts successful MQTT connections.

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/room/telemetry";  // Builds the topic for sensor readings.
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/room/status";  // Builds the topic for online and offline status.
String clientId;              // MQTT ID made from the team and chip ID.

Adafruit_BMP280 bmp(&Wire);  // Connects the sensor driver to the I2C bus.
bool bmpOk = false;  // Tracks whether the sensor started successfully.

uint32_t lastMqttTry = 0;  // Stores when MQTT last tried to start.
uint32_t seqNo       = 0;      // Counts attempted readings within this boot.
uint32_t pubOk = 0, pubFail = 0;  // Counts successful and failed publishes.

// ============================================================================================
// Part B: credentials in NVS (Preferences)
// ============================================================================================

// Load credentials from NVS into `creds`. Returns true if the required ones are present.
bool loadCredentials() {  // Reads saved settings.
  if (!prefs.begin(NVS_NAMESPACE, true)) return false;  // Opens storage in read only mode.
  creds.wifiSsid = prefs.getString("wifi_ssid", "");  // Reads the WiFi name.
  creds.wifiPass = prefs.getString("wifi_pass", "");  // Reads the WiFi password.
  creds.mqttHost = prefs.getString("mqtt_host", "");  // Reads the broker host.
  creds.mqttUser = prefs.getString("mqtt_user", "");  // Reads the device username.
  creds.mqttPass = prefs.getString("mqtt_pass", "");  // Reads the device password.
  prefs.end();  // Closes storage after reading.
  return creds.wifiSsid.length() && creds.mqttHost.length() && creds.mqttUser.length();  // Checks that the required fields are filled.
}

// Write `creds` to NVS.
void saveCredentials() {  // Saves the settings for later boots.
  if (!prefs.begin(NVS_NAMESPACE, false)) {  // Opens storage for writing.
    Serial.println("Could not open NVS for writing.");  // Reports why the save stopped.
    return;  // Leaves the function if storage could not open.
  }
  prefs.putString("wifi_ssid", creds.wifiSsid);  // Saves the WiFi name.
  prefs.putString("wifi_pass", creds.wifiPass);  // Saves the WiFi password.
  prefs.putString("mqtt_host", creds.mqttHost);  // Saves the broker host.
  prefs.putString("mqtt_user", creds.mqttUser);  // Saves the device username.
  prefs.putString("mqtt_pass", creds.mqttPass);  // Saves the device password.
  prefs.end();  // Closes storage after writing.
}

// Erase every key in our namespace (FORGET command). Given.
void forgetCredentials() {  // Clears settings when requested.
  prefs.begin(NVS_NAMESPACE, false);  // Opens this project's storage.
  prefs.clear();  // Deletes all settings in this storage group.
  prefs.end();  // Closes the storage.
  creds = Credentials();  // Clears the settings in memory too.
  Serial.println("Credentials erased from NVS.");  // Confirms the stored settings were cleared.
}

void printCredentials() {  // Shows settings with passwords hidden.
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);  // Prints the WiFi name.
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));  // Masks the WiFi password.
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);  // Prints the broker host.
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);  // Prints the device username.
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));  // Masks the MQTT password.
}

// Ask for every value over Serial and save it. Blocking on purpose (setup / on request). Given.
void runProvisioning() {  // Asks for the settings over USB Serial.
  Serial.println();  // Adds a blank line before the prompts.
  Serial.println("=== Provisioning ===");  // Prints the setup heading.
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");  // Explains where the setup values go.
  Serial.println("Type each value and press Enter.");  // Explains how to submit each value.
  do {  // Repeats the WiFi name prompt if needed.
    creds.wifiSsid = iotAsk("Wi-Fi SSID:");  // Asks for the network name.
  } while (creds.wifiSsid.length() == 0);  // Requires a nonempty network name.
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");  // Asks for the WiFi password.
  do {  // Repeats the broker prompt if needed.
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (EMQX deployment address):"));  // Reads and cleans up the broker host.
  } while (creds.mqttHost.length() == 0);  // Requires a nonempty host.
  do {  // Repeats the username prompt if needed.
    creds.mqttUser = iotAsk("MQTT username:");  // Asks for the device username.
  } while (creds.mqttUser.length() == 0);  // Requires a nonempty username.
  creds.mqttPass = iotAsk("MQTT password:");  // Asks for the device password.

  saveCredentials();  // Saves the entered settings.
  Serial.println("Saved to NVS:");  // Introduces the saved settings summary.
  printCredentials();  // Shows the summary with passwords masked.
  Serial.println("Tip: type FORGET at startup to erase them (do this before you return the kit).");  // Reminds the user how to clear settings.
}

// ============================================================================================
// Part C: MQTT over TLS
// ============================================================================================

void mqttEvent(void*, esp_event_base_t, int32_t id, void* data) {  // Handles messages from the MQTT client task.
  const auto* event = static_cast<esp_mqtt_event_t*>(data);  // Reads the event details.
  if (id == MQTT_EVENT_CONNECTED) {  // Runs when the client connects or reconnects.
    const int queued = esp_mqtt_client_enqueue(event->client, TOPIC_STATUS.c_str(),  // Queues the online status.
                                                "online", 0, 1, 1, true);  // Uses QoS 1 and tells the broker to retain it.
    mqttOnline.store(true);  // Marks MQTT as online.
    ++reconnects;  // Adds one to the connection counter.
    Serial.println(queued >= 0 ? "MQTT: connected, queued online (retained)"  // Reports whether the status was queued.
                               : "MQTT: connected, online status queue failed");  // Reports a failed enqueue.
  }
  if (id == MQTT_EVENT_DISCONNECTED) {  // Runs when the client disconnects.
    mqttOnline.store(false);  // Marks MQTT as offline.
    Serial.println("MQTT: disconnected, retrying");  // Prints the disconnect status.
  }
  if (id == MQTT_EVENT_ERROR && event->error_handle) {  // Checks whether MQTT supplied error details.
    const auto& error = *event->error_handle;  // Reads the error details.
    Serial.printf("MQTT error: type=%d TLS=%d socket=%d broker=%d\n",  // Starts the error report.
                  error.error_type, error.esp_tls_last_esp_err, error.esp_transport_sock_errno,  // Includes the MQTT, TLS and socket error codes.
                  error.connect_return_code);  // Includes the broker response code.
  }
}

void configureMqtt() {  // Starts time setup for TLS.
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");  // Gets UTC time so certificates can be checked.
}

bool startMqtt() {  // Starts the MQTT client.
  esp_mqtt_client_config_t config{};  // Starts with an empty client configuration.
  config.host = creds.mqttHost.c_str();  // Sets the broker hostname.
  config.port = MQTT_PORT;  // Sets the secure MQTT port.
  config.transport = MQTT_TRANSPORT_OVER_SSL;  // Enables TLS.
  config.protocol_ver = MQTT_PROTOCOL_V_3_1_1;  // Uses MQTT version 3.1.1.
  config.cert_pem = BROKER_CA;  // Sets the certificate used to trust the broker.
  config.client_id = clientId.c_str();  // Sets the ID for this board.
  config.username = creds.mqttUser.c_str();  // Uses the device username.
  config.password = creds.mqttPass.c_str();  // Uses the device password.
  config.keepalive = MQTT_KEEPALIVE_S;  // Sets the keepalive interval.
  config.lwt_topic = TOPIC_STATUS.c_str();  // Puts the Last Will on the status topic.
  config.lwt_msg = "offline";  // Sets the status the broker sends after a lost connection.
  config.lwt_qos = 1;  // Requests delivery at least once for the Last Will.
  config.lwt_retain = true;  // Retains the last offline status for new subscribers.
  mqtt = esp_mqtt_client_init(&config);  // Creates the MQTT client with these settings.
  if (!mqtt) return false;  // Stops if the client could not be created.
  if (esp_mqtt_client_register_event(mqtt, MQTT_EVENT_ANY, mqttEvent, nullptr) == ESP_OK  // Registers the MQTT event handler.
      && esp_mqtt_client_start(mqtt) == ESP_OK) return true;  // Returns success if the client also starts.
  esp_mqtt_client_destroy(mqtt);  // Frees the client after startup fails.
  mqtt = nullptr;  // Clears the client handle so it can retry.
  return false;  // Reports that startup failed.
}

void maintainWiFi() {  // Checks WiFi and retries when it drops.
  static uint32_t lastBegin = 0;  // Remembers when WiFi last tried to connect.
  static bool started = false, wasUp = false;  // Remembers whether WiFi has tried and whether it was up.
  const bool up = (WiFi.status() == WL_CONNECTED);  // Checks the current WiFi status.
  if (up && !wasUp) { Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP()); }  // Logs a new connection and its IP address.
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");  // Logs when the connection drops.
  wasUp = up;  // Saves the current state for the next check.
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {  // Tries immediately at first and later on a timer.
    started = true;  // Marks that at least one attempt has happened.
    lastBegin = millis();  // Saves the time of this attempt.
    Serial.print("Wi-Fi: connecting to ");  // Starts the connection message.
    Serial.println(creds.wifiSsid);  // Names the network being used.
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());  // Starts WiFi using the saved values.
  }
}

void maintainMqtt() {  // Checks whether MQTT can start.
  if (mqtt || WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) return;  // Waits for WiFi and a usable clock unless MQTT already exists.
  // Once started, the MQTT task owns reconnects and keepalive.
  if (millis() - lastMqttTry < 5000) return;  // Waits at least five seconds between startup attempts.
  lastMqttTry = millis();  // Saves the time of this attempt.
  if (!startMqtt()) Serial.println("MQTT: could not start client");  // Logs a startup failure so the loop can retry.
}

const char* recommendation() {  // Chooses advice from the temperature and button state.
  if (!std::isfinite(roomTempC)) return "sensor_error";  // Reports an error without a valid reading.
  if (roomTempC <= HOT_C) return "comfortable";  // Calls the room comfortable at or below the threshold.
  if (outsideCooler) return "open_window_if_safe";  // Suggests a window after outdoor confirmation.
  return "use_fan";  // Suggests a fan otherwise.
}

bool publishTelemetry() {  // Sends the latest reading to the broker.
  if (!mqttOnline.load() || !std::isfinite(roomTempC)) return false;  // Skips sending while offline or without a valid temperature.
  char buf[192];  // Makes space for the JSON message.
  const int length = snprintf(buf, sizeof buf,  // Formats the message and counts its characters.
      "{\"boot_id\":\"%08lX\",\"seq\":%lu,\"temp_c\":%.2f,\"outside_cooler\":%s,\"advice\":\"%s\",\"uptime_s\":%lu}",  // Lists the fields included in each reading.
      static_cast<unsigned long>(bootId), static_cast<unsigned long>(++seqNo), roomTempC,  // Adds the boot ID, next sequence number and temperature.
      outsideCooler ? "true" : "false", recommendation(), static_cast<unsigned long>(millis() / 1000));  // Adds the button state, advice and uptime in seconds.
  if (length < 0 || length >= static_cast<int>(sizeof buf)) return false;  // Stops if the message would not fit.
  const bool sent = esp_mqtt_client_publish(mqtt, TOPIC_TELEMETRY.c_str(), buf, length, 0, 0) >= 0;  // Publishes with QoS 0 and no retain.
  if (sent) Serial.printf("PUB %s %s\n", TOPIC_TELEMETRY.c_str(), buf);  // Prints messages accepted by the local client.
  return sent;  // Returns whether the client accepted the message.
}

// ============================================================================================
// Serial console (given)
// ============================================================================================

void printHelp() {  // Shows commands the user can type.
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PROVISION | FORGET");  // Prints the command list.
}

void printStatus() {  // Shows the current connection and counters.
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);  // Prints the team and client ID.
  printCredentials();  // Shows settings with passwords hidden.
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");  // Prints the WiFi state.
  Serial.print("  MQTT : "); Serial.println(mqttOnline.load() ? "connected" : "retrying");  // Prints the MQTT state.
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);  // Prints both publish counters.
  Serial.print("  reconnects: "); Serial.println(reconnects.load());  // Prints the successful connection count.
  Serial.print("  period: "); Serial.print(PERIOD_MS); Serial.println(" ms");  // Prints the interval between readings.
}

// A clean DISCONNECT tells the broker "I left on purpose", so it does NOT send the Last Will.
// That is why we publish "offline" ourselves before a planned disconnect.
void goOfflineCleanly() {  // Handles a planned disconnect.
  if (mqttOnline.load()) {  // Checks that MQTT is connected first.
    esp_mqtt_client_publish(mqtt, TOPIC_STATUS.c_str(), "offline", 0, 0, 1);  // Sets the retained status to offline.
    esp_mqtt_client_disconnect(mqtt);  // Disconnects from the broker.
  }
}

void handleCommand(String line) {  // Runs the selected serial command.
  line.trim();  // Removes spaces around the command.
  line.toUpperCase();  // Lets the user type commands in any case.
  if (line.length() == 0) return;  // Ignores a blank command.
  if (line == "HELP")   { printHelp(); return; }  // Shows help and stops here.
  if (line == "STATUS") { printStatus(); return; }  // Shows status and stops here.
  if (line == "PUB") {  // Handles a request to send one reading now.
    if (!mqttOnline.load()) { Serial.println("ERR not connected to the broker"); return; }  // Explains why a reading cannot be sent while offline.
    if (publishTelemetry()) pubOk++; else pubFail++;  // Adds one to the matching publish counter.
    return;  // Ends this command.
  }
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }  // Clears saved settings and restarts the board.
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning(); Serial.println("Rebooting..."); ESP.restart(); return; }  // Enters new settings and restarts the board.
  Serial.println("ERR unknown command. Type HELP");  // Prints a hint if the command is unknown.
}

void pollConsole() {  // Reads whatever is waiting in Serial.
  static String buf;  // Keeps an unfinished command between passes.
  while (Serial.available()) {  // Loops over the characters already available.
    char c = (char)Serial.read();  // Reads one character.
    if (c == '\r') continue;  // Skips carriage returns.
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }  // Runs a complete line and clears the buffer.
    if (buf.length() < 60) buf += c;  // Limits the command length to 60 characters.
  }
}

// ============================================================================================

void setup() {  // Runs once when the board starts.
  iotStartSerial("Group 29: Room Monitor");  // Starts the serial console.
  iotInitI2C();  // Starts the sensor's I2C bus.
  pinMode(IoTPins::LORA_CS, OUTPUT);  // Sets the LoRa chip select pin as an output.
  digitalWrite(IoTPins::LORA_CS, HIGH);  // Leaves LoRa deselected on the shared SPI bus.
  iotInitSPI();  // Starts the shared SPI bus.
  iotInitDisplay();  // Starts the OLED.
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);  // Sets the button to read LOW when pressed.
  pinMode(IoTPins::LED_1, OUTPUT);  // Sets the red LED pin as an output.
  bootId = esp_random();  // Generates a new ID for this boot.

  bmpOk = bmp.begin(IoTPins::BMP280_ADDR);  // Looks for the BMP280 at its configured address.
  Serial.println(bmpOk ? "BMP280 OK at 0x76" : "BMP280 not found (temp/pressure will be null)");  // Reports whether the sensor was found.

  uint64_t chip = ESP.getEfuseMac();  // Reads the board's unique chip value.
  char idbuf[32];  // Makes space for the MQTT client ID.
  snprintf(idbuf, sizeof idbuf, "room-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));  // Builds the ID from the team and part of the chip value.
  clientId = idbuf;  // Saves the ID for MQTT setup.

  // Startup window: 3 s to type PROVISION or FORGET.
  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");  // Prints the available startup commands.
  iotDisplayLines("Room Monitor", "PROVISION/FORGET?", "(3 s, Serial)");  // Shows the startup prompt on the OLED.
  String cmd = iotReadLine(3000);  // Waits up to three seconds for a serial command.
  cmd.toUpperCase();  // Normalizes the command before checking it.
  if (cmd == "FORGET") forgetCredentials();  // Clears stored settings when requested.

  bool haveCreds = loadCredentials();  // Tries to load values from flash.
  if (cmd == "PROVISION" || !haveCreds) {  // Starts setup when requested or when values are missing.
    if (!haveCreds) Serial.println("No credentials in NVS yet.");  // Explains why first time setup is needed.
    iotDisplayLines("Room Monitor", "Provisioning:", "use Serial Monitor");  // Tells the user to use the Serial Monitor.
    runProvisioning();  // Prompts for settings and saves them.
  } else {  // Uses the existing settings if setup is skipped.
    Serial.println("Credentials loaded from NVS:");  // Confirms that saved settings were loaded.
    printCredentials();  // Shows the settings with passwords masked.
  }

  WiFi.mode(WIFI_STA);  // Sets WiFi to join an existing network.
  configureMqtt();  // Starts clock synchronization for TLS.
  printHelp();  // Shows the commands available after startup.
}

void loop() {  // Runs these checks repeatedly.
  pollConsole();  // Reads any serial commands.
  static uint32_t lastButton = 0;  // Remembers when the button was last checked.
  static bool wasPressed = false;  // Remembers the previous button state.
  if (iotEvery(40, lastButton)) {  // Checks the button every 40 milliseconds.
    const bool pressed = digitalRead(IoTPins::BUTTON_1) == LOW;  // Reads LOW as pressed.
    if (pressed && !wasPressed) {  // Acts only on a new press.
      outsideCooler = !outsideCooler;  // Toggles the outdoor confirmation.
      confirmedAt = millis();  // Saves when the button was pressed.
      Serial.println(outsideCooler ? "Outside is cooler: confirmed" : "Outside cooler confirmation cleared");  // Prints whether the confirmation is set or cleared.
    }
    wasPressed = pressed;  // Saves this button reading for the next check.
  }
  if (outsideCooler && millis() - confirmedAt >= OUTSIDE_CONFIRM_MS) outsideCooler = false;  // Clears the confirmation when it expires.
  maintainWiFi();  // Keeps WiFi connected.
  maintainMqtt();  // Starts MQTT when WiFi and the clock are ready.

  static uint32_t lastPub = 0;  // Remembers the last publish timer check.
  if (iotEvery(PERIOD_MS, lastPub)) {  // Runs the publish block on the 30 second schedule.
    if (mqttOnline.load()) {  // Publishes only when MQTT is connected.
      if (publishTelemetry()) pubOk++; else pubFail++;  // Adds one to the successful or failed publish counter.
    }
  }

  static uint32_t lastDraw = 0;  // Remembers when the local display was last updated.
  if (iotEvery(1000, lastDraw)) {  // Refreshes the local reading and alert once a second.
    const bool w = (WiFi.status() == WL_CONNECTED);  // Checks whether to show the WiFi signal.
    roomTempC = bmpOk ? bmp.readTemperature() : NAN;  // Reads Celsius or marks the reading as unavailable.
    const bool valid = std::isfinite(roomTempC);  // Checks whether the reading is usable.
    digitalWrite(IoTPins::LED_1, valid && roomTempC > HOT_C ? HIGH : LOW);  // Lights the red LED only above the threshold.
    const String t = valid ? String(roomTempC, 1) + " C" : String("no BMP280");  // Formats the temperature or sensor error for the OLED.
    iotDisplayLines(String("Room ") + TEAM_ID,  // Prints the room and team on the first line.
                    w ? "WiFi " + String((int)WiFi.RSSI()) + " dBm" : String("WiFi: down"),  // Shows signal strength or WiFi down on the second line.
                    mqttOnline.load() ? String("MQTT: online") : String("MQTT: retrying"),  // Shows the MQTT state on the third line.
                    t + " " + recommendation());  // Shows the reading and advice on the last line.
  }
}
