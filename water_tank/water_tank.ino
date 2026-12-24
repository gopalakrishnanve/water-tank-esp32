// Water tank level monitor with GitHub OTA updates and rollback.
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <SPI.h>
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <Preferences.h>
#include <Ticker.h>
#include <ArduinoJson.h>
#include <esp_ota_ops.h>
#include "time.h"

// ---- Edit this one line ----
#define GITHUB_REPO "YOUR_USERNAME/water-tank-esp32"
// ----------------------------

#ifndef FW_BUILD
#define FW_BUILD 0   // GitHub Actions sets this; 0 means flashed by USB
#endif

// We accept a new build ourselves, after it has reached GitHub.
extern "C" bool verifyRollbackLater() { return true; }

#define TRIGPIN    27
#define ECHOPIN    26
#define LED 2
#define DATA_PIN  32
#define CS_PIN 13
#define CLK_PIN 33

#define HARDWARE_TYPE MD_MAX72XX::DR0CR1RR0_HW
#define MAX_DEVICES 2

MD_Parola display = MD_Parola(HARDWARE_TYPE, DATA_PIN, CLK_PIN, CS_PIN, MAX_DEVICES);

const long  gmtOffset_sec = 19800;
const int   daylightOffset_sec = 0;
char buffer_d[64];
char buffer[30];
float level;

const char* RELEASE_URL =
    "https://github.com/" GITHUB_REPO "/releases/latest/download/";

// Stored on the board, entered once over Serial Monitor
String wifiSsid, wifiPass, lambdaUrl, statusUrl;

unsigned long lastSensorTime = 0;
unsigned long lastUploadTime = 0;
unsigned long lastCheck      = 0;
unsigned long lastStatus     = 0;

const unsigned long SENSOR_INTERVAL = 2000;
const unsigned long UPLOAD_INTERVAL = 10800000UL;   // 3 hours
const unsigned long CHECK_INTERVAL  = 300000UL;     // 5 minutes
const unsigned long STATUS_INTERVAL = 1800000UL;    // 30 minutes
const float TRIAL_SECONDS = 180;

bool onTrial = false;
Ticker trialTimer;

float duration, distance;
String ts;

// ---------------- Settings and Wi-Fi ----------------
String askSerial(const char* prompt) {
  Serial.println(prompt);
  String value;
  while (value.length() == 0) {
    value = Serial.readStringUntil('\n');
    value.trim();
  }
  return value;
}

void loadSettings() {
  Preferences prefs;
  prefs.begin("cfg", false);

  Serial.println("Send any text within 5 s to change settings");
  unsigned long start = millis();
  while (millis() - start < 5000 && !Serial.available()) delay(50);
  if (Serial.available()) {
    Serial.readStringUntil('\n');
    prefs.clear();
  }

  if (!prefs.isKey("status")) {
    prefs.putString("ssid", askSerial("Enter Wi-Fi name:"));
    prefs.putString("pass", askSerial("Enter Wi-Fi password:"));
    prefs.putString("lambda", askSerial("Enter AWS API URL:"));
    prefs.putString("status", askSerial("Enter ntfy URL (https://ntfy.sh/...):"));
  }

  wifiSsid  = prefs.getString("ssid");
  wifiPass  = prefs.getString("pass");
  lambdaUrl = prefs.getString("lambda");
  statusUrl = prefs.getString("status");
  prefs.end();
}

// Waits up to 30 s, then carries on, so the display works without Wi-Fi.
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  Serial.print("Connecting to WiFi");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 30000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? " connected" : " not yet");
}

// ---------------- OTA and rollback ----------------
int triedBuild() {
  Preferences prefs;
  prefs.begin("ota", false);
  int build = prefs.getInt("tried", -1);
  prefs.end();
  return build;
}

void saveTriedBuild(int build) {
  Preferences prefs;
  prefs.begin("ota", false);
  prefs.putInt("tried", build);
  prefs.end();
}

void confirmFirmware() {
  if (onTrial) {
    esp_ota_mark_app_valid_cancel_rollback();
    trialTimer.detach();
    onTrial = false;
    Serial.println("New firmware confirmed");
  }
  if (triedBuild() == FW_BUILD) saveTriedBuild(-1);
}

int latestBuild() {
  NetworkClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  if (!http.begin(client, String(RELEASE_URL) + "version.txt")) return -1;
  int code = http.GET();
  int build = -1;
  if (code == HTTP_CODE_OK) {
    build = http.getString().toInt();
  } else {
    Serial.println("Version check failed: " + String(code));
  }
  http.end();
  return build;
}

void checkForUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;
  int latest = latestBuild();
  if (latest < 0) return;
  confirmFirmware();

  if (latest <= FW_BUILD || latest == triedBuild()) return;

  Serial.printf("Updating from build %d to %d\n", FW_BUILD, latest);
  NetworkClientSecure client;
  client.useBuiltinCACertBundle();
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(false);

  t_httpUpdate_return result =
      httpUpdate.update(client, String(RELEASE_URL) + "firmware.bin");
  if (result == HTTP_UPDATE_OK) {
    saveTriedBuild(latest);
    Serial.println("Downloaded, rebooting");
    delay(200);
    ESP.restart();
  } else if (result == HTTP_UPDATE_FAILED) {
    Serial.println("Update failed: " + httpUpdate.getLastErrorString());
  }
}

void sendStatus() {
  if (WiFi.status() != WL_CONNECTED) return;
  NetworkClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  if (!http.begin(client, statusUrl)) return;


    
  String msg = "build " + String(FW_BUILD) +
               ", level " + String(level, 1) + " ft" +
              // ", free heap " + String(ESP.getFreeHeap()) +
               ", uptime " + String(millis() / 60000) + " min";
  int failed = triedBuild();
  if (failed >= 0 && failed != FW_BUILD) {
    msg += ", build " + String(failed) + " FAILED and was rolled back";
  }
  int code = http.POST(msg);
  if (code != HTTP_CODE_OK) Serial.println("Status failed: " + String(code));
  http.end();
}

// ---------------- Water level ----------------
void readLevel() {
  digitalWrite(LED, LOW);
  digitalWrite(TRIGPIN, LOW);
  delayMicroseconds(3);
  digitalWrite(TRIGPIN, HIGH);
  delayMicroseconds(20);
  digitalWrite(TRIGPIN, LOW);

  duration = pulseIn(ECHOPIN, HIGH);
  distance = ((duration / 2) * 0.343) * 0.00328;
  Serial.println("distance =" + String(distance));
  level = 12 - distance;
  snprintf(buffer_d, sizeof(buffer_d), "L = %.1f ft", level);
  Serial.println(level);
}

String getFreshPresignedUrl() {
  HTTPClient http;
  http.begin(lambdaUrl);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String response = http.getString();

    StaticJsonDocument<1024> doc;
    DeserializationError error = deserializeJson(doc, response);
    if (!error) {
      String url = doc["url"].as<String>();
      http.end();
      return url;
    } else {
      Serial.println("JSON parse error");
    }
  } else {
    Serial.println("Lambda call failed: " + String(httpCode));
  }

  http.end();
  return "";
}

void uploadToS3(float level) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi lost. Skipping upload.");
    return;
  }

  String freshUrl = getFreshPresignedUrl();
  if (freshUrl == "") {
    Serial.println("Could not get pre-signed URL. Skipping upload.");
    return;
  }

  HTTPClient http;
  http.begin(freshUrl);
  http.addHeader("Content-Type", "application/json");

  String payload = "{\"Level\": " + String(level) + ", \"Timestamp\": \"" + ts + "\" }";
  Serial.println("Sending to S3: " + payload);

  int httpCode = http.PUT(payload);
  Serial.println("HTTP Code: " + String(httpCode));
  Serial.println("Response: " + http.getString());
  http.end();
}

void printLocalTime() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    Serial.println("Failed to obtain time");
    return;
  }
  strftime(buffer, sizeof(buffer), " %d/%m/%Y %H:%M:%S", &timeinfo);
  ts = String(buffer);
  Serial.println(ts);
}

// ---------------- Setup and loop ----------------
void setup() {
  Serial.begin(115200);
  delay(500);

  esp_ota_img_states_t state;
  onTrial = esp_ota_get_state_partition(esp_ota_get_running_partition(),
                                        &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY;
  if (onTrial) {
    Serial.println("New firmware on trial");
    trialTimer.once(TRIAL_SECONDS, []() { esp_restart(); });
  }

  display.begin();
  display.setIntensity(8);
  MD_MAX72XX* mx = display.getGraphicObject();
  mx->transform(MD_MAX72XX::TRC);
  mx->transform(MD_MAX72XX::TFUD);
  display.displayClear();

  pinMode(ECHOPIN, INPUT);
  pinMode(TRIGPIN, OUTPUT);
  pinMode(LED, OUTPUT);

  loadSettings();
  connectWiFi();
  configTime(gmtOffset_sec, daylightOffset_sec, "pool.ntp.org", "time.google.com");

  readLevel();
  checkForUpdate();
  sendStatus();
  lastCheck = lastStatus = millis();
  lastUploadTime = millis() - UPLOAD_INTERVAL;   // first upload right away
}

void loop() {
  unsigned long currentTime = millis();

  if (currentTime - lastSensorTime >= SENSOR_INTERVAL) {
    lastSensorTime = currentTime;
    readLevel();

    // Upload only once the clock has synced, so timestamps are real
    struct tm timeinfo;
    if (currentTime - lastUploadTime >= UPLOAD_INTERVAL &&
        getLocalTime(&timeinfo, 10)) {
      lastUploadTime = currentTime;
      printLocalTime();
      uploadToS3(level);
    }
  }

  if (currentTime - lastCheck >= (onTrial ? 10000UL : CHECK_INTERVAL)) {
    lastCheck = currentTime;
    checkForUpdate();
  }

  if (currentTime - lastStatus >= STATUS_INTERVAL) {
    lastStatus = currentTime;
    sendStatus();
  }

  if (display.displayAnimate()) {
    display.displayText(buffer_d, PA_LEFT, 90, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
  }
}
