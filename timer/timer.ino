#define D5 (14)
#define D6 (12)
#define D7 (13)

#define PUMP_PIN D7

#include <Adafruit_SSD1306.h>
#include <Adafruit_GFX.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <EEPROM.h>
#include <LittleFS.h>
#include <Wire.h>
#include <Timer.h>
#include <SoftwareSerial.h>

// ==========================================
// WIFI, MDNS & WEATHER CONFIGURATION
// ==========================================
const char* ssid     = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
const char* mdnsName = "marax";

// Open-Meteo HTTPS API with is_day flag (San Antonio, TX - No API key needed)
const char* WEATHER_URL = "https://api.open-meteo.com/v1/forecast?latitude=29.4241&longitude=-98.4936&current=temperature_2m,weather_code,is_day&temperature_unit=fahrenheit";

Adafruit_SSD1306 display(128, 64, &Wire, -1);
SoftwareSerial mySerial(D5, D6);
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;
Timer t;

// ==========================================
// EEPROM NTFY NOTIFICATION CONFIG
// ==========================================
struct NotifyConfig {
  uint32_t magic;
  char topic[48];
  int readyTempC;
  char title[48];
  char message[96];
};

NotifyConfig notifyCfg;
const uint32_t CONFIG_MAGIC = 0x4D415241; // "MARA"

void loadNotifyConfig() {
  EEPROM.begin(512);
  EEPROM.get(0, notifyCfg);
  if (notifyCfg.magic != CONFIG_MAGIC) {
    notifyCfg.magic = CONFIG_MAGIC;
    strncpy(notifyCfg.topic, "DuoRube", sizeof(notifyCfg.topic) - 1);
    notifyCfg.topic[sizeof(notifyCfg.topic) - 1] = '\0';
    notifyCfg.readyTempC = 94;
    strncpy(notifyCfg.title, "Coffee ready", sizeof(notifyCfg.title) - 1);
    notifyCfg.title[sizeof(notifyCfg.title) - 1] = '\0';
    strncpy(notifyCfg.message, "Warmed up", sizeof(notifyCfg.message) - 1);
    notifyCfg.message[sizeof(notifyCfg.message) - 1] = '\0';
    EEPROM.put(0, notifyCfg);
    EEPROM.commit();
  }
}

void saveNotifyConfig() {
  notifyCfg.magic = CONFIG_MAGIC;
  EEPROM.put(0, notifyCfg);
  EEPROM.commit();
}

// ==========================================
// PERSISTENT SHOT HISTORY (LittleFS)
// ==========================================
struct ShotRecord {
  int duration;
  int hxTemp;
  int steamTemp;
  unsigned long elapsedSec; // Total seconds elapsed since shot was pulled
};

const int MAX_SHOTS = 10;
const int MIN_SHOT_SECONDS = 15; // Ignore brew head flushes under 15s
ShotRecord shotHistory[MAX_SHOTS];
int shotHistoryCount = 0;
unsigned long lastShotAgeTickMillis = 0;
bool fsReady = false;

void saveShotsToFS() {
  if (!fsReady) return;
  File f = LittleFS.open("/shots.dat", "w");
  if (f) {
    f.write((uint8_t*)&shotHistoryCount, sizeof(shotHistoryCount));
    f.write((uint8_t*)shotHistory, sizeof(shotHistory));
    f.close();
  }
}

void loadShotsFromFS() {
  if (!LittleFS.begin()) {
    fsReady = false;
    return;
  }
  fsReady = true;
  if (LittleFS.exists("/shots.dat")) {
    File f = LittleFS.open("/shots.dat", "r");
    if (f) {
      int count = 0;
      if (f.read((uint8_t*)&count, sizeof(count)) == sizeof(count)) {
        if (count >= 0 && count <= MAX_SHOTS) {
          f.read((uint8_t*)shotHistory, sizeof(shotHistory));
          shotHistoryCount = count;
        }
      }
      f.close();
    }
  }
}

void tickShotAges() {
  unsigned long now = millis();
  if (now - lastShotAgeTickMillis >= 1000UL) {
    unsigned long deltaSec = (now - lastShotAgeTickMillis) / 1000UL;
    lastShotAgeTickMillis += deltaSec * 1000UL;
    for (int i = 0; i < shotHistoryCount; i++) {
      shotHistory[i].elapsedSec += deltaSec;
    }
  }
}

void recordShot(int durationSec, int hxC, int steamC) {
  if (durationSec < MIN_SHOT_SECONDS) return; // Ignore brew head flushes < 15s
  tickShotAges();
  for (int i = MAX_SHOTS - 1; i > 0; i--) {
    shotHistory[i] = shotHistory[i - 1];
  }
  shotHistory[0].duration = durationSec;
  shotHistory[0].hxTemp = hxC;
  shotHistory[0].steamTemp = steamC;
  shotHistory[0].elapsedSec = 0;
  if (shotHistoryCount < MAX_SHOTS) {
    shotHistoryCount++;
  }
  saveShotsToFS();
}

// ==========================================
// BACKGROUND TEMPERATURE HISTORY BUFFER
// ==========================================
struct TempPoint {
  uint8_t hx;
  uint8_t steam;
};

const int MAX_TEMP_POINTS = 120; // 120 points @ 15s interval = 30 mins of continuous history
TempPoint tempHistory[MAX_TEMP_POINTS];
int tempHistoryCount = 0;
unsigned long lastTempSampleMillis = 0;
const unsigned long TEMP_SAMPLE_INTERVAL_MS = 15UL * 1000UL;

void recordTempSample(int hxC, int steamC) {
  if (hxC <= 0 && steamC <= 0) return;
  uint8_t h = (uint8_t)constrain(hxC, 0, 255);
  uint8_t s = (uint8_t)constrain(steamC, 0, 255);
  if (tempHistoryCount < MAX_TEMP_POINTS) {
    tempHistory[tempHistoryCount].hx = h;
    tempHistory[tempHistoryCount].steam = s;
    tempHistoryCount++;
  } else {
    for (int i = 0; i < MAX_TEMP_POINTS - 1; i++) {
      tempHistory[i] = tempHistory[i + 1];
    }
    tempHistory[MAX_TEMP_POINTS - 1].hx = h;
    tempHistory[MAX_TEMP_POINTS - 1].steam = s;
  }
}

// ==========================================
// HARDWARE, SERIAL & ESCALATED ALERT STATE
// ==========================================
bool reedOpenSensor = true;
bool displayOn = true;
bool machineOnline = false;

int timerCount = 0;
int prevTimerCount = 0;
bool timerStarted = false;
unsigned long timerStartMillis = 0;
unsigned long timerStopMillis = 0;
unsigned long timerDisplayOffMillis = 0;
unsigned long serialUpdateMillis = 0;
unsigned long lastSerialReceivedMillis = 0;
unsigned long machineOnlineMillis = 0;
int pumpInValue = 0;

// Cached Complete Telemetry Values
int currentHxTemp = 0;
int currentSteamTemp = 0;
int currentTargetSteamTemp = 0;
bool currentHeating = false;
bool currentBoost = false;
char currentMode = '-';
String lastValidFrame = "";

const byte numChars = 32;
char receivedChars[numChars];
static byte ndx = 0;
char endMarker = '\n';
char rc;

// Debounced Ready Alert State (Prevents duplicate or false re-triggers)
bool readyAlertSent = false;
int readyConfirmFrames = 0;
int coldConfirmFrames = 0;
unsigned long lastReadyAlertMillis = 0;
const unsigned long READY_ALERT_COOLDOWN_MS = 15UL * 60UL * 1000UL; // 15 min minimum between ready alerts

// Escalated Out-of-Water State (3 stages: 0m, +3m, +6m)
bool lowWaterDetected = false;
int lowWaterAlertStage = 0;
unsigned long lastLowWaterAlertMillis = 0;
const unsigned long LOW_WATER_ESCALATION_MS = 3UL * 60UL * 1000UL; // 3 minutes

// Bouncing Screensaver State (Alternates Large Cup & Large Weather)
int saverX = 20;
int saverY = 8;
int saverVX = 2;
int saverVY = 1;
unsigned long saverSwitchMillis = 0;
bool showWeatherSaver = false;

// Weather State
int weatherTempF = 0;
int weatherCode = -1;
int weatherIsDay = 1; // 1 = Day, 0 = Night
unsigned long lastWeatherFetchMillis = 0;
const unsigned long WEATHER_INTERVAL = 15UL * 60UL * 1000UL; // 15 minutes
const unsigned long WEATHER_RETRY_INTERVAL = 30UL * 1000UL;  // 30 seconds if not yet loaded

// ==========================================
// 48x48 LARGE ESPRESSO CUP BITMAP (288 bytes)
// ==========================================
const unsigned char PROGMEM icon_cup_48x48[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x10, 0x08, 0x00, 0x00,
  0x00, 0x00, 0x30, 0x18, 0x00, 0x00,
  0x00, 0x00, 0x60, 0x30, 0x00, 0x00,
  0x00, 0x00, 0x60, 0x30, 0x00, 0x00,
  0x00, 0x00, 0x30, 0x18, 0x00, 0x00,
  0x00, 0x00, 0x18, 0x0C, 0x00, 0x00,
  0x00, 0x00, 0x18, 0x0C, 0x00, 0x00,
  0x00, 0x00, 0x30, 0x18, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x0F, 0xFF, 0xFF, 0xF0, 0x00,
  0x00, 0x1F, 0xFF, 0xFF, 0xF8, 0x00,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x00,
  0x00, 0x3F, 0xFF, 0xFF, 0xFF, 0xC0,
  0x00, 0x3F, 0xFF, 0xFF, 0xFF, 0xF0,
  0x00, 0x3F, 0xFF, 0xFF, 0xFF, 0xF8,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x38,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x1C,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x1C,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x1C,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x1C,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x1C,
  0x00, 0x3F, 0xFF, 0xFF, 0xFC, 0x38,
  0x00, 0x1F, 0xFF, 0xFF, 0xFF, 0xF8,
  0x00, 0x1F, 0xFF, 0xFF, 0xFF, 0xF0,
  0x00, 0x1F, 0xFF, 0xFF, 0xFF, 0xC0,
  0x00, 0x0F, 0xFF, 0xFF, 0xF0, 0x00,
  0x00, 0x0F, 0xFF, 0xFF, 0xF0, 0x00,
  0x00, 0x07, 0xFF, 0xFF, 0xE0, 0x00,
  0x00, 0x03, 0xFF, 0xFF, 0xC0, 0x00,
  0x00, 0x01, 0xFF, 0xFF, 0x80, 0x00,
  0x00, 0x00, 0x7F, 0xFE, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
  0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x80,
  0x00, 0x7F, 0xFF, 0xFF, 0xFE, 0x00,
  0x00, 0x1F, 0xFF, 0xFF, 0xF8, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

// ==========================================
// 32x32 LARGE WEATHER BITMAPS (128 bytes each)
// ==========================================
const unsigned char PROGMEM icon_sun_32x32[] = {
  0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00,
  0x00, 0x01, 0x80, 0x00, 0x01, 0x01, 0x80, 0x80,
  0x03, 0x80, 0x01, 0xC0, 0x01, 0xC0, 0x03, 0x80,
  0x00, 0x87, 0xE1, 0x00, 0x00, 0x1F, 0xF8, 0x00,
  0x00, 0x3F, 0xFC, 0x00, 0x00, 0x7F, 0xFE, 0x00,
  0x00, 0xFF, 0xFF, 0x00, 0x08, 0xFF, 0xFF, 0x10,
  0x1C, 0xFF, 0xFF, 0x38, 0x01, 0xFF, 0xFF, 0x80,
  0x01, 0xFF, 0xFF, 0x80, 0xFF, 0xFF, 0xFF, 0xFF,
  0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0xFF, 0xFF, 0x80,
  0x01, 0xFF, 0xFF, 0x80, 0x1C, 0xFF, 0xFF, 0x38,
  0x08, 0xFF, 0xFF, 0x10, 0x00, 0xFF, 0xFF, 0x00,
  0x00, 0x7F, 0xFE, 0x00, 0x00, 0x3F, 0xFC, 0x00,
  0x00, 0x1F, 0xF8, 0x00, 0x00, 0x87, 0xE1, 0x00,
  0x01, 0xC0, 0x03, 0x80, 0x03, 0x80, 0x01, 0xC0,
  0x01, 0x01, 0x80, 0x80, 0x00, 0x01, 0x80, 0x00,
  0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00
};

const unsigned char PROGMEM icon_moon_32x32[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x07, 0xC0, 0x00, 0x00, 0x3F, 0x80, 0x00,
  0x00, 0xFF, 0x00, 0x00, 0x01, 0xFE, 0x00, 0x00,
  0x03, 0xFC, 0x00, 0x00, 0x07, 0xF8, 0x00, 0x00,
  0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xE0, 0x00, 0x00,
  0x1F, 0xE0, 0x00, 0x00, 0x1F, 0xC0, 0x00, 0x00,
  0x3F, 0xC0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00,
  0x3F, 0xC0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00,
  0x3F, 0xC0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00,
  0x3F, 0xE0, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x30,
  0x1F, 0xF0, 0x00, 0x78, 0x0F, 0xF8, 0x01, 0xF8,
  0x0F, 0xFE, 0x07, 0xF0, 0x07, 0xFF, 0xFF, 0xF0,
  0x03, 0xFF, 0xFF, 0xE0, 0x01, 0xFF, 0xFF, 0xC0,
  0x00, 0xFF, 0xFF, 0x00, 0x00, 0x3F, 0xFC, 0x00,
  0x00, 0x0F, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

const unsigned char PROGMEM icon_cloud_32x32[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x07, 0xE0, 0x00, 0x00, 0x1F, 0xF8, 0x00,
  0x00, 0x3F, 0xFC, 0x00, 0x00, 0x7F, 0xFE, 0x00,
  0x00, 0xFF, 0xFF, 0x00, 0x03, 0xFF, 0xFF, 0x80,
  0x07, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xF0,
  0x1F, 0xFF, 0xFF, 0xF8, 0x3F, 0xFF, 0xFF, 0xFC,
  0x7F, 0xFF, 0xFF, 0xFE, 0x7F, 0xFF, 0xFF, 0xFE,
  0x7F, 0xFF, 0xFF, 0xFE, 0x3F, 0xFF, 0xFF, 0xFC,
  0x1F, 0xFF, 0xFF, 0xF8, 0x0F, 0xFF, 0xFF, 0xF0,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

const unsigned char PROGMEM icon_rain_32x32[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x07, 0xE0, 0x00, 0x00, 0x1F, 0xF8, 0x00,
  0x00, 0x3F, 0xFC, 0x00, 0x00, 0x7F, 0xFE, 0x00,
  0x00, 0xFF, 0xFF, 0x00, 0x03, 0xFF, 0xFF, 0x80,
  0x07, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xF0,
  0x1F, 0xFF, 0xFF, 0xF8, 0x3F, 0xFF, 0xFF, 0xFC,
  0x7F, 0xFF, 0xFF, 0xFE, 0x7F, 0xFF, 0xFF, 0xFE,
  0x3F, 0xFF, 0xFF, 0xFC, 0x1F, 0xFF, 0xFF, 0xF8,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x04, 0x21, 0x08, 0x40, 0x08, 0x42, 0x10, 0x80,
  0x10, 0x84, 0x21, 0x00, 0x21, 0x08, 0x42, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x04, 0x21, 0x08, 0x40,
  0x08, 0x42, 0x10, 0x80, 0x10, 0x84, 0x21, 0x00,
  0x21, 0x08, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

const unsigned char PROGMEM icon_storm_32x32[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0xE0, 0x00,
  0x00, 0x1F, 0xF8, 0x00, 0x00, 0x3F, 0xFC, 0x00,
  0x00, 0x7F, 0xFE, 0x00, 0x00, 0xFF, 0xFF, 0x00,
  0x03, 0xFF, 0xFF, 0x80, 0x07, 0xFF, 0xFF, 0xE0,
  0x0F, 0xFF, 0xFF, 0xF0, 0x1F, 0xFF, 0xFF, 0xF8,
  0x3F, 0xFF, 0xFF, 0xFC, 0x7F, 0xFF, 0xFF, 0xFE,
  0x3F, 0xFF, 0xFF, 0xFC, 0x1F, 0xFF, 0xFF, 0xF8,
  0x00, 0x03, 0xC0, 0x00, 0x00, 0x07, 0x80, 0x00,
  0x00, 0x0F, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00,
  0x00, 0x3F, 0xF0, 0x00, 0x00, 0x03, 0xC0, 0x00,
  0x00, 0x07, 0x80, 0x00, 0x00, 0x0F, 0x00, 0x00,
  0x00, 0x1E, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00,
  0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

// ==========================================
// 16x16 COMPACT WEATHER BITMAPS (Active Mode)
// ==========================================
const unsigned char PROGMEM icon_sun_16x16[] = {
  0x01, 0x80, 0x01, 0x80, 0x21, 0x84, 0x10, 0x08,
  0x03, 0xC0, 0x07, 0xE0, 0x0F, 0xF0, 0xCF, 0xF3,
  0xCF, 0xF3, 0x0F, 0xF0, 0x07, 0xE0, 0x03, 0xC0,
  0x10, 0x08, 0x21, 0x84, 0x01, 0x80, 0x01, 0x80
};

const unsigned char PROGMEM icon_moon_16x16[] = {
  0x00, 0x00, 0x03, 0xC0, 0x0F, 0x00, 0x1E, 0x00,
  0x3C, 0x00, 0x3C, 0x00, 0x78, 0x00, 0x78, 0x00,
  0x78, 0x00, 0x7C, 0x00, 0x3E, 0x06, 0x3F, 0x1E,
  0x1F, 0xFC, 0x0F, 0xF8, 0x03, 0xE0, 0x00, 0x00
};

const unsigned char PROGMEM icon_cloud_16x16[] = {
  0x00, 0x00, 0x00, 0x00, 0x03, 0x80, 0x0F, 0xE0,
  0x1F, 0xF0, 0x3F, 0xF8, 0x7F, 0xFC, 0xFF, 0xFE,
  0xFF, 0xFE, 0xFF, 0xFE, 0x7F, 0xFC, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

const unsigned char PROGMEM icon_rain_16x16[] = {
  0x03, 0x80, 0x0F, 0xE0, 0x1F, 0xF0, 0x3F, 0xF8,
  0x7F, 0xFC, 0xFF, 0xFE, 0xFF, 0xFE, 0x7F, 0xFC,
  0x00, 0x00, 0x22, 0x44, 0x44, 0x88, 0x00, 0x00,
  0x22, 0x44, 0x44, 0x88, 0x00, 0x00, 0x00, 0x00
};

const unsigned char PROGMEM icon_storm_16x16[] = {
  0x03, 0x80, 0x0F, 0xE0, 0x1F, 0xF0, 0x3F, 0xF8,
  0x7F, 0xFC, 0xFF, 0xFE, 0x7F, 0xFC, 0x03, 0x80,
  0x07, 0x00, 0x0F, 0xC0, 0x03, 0x80, 0x07, 0x00,
  0x0E, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
};

const unsigned char* getWeatherBitmap32(int code, int isDay) {
  if (code < 0) return (isDay == 0) ? icon_moon_32x32 : icon_sun_32x32;
  if (code == 0 || code == 1) return (isDay == 0) ? icon_moon_32x32 : icon_sun_32x32;
  if (code == 2 || code == 3 || code == 45 || code == 48) return icon_cloud_32x32;
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return icon_rain_32x32;
  if (code >= 95) return icon_storm_32x32;
  return icon_cloud_32x32;
}

const unsigned char* getWeatherBitmap16(int code, int isDay) {
  if (code < 0) return (isDay == 0) ? icon_moon_16x16 : icon_sun_16x16;
  if (code == 0 || code == 1) return (isDay == 0) ? icon_moon_16x16 : icon_sun_16x16;
  if (code == 2 || code == 3 || code == 45 || code == 48) return icon_cloud_16x16;
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return icon_rain_16x16;
  if (code >= 95) return icon_storm_16x16;
  return icon_cloud_16x16;
}

String getWeatherLabel(int code) {
  if (code < 0) return "Sync";
  if (code == 0 || code == 1) return "Clear";
  if (code == 2 || code == 3) return "Cloudy";
  if (code == 45 || code == 48) return "Fog";
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return "Rain";
  if (code >= 95) return "Storm";
  return "Clear";
}

// ==========================================
// NTFY & WEATHER HTTP HELPERS
// ==========================================
void sendNtfyPush(const String& title, const String& msg, int tempC, bool isUrgent) {
  if (WiFi.status() != WL_CONNECTED || strlen(notifyCfg.topic) == 0) return;

  WiFiClient client;
  HTTPClient http;
  String url = "http://ntfy.sh/" + String(notifyCfg.topic);

  if (http.begin(client, url)) {
    http.addHeader("Title", title);
    http.addHeader("Priority", isUrgent ? "urgent" : "high");
    http.addHeader("Tags", isUrgent ? "warning,droplet" : "coffee");
    String body = msg;
    if (tempC > 0) {
      body += " (HX: " + String(tempC) + "C)";
    }
    http.POST(body);
    http.end();
  }
}

void fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  if (http.begin(client, WEATHER_URL)) {
    int httpCode = http.GET();
    if (httpCode == 200) {
      String payload = http.getString();
      int curIdx = payload.indexOf("\"current\":");
      if (curIdx != -1) {
        int tIdx = payload.indexOf("\"temperature_2m\":", curIdx);
        if (tIdx != -1) {
          weatherTempF = (int)round(payload.substring(tIdx + 17).toFloat());
        }
        int cIdx = payload.indexOf("\"weather_code\":", curIdx);
        if (cIdx != -1) {
          weatherCode = payload.substring(cIdx + 15).toInt();
        }
        int dIdx = payload.indexOf("\"is_day\":", curIdx);
        if (dIdx != -1) {
          weatherIsDay = payload.substring(dIdx + 9).toInt();
        }
      }
    }
    http.end();
  }
}

// ==========================================
// WEB DASHBOARD & API HANDLERS
// ==========================================
const char DASHBOARD_HTML[] PROGMEM =
  "<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1.0'>"
  "<title>MaraX Telemetry &amp; Control</title><style>"
  ":root{--bg:#0e1116;--card:#161b22;--border:#2b313a;--text:#f0f6fc;--muted:#8b949e;--hx:#ff7b54;--steam:#38bdf8;--ok:#2ea043;--warn:#da3633;}"
  "*{box-sizing:border-box;margin:0;padding:0;}"
  "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:var(--bg);color:var(--text);padding:16px;max-width:920px;margin:0 auto;}"
  "header{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;padding-bottom:12px;margin-bottom:16px;border-bottom:1px solid var(--border);}"
  "h1{font-size:1.25rem;}.badges{display:flex;gap:8px;align-items:center;}"
  ".badge{padding:4px 10px;border-radius:999px;font-size:0.78rem;font-weight:600;background:#21262d;border:1px solid var(--border);}"
  ".badge.ok{color:#3fb950;border-color:rgba(63,185,80,0.4);}"
  ".badge.warn{color:#ff7b72;border-color:rgba(248,81,73,0.5);background:rgba(248,81,73,0.15);}"
  ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(165px,1fr));gap:12px;margin-bottom:16px;}"
  ".card{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:14px;}"
  ".label{font-size:0.72rem;text-transform:uppercase;letter-spacing:0.05em;color:var(--muted);margin-bottom:6px;}"
  ".val{font-size:1.75rem;font-weight:700;}.sub{font-size:0.8rem;color:var(--muted);margin-top:4px;}"
  ".hx{color:var(--hx);}.steam{color:var(--steam);}"
  ".panel{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:16px;margin-bottom:16px;}"
  ".panel-head{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;font-size:0.9rem;}"
  ".legend span{margin-left:14px;display:inline-flex;align-items:center;gap:6px;font-size:0.8rem;}"
  ".dot{width:10px;height:10px;border-radius:50%;display:inline-block;}"
  "canvas{width:100%;height:220px;display:block;}"
  "table{width:100%;border-collapse:collapse;font-size:0.88rem;}"
  "th,td{text-align:left;padding:8px 6px;border-bottom:1px solid var(--border);}"
  "th{color:var(--muted);font-size:0.75rem;text-transform:uppercase;}"
  ".form-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:10px;margin-top:10px;}"
  "label{display:block;font-size:0.78rem;color:var(--muted);margin-bottom:4px;}"
  "input{width:100%;padding:8px 10px;border-radius:6px;border:1px solid var(--border);background:#0d1117;color:var(--text);font-size:0.9rem;}"
  ".btn-row{display:flex;gap:10px;margin-top:12px;align-items:center;}"
  "button{padding:8px 14px;border-radius:6px;border:none;font-weight:600;cursor:pointer;font-size:0.85rem;}"
  ".btn-primary{background:#238636;color:#fff;}.btn-sec{background:#21262d;color:var(--text);border:1px solid var(--border);}"
  ".btn-sm{padding:4px 10px;font-size:0.75rem;}"
  "footer{display:flex;justify-content:space-between;font-size:0.8rem;color:var(--muted);}a{color:var(--steam);text-decoration:none;}"
  "</style></head><body>"
  "<header><h1>Lelit MaraX Monitor</h1><div class='badges'>"
  "<span id='weatherBadge' class='badge'>--&deg;F</span>"
  "<span id='onlineBadge' class='badge'>Offline</span>"
  "<span id='waterBadge' class='badge ok'>Water OK</span></div></header>"
  "<div class='grid'>"
  "<div class='card'><div class='label'>Brew Group (HX)</div><div class='val hx'><span id='hxTemp'>--</span>&deg;C</div><div class='sub'>Ready Alert: <span id='cfgReady'>--</span>&deg;C</div></div>"
  "<div class='card'><div class='label'>Steam Boiler</div><div class='val steam'><span id='steamTemp'>--</span>&deg;C</div><div class='sub'>Target: <span id='targetSteam'>--</span>&deg;C</div></div>"
  "<div class='card'><div class='label'>Shot Timer</div><div class='val'><span id='shotTimer'>00</span>s</div><div class='sub' id='pumpLabel'>Idle</div></div>"
  "<div class='card'><div class='label'>Mode &amp; Heater</div><div class='val' id='modeLabel'>--</div><div class='sub' id='heaterLabel'>Heater OFF</div></div>"
  "</div>"
  "<div class='panel'><div class='panel-head'><strong>Live Temperature History</strong><div class='legend'>"
  "<span><i class='dot' style='background:var(--hx)'></i>HX Brew</span>"
  "<span><i class='dot' style='background:var(--steam)'></i>Steam</span></div></div>"
  "<canvas id='chart'></canvas></div>"
  "<div class='panel'><div class='panel-head'><strong>Last Shot History</strong>"
  "<div style='display:flex;gap:8px;align-items:center;'>"
  "<span style='font-size:0.78rem;color:var(--muted);'>Pulls &ge;15s</span>"
  "<button class='btn-sec btn-sm' onclick='clearShots()'>Clear</button></div></div>"
  "<table><thead><tr><th>#</th><th>Duration</th><th>HX Temp</th><th>Steam Temp</th><th>When</th></tr></thead>"
  "<tbody id='shotBody'><tr><td colspan='5' style='color:var(--muted);'>No shots logged yet</td></tr></tbody></table></div>"
  "<div class='panel'><div class='panel-head'><strong>ntfy Push Notifications (Ready &amp; Escalated Low Water)</strong></div>"
  "<div class='form-grid'>"
  "<div><label>ntfy Topic</label><input id='inTopic' type='text'></div>"
  "<div><label>Ready Temp (&deg;C)</label><input id='inTemp' type='number' min='70' max='105'></div>"
  "<div><label>Alert Title</label><input id='inTitle' type='text'></div>"
  "<div><label>Alert Message</label><input id='inMsg' type='text'></div></div>"
  "<div class='btn-row'><button class='btn-primary' onclick='saveCfg()'>Save Settings</button>"
  "<button class='btn-sec' onclick='testPush()'>Send Test Notification</button>"
  "<span id='saveStatus' style='font-size:0.8rem;color:#3fb950;'></span></div></div>"
  "<footer><span>Frame: <code id='rawFrame'>waiting...</code></span><a href='/update'>OTA Firmware Update &rarr;</a></footer>"
  "<script>"
  "const maxPts=120;let hxArr=[],stmArr=[],cfgLoaded=false,histLoaded=false,lastSampleT=0;"
  "const canvas=document.getElementById('chart'),ctx=canvas.getContext('2d');"
  "function drawChart(){const dpr=window.devicePixelRatio||1,r=canvas.getBoundingClientRect();"
  "canvas.width=r.width*dpr;canvas.height=r.height*dpr;ctx.scale(dpr,dpr);"
  "const w=r.width,h=r.height,pL=36,pR=12,pT=12,pB=22,plotW=w-pL-pR,plotH=h-pT-pB;"
  "ctx.clearRect(0,0,w,h);ctx.strokeStyle='#2b313a';ctx.fillStyle='#8b949e';ctx.font='11px sans-serif';"
  "for(let t=20;t<=140;t+=20){const y=pT+plotH-((t-20)/120)*plotH;ctx.beginPath();ctx.moveTo(pL,y);ctx.lineTo(w-pR,y);ctx.stroke();ctx.fillText(t+String.fromCharCode(176),4,y+4);}"
  "function line(arr,col){if(arr.length<2)return;ctx.strokeStyle=col;ctx.lineWidth=2.5;ctx.beginPath();"
  "for(let i=0;i<arr.length;i++){const x=pL+(i/(maxPts-1))*plotW;const y=pT+plotH-((Math.max(20,Math.min(140,arr[i]))-20)/120)*plotH;i===0?ctx.moveTo(x,y):ctx.lineTo(x,y);}ctx.stroke();}"
  "line(stmArr,'#38bdf8');line(hxArr,'#ff7b54');}"
  "function formatAgo(m){if(m<1)return 'Just now';if(m<60)return m+'m ago';const h=Math.floor(m/60);const rm=m%60;return rm>0?(h+'h '+rm+'m ago'):(h+'h ago');}"
  "function renderShots(shots){const tb=document.getElementById('shotBody');"
  "if(!shots||shots.length===0){tb.innerHTML='<tr><td colspan=\"5\" style=\"color:var(--muted);\">No shots logged yet</td></tr>';return;}"
  "let h='';for(let i=0;i<shots.length;i++){const s=shots[i];const ago=formatAgo(s.agoMin);"
  "h+='<tr><td>'+(i+1)+'</td><td><strong>'+s.dur+'s</strong></td><td class=\"hx\">'+(s.hx>0?s.hx+String.fromCharCode(176)+'C':'--')+'</td><td class=\"steam\">'+(s.steam>0?s.steam+String.fromCharCode(176)+'C':'--')+'</td><td>'+ago+'</td></tr>';}"
  "tb.innerHTML=h;}"
  "async function poll(){try{const res=await fetch('/api/status');const d=await res.json();"
  "document.getElementById('hxTemp').textContent=d.hx;"
  "document.getElementById('steamTemp').textContent=d.steam;"
  "document.getElementById('targetSteam').textContent=d.targetSteam;"
  "document.getElementById('shotTimer').textContent=String(d.timer).padStart(2,'0');"
  "document.getElementById('pumpLabel').textContent=d.pumping?'Brewing...':'Last Shot';"
  "document.getElementById('modeLabel').textContent=d.mode==='C'?'Coffee':(d.mode==='V'?'Steam':'--');"
  "document.getElementById('heaterLabel').textContent=(d.heating?'Heating ON':'Heater OFF')+(d.boost?' (Boost)':'');"
  "document.getElementById('rawFrame').textContent=d.raw||'offline';"
  "document.getElementById('weatherBadge').textContent=d.weatherTemp+String.fromCharCode(176)+'F - '+d.weatherLabel;"
  "const ob=document.getElementById('onlineBadge');ob.textContent=d.online?'Machine ON':'Standby';ob.className=d.online?'badge ok':'badge';"
  "const wb=document.getElementById('waterBadge');wb.textContent=d.lowWater?('OUT OF WATER ('+d.waterStage+'/3)'):'Water OK';wb.className=d.lowWater?'badge warn':'badge ok';"
  "renderShots(d.shots);"
  "if(!cfgLoaded&&d.cfg){document.getElementById('inTopic').value=d.cfg.topic;document.getElementById('inTemp').value=d.cfg.readyTempC;"
  "document.getElementById('inTitle').value=d.cfg.title;document.getElementById('inMsg').value=d.cfg.message;"
  "document.getElementById('cfgReady').textContent=d.cfg.readyTempC;cfgLoaded=true;}"
  "if(!histLoaded&&d.hist&&d.hist.length>0){hxArr=d.hist.map(p=>p[0]);stmArr=d.hist.map(p=>p[1]);histLoaded=true;drawChart();}"
  "const now=Date.now();"
  "if(d.online&&(d.hx>0||d.steam>0)&&(now-lastSampleT>=15000)){lastSampleT=now;hxArr.push(d.hx);stmArr.push(d.steam);if(hxArr.length>maxPts)hxArr.shift();if(stmArr.length>maxPts)stmArr.shift();drawChart();}"
  "}catch(e){}}"
  "async function clearShots(){await fetch('/api/shots/clear',{method:'POST'});renderShots([]);}"
  "async function saveCfg(){const fd=new URLSearchParams();"
  "fd.append('topic',document.getElementById('inTopic').value);fd.append('readyTempC',document.getElementById('inTemp').value);"
  "fd.append('title',document.getElementById('inTitle').value);fd.append('message',document.getElementById('inMsg').value);"
  "await fetch('/api/notify/save',{method:'POST',body:fd});document.getElementById('cfgReady').textContent=document.getElementById('inTemp').value;"
  "document.getElementById('saveStatus').textContent='Saved!';setTimeout(function(){document.getElementById('saveStatus').textContent='';},2500);}"
  "async function testPush(){await fetch('/api/notify/test',{method:'POST'});"
  "document.getElementById('saveStatus').textContent='Test sent!';setTimeout(function(){document.getElementById('saveStatus').textContent='';},2500);}"
  "window.addEventListener('resize',drawChart);drawChart();poll();setInterval(poll,1000);"
  "</script></body></html>";

void handleRoot() {
  server.send_P(200, "text/html", DASHBOARD_HTML);
}

void handleStatus() {
  tickShotAges();

  String shotsJson = "[";
  for (int i = 0; i < shotHistoryCount; i++) {
    if (i > 0) shotsJson += ",";
    unsigned long agoMin = shotHistory[i].elapsedSec / 60UL;
    shotsJson += "{\"dur\":" + String(shotHistory[i].duration) + ",";
    shotsJson += "\"hx\":" + String(shotHistory[i].hxTemp) + ",";
    shotsJson += "\"steam\":" + String(shotHistory[i].steamTemp) + ",";
    shotsJson += "\"agoMin\":" + String(agoMin) + "}";
  }
  shotsJson += "]";

  String histJson = "[";
  for (int i = 0; i < tempHistoryCount; i++) {
    if (i > 0) histJson += ",";
    histJson += "[" + String(tempHistory[i].hx) + "," + String(tempHistory[i].steam) + "]";
  }
  histJson += "]";

  String json = "{";
  json += "\"online\":" + String(machineOnline ? "true" : "false") + ",";
  json += "\"hx\":" + String(currentHxTemp) + ",";
  json += "\"steam\":" + String(currentSteamTemp) + ",";
  json += "\"targetSteam\":" + String(currentTargetSteamTemp) + ",";
  json += "\"timer\":" + String(timerCount) + ",";
  json += "\"pumping\":" + String(timerStarted ? "true" : "false") + ",";
  json += "\"heating\":" + String(currentHeating ? "true" : "false") + ",";
  json += "\"boost\":" + String(currentBoost ? "true" : "false") + ",";
  json += "\"lowWater\":" + String(lowWaterDetected ? "true" : "false") + ",";
  json += "\"waterStage\":" + String(lowWaterAlertStage) + ",";
  json += "\"mode\":\"" + String(currentMode) + "\",";
  json += "\"weatherTemp\":" + String(weatherTempF) + ",";
  json += "\"weatherLabel\":\"" + getWeatherLabel(weatherCode) + "\",";
  json += "\"raw\":\"" + lastValidFrame + "\",";
  json += "\"hist\":" + histJson + ",";
  json += "\"shots\":" + shotsJson + ",";
  json += "\"cfg\":{";
  json += "\"topic\":\"" + String(notifyCfg.topic) + "\",";
  json += "\"readyTempC\":" + String(notifyCfg.readyTempC) + ",";
  json += "\"title\":\"" + String(notifyCfg.title) + "\",";
  json += "\"message\":\"" + String(notifyCfg.message) + "\"";
  json += "}}";

  server.send(200, "application/json", json);
}

void handleClearShots() {
  shotHistoryCount = 0;
  memset(shotHistory, 0, sizeof(shotHistory));
  saveShotsToFS();
  server.send(200, "text/plain", "OK");
}

void handleNotifySave() {
  if (server.hasArg("topic")) {
    strncpy(notifyCfg.topic, server.arg("topic").c_str(), sizeof(notifyCfg.topic) - 1);
    notifyCfg.topic[sizeof(notifyCfg.topic) - 1] = '\0';
  }
  if (server.hasArg("readyTempC")) {
    notifyCfg.readyTempC = server.arg("readyTempC").toInt();
  }
  if (server.hasArg("title")) {
    strncpy(notifyCfg.title, server.arg("title").c_str(), sizeof(notifyCfg.title) - 1);
    notifyCfg.title[sizeof(notifyCfg.title) - 1] = '\0';
  }
  if (server.hasArg("message")) {
    strncpy(notifyCfg.message, server.arg("message").c_str(), sizeof(notifyCfg.message) - 1);
    notifyCfg.message[sizeof(notifyCfg.message) - 1] = '\0';
  }
  saveNotifyConfig();
  readyAlertSent = false;
  readyConfirmFrames = 0;
  lastReadyAlertMillis = 0;
  server.send(200, "text/plain", "OK");
}

void handleNotifyTest() {
  sendNtfyPush(String(notifyCfg.title), String(notifyCfg.message) + " [Test]", 0, false);
  server.send(200, "text/plain", "Sent");
}

// ================= SETUP ================================
void setup() {
  Serial.begin(9600);
  mySerial.begin(9600);
  loadNotifyConfig();
  loadShotsFromFS();
  lastShotAgeTickMillis = millis();

  pinMode(PUMP_PIN, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, HIGH);

  memset(receivedChars, 0, numChars);

  display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  display.clearDisplay();
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(0, 20);
  display.println("Connecting WiFi...");
  display.display();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nWiFi Connected! IP: ");
    Serial.println(WiFi.localIP());

    display.clearDisplay();
    display.setCursor(0, 12);
    display.println("WiFi Connected:");
    display.setCursor(0, 26);
    display.println(WiFi.localIP());
    display.setCursor(0, 40);
    display.println("http://marax.local");
    display.setCursor(0, 54);
    display.println("OTA: /update");
    display.display();
    delay(2500);

    if (MDNS.begin(mdnsName)) {
      MDNS.addService("http", "tcp", 80);
    }

    fetchWeather();
    lastWeatherFetchMillis = millis();
  }

  httpUpdater.setup(&server);

  server.on("/", handleRoot);
  server.on("/api/status", handleStatus);
  server.on("/api/shots/clear", HTTP_POST, handleClearShots);
  server.on("/api/notify/save", HTTP_POST, handleNotifySave);
  server.on("/api/notify/test", HTTP_POST, handleNotifyTest);
  server.begin();
  Serial.println("HTTP server started");

  timerDisplayOffMillis = millis();
  saverSwitchMillis = millis();
  t.every(100, updateDisplay);
  mySerial.write(0x11);
}

// ================= MAIN LOOP ============================
void loop() {
  t.update();
  tickShotAges();
  if (WiFi.status() == WL_CONNECTED) {
    MDNS.update();
    server.handleClient();
    unsigned long interval = (weatherCode < 0) ? WEATHER_RETRY_INTERVAL : WEATHER_INTERVAL;
    if (millis() - lastWeatherFetchMillis > interval) {
      lastWeatherFetchMillis = millis();
      fetchWeather();
    }
  }
  detectChanges();
  getMachineInput();
}

// ================= MARAX SERIAL & ESCALATED ALERTS ======
void getMachineInput() {
  while (mySerial.available()) {
    serialUpdateMillis = millis();
    rc = mySerial.read();

    if (rc == '\0' || rc == '\r') continue;

    if (rc != endMarker) {
      receivedChars[ndx] = rc;
      ndx++;
      if (ndx >= numChars) {
        ndx = numChars - 1;
      }
    } else {
      receivedChars[ndx] = '\0';
      ndx = 0;

      String raw = String(receivedChars);
      raw.trim();
      char modeChar = raw.length() > 0 ? raw.charAt(0) : '\0';
      if (raw.length() >= 24 && (modeChar == 'C' || modeChar == 'V' || modeChar == '+')) {
        int steamTemp = raw.substring(6, 9).toInt();
        int targetSteamTemp = raw.substring(10, 13).toInt();
        int hxTemp = raw.substring(14, 17).toInt();
        bool boostState = (raw.substring(18, 22) != "0000");
        char heatingState = raw.charAt(23);

        // Reject corrupted/glitch frames (such as HX reading 1C during a dropped serial byte)
        if (hxTemp < 15 || hxTemp > 130 || steamTemp < 15 || steamTemp > 160) {
          continue;
        }

        lastSerialReceivedMillis = millis();

        if (!machineOnline) {
          machineOnline = true;
          machineOnlineMillis = millis();
          displayOn = true;
          timerDisplayOffMillis = millis();
        }

        // Store complete frame values atomically
        lastValidFrame = raw;
        currentMode = modeChar;
        currentHxTemp = hxTemp;
        currentSteamTemp = steamTemp;
        currentTargetSteamTemp = targetSteamTemp;
        currentBoost = boostState;
        currentHeating = (heatingState == '1');

        // Record background temperature sample every 15 seconds for persistent graph
        if (lastTempSampleMillis == 0 || (millis() - lastTempSampleMillis >= TEMP_SAMPLE_INTERVAL_MS)) {
          lastTempSampleMillis = millis();
          recordTempSample(hxTemp, steamTemp);
        }

        // 1. Debounced Single Warm-up Ready Notification
        if (!readyAlertSent) {
          if (hxTemp >= notifyCfg.readyTempC) {
            readyConfirmFrames++;
            // Require 3 consecutive valid frames >= target temp and enforce 15m cooldown
            if (readyConfirmFrames >= 3 && (lastReadyAlertMillis == 0 || (millis() - lastReadyAlertMillis >= READY_ALERT_COOLDOWN_MS))) {
              readyAlertSent = true;
              readyConfirmFrames = 0;
              coldConfirmFrames = 0;
              lastReadyAlertMillis = millis();
              sendNtfyPush(String(notifyCfg.title), String(notifyCfg.message), hxTemp, false);
            }
          } else {
            readyConfirmFrames = 0;
          }
        } else {
          // Only re-arm after machine truly cools down (<65C for 10 consecutive frames)
          if (hxTemp < 65) {
            coldConfirmFrames++;
            if (coldConfirmFrames >= 10) {
              readyAlertSent = false;
              coldConfirmFrames = 0;
            }
          } else {
            coldConfirmFrames = 0;
          }
        }

        // 2. Escalated 3-Stage Out-of-Water Detection (0m, +3m, +6m)
        if (!timerStarted && (millis() - machineOnlineMillis > 30000)) {
          if (heatingState == '0' && targetSteamTemp > 0 && steamTemp < (targetSteamTemp - 15)) {
            lowWaterDetected = true;
            if (lowWaterAlertStage == 0) {
              lowWaterAlertStage = 1;
              lastLowWaterAlertMillis = millis();
              sendNtfyPush("MaraX Low Water (1/3)", "Water reservoir is empty. Refill tank to resume heating.", hxTemp, false);
            } else if (lowWaterAlertStage == 1 && (millis() - lastLowWaterAlertMillis >= LOW_WATER_ESCALATION_MS)) {
              lowWaterAlertStage = 2;
              lastLowWaterAlertMillis = millis();
              sendNtfyPush("MaraX Still Out of Water! (2/3)", "Tank still empty after 3 minutes. Refill reservoir now.", hxTemp, true);
            } else if (lowWaterAlertStage == 2 && (millis() - lastLowWaterAlertMillis >= LOW_WATER_ESCALATION_MS)) {
              lowWaterAlertStage = 3;
              lastLowWaterAlertMillis = millis();
              sendNtfyPush("CRITICAL: MaraX Reservoir Empty! (3/3)", "Final alert: Machine cannot heat until water tank is refilled.", hxTemp, true);
            }
          } else if (heatingState == '1') {
            lowWaterDetected = false;
            lowWaterAlertStage = 0;
            lastLowWaterAlertMillis = 0;
          }
        }
      }
    }
  }

  // Switch to bouncing screensaver 10 seconds after valid frames stop
  if (millis() - lastSerialReceivedMillis > 10000) {
    machineOnline = false;
    lowWaterDetected = false;
    lowWaterAlertStage = 0;
    lastLowWaterAlertMillis = 0;
    readyConfirmFrames = 0;
    coldConfirmFrames = 0;
    currentHxTemp = 0;
    currentSteamTemp = 0;
    currentTargetSteamTemp = 0;
    currentHeating = false;
    currentBoost = false;
    currentMode = '-';
    lastValidFrame = "";
    memset(receivedChars, 0, numChars);
    if (!timerStarted) {
      displayOn = false;
    }
  }

  if (millis() - serialUpdateMillis > 5000) {
    serialUpdateMillis = millis();
    mySerial.write(0x11);
  }
}

// ================= PUMP REED SENSOR & TIMER =============
void detectChanges() {
  digitalWrite(LED_BUILTIN, digitalRead(PUMP_PIN));
  if (reedOpenSensor) {
    pumpInValue = digitalRead(PUMP_PIN);
  } else {
    pumpInValue = !digitalRead(PUMP_PIN);
  }
  if (!timerStarted && !pumpInValue) {
    timerStartMillis = millis();
    timerStarted = true;
    displayOn = true;
    Serial.println("Start pump");
  }
  if (timerStarted && pumpInValue) {
    if (timerStopMillis == 0) {
      timerStopMillis = millis();
    }
    if (millis() - timerStopMillis > 500) {
      int finalShotSec = (millis() - timerStartMillis) / 1000;
      recordShot(finalShotSec, currentHxTemp, currentSteamTemp);
      timerStarted = false;
      timerStopMillis = 0;
      timerDisplayOffMillis = millis();
      display.invertDisplay(false);
      Serial.println("Stop pump");
    }
  } else {
    timerStopMillis = 0;
  }
  if (!timerStarted && displayOn && timerDisplayOffMillis > 0 && (millis() - timerDisplayOffMillis > 1000UL * 60UL * 60UL)) {
    timerDisplayOffMillis = 0;
    timerCount = 0;
    prevTimerCount = 0;
    displayOn = false;
    Serial.println("Sleep");
  }
}

String getTimer() {
  char outMin[4];
  if (timerStarted) {
    timerCount = (millis() - timerStartMillis) / 1000;
    if (timerCount > 15) {
      prevTimerCount = timerCount;
    }
  } else {
    timerCount = prevTimerCount;
  }
  if (timerCount > 99) {
    return "99";
  }
  sprintf(outMin, "%02u", timerCount);
  return outMin;
}

// ================= OLED DISPLAY RENDERING ===============
void updateDisplay() {
  display.clearDisplay();

  // Screensaver: Runs when machine is offline OR after 60m idle sleep while machine is ON
  if ((!machineOnline || !displayOn) && !timerStarted) {
    if (millis() - saverSwitchMillis > 6000) {
      saverSwitchMillis = millis();
      if (weatherCode >= 0) {
        showWeatherSaver = !showWeatherSaver;
      } else {
        showWeatherSaver = false;
      }
    }

    if (showWeatherSaver && weatherCode >= 0) {
      // Large Weather module footprint: 96px wide x 32px tall
      int boxW = 96;
      int boxH = 32;
      if (saverX > 128 - boxW) saverX = 128 - boxW;
      if (saverY > 64 - boxH) saverY = 64 - boxH;

      saverX += saverVX;
      saverY += saverVY;
      if (saverX <= 0) { saverX = 0; saverVX = -saverVX; }
      if (saverX >= 128 - boxW) { saverX = 128 - boxW; saverVX = -saverVX; }
      if (saverY <= 0) { saverY = 0; saverVY = -saverVY; }
      if (saverY >= 64 - boxH) { saverY = 64 - boxH; saverVY = -saverVY; }

      display.drawBitmap(saverX, saverY, getWeatherBitmap32(weatherCode, weatherIsDay), 32, 32, SSD1306_WHITE);
      display.setTextSize(2);
      display.setCursor(saverX + 36, saverY + 2);
      display.print(weatherTempF);
      display.print((char)247);
      display.print("F");
      display.setTextSize(1);
      display.setCursor(saverX + 36, saverY + 21);
      display.print(getWeatherLabel(weatherCode));
    } else {
      // Extra-Large 48x48 Espresso Cup footprint
      int boxW = 48;
      int boxH = 48;
      if (saverX > 128 - boxW) saverX = 128 - boxW;
      if (saverY > 64 - boxH) saverY = 64 - boxH;

      saverX += saverVX;
      saverY += saverVY;
      if (saverX <= 0) { saverX = 0; saverVX = -saverVX; }
      if (saverX >= 128 - boxW) { saverX = 128 - boxW; saverVX = -saverVX; }
      if (saverY <= 0) { saverY = 0; saverVY = -saverVY; }
      if (saverY >= 64 - boxH) { saverY = 64 - boxH; saverVY = -saverVY; }

      display.drawBitmap(saverX, saverY, icon_cup_48x48, 48, 48, SSD1306_WHITE);
    }

    display.display();
    return;
  }

  if (displayOn) {
    if (timerStarted) {
      display.setTextSize(7);
      display.setCursor(25, 8);
      display.print(getTimer());
    } else {
      display.drawLine(74, 0, 74, 63, SSD1306_WHITE);

      if (lowWaterDetected) {
        display.setTextSize(1);
        display.setCursor(82, 4);
        display.print("!WATER!");
      } else if (weatherCode >= 0) {
        display.drawBitmap(79, 0, getWeatherBitmap16(weatherCode, weatherIsDay), 16, 16, SSD1306_WHITE);
        display.setTextSize(1);
        display.setCursor(98, 4);
        display.print(weatherTempF);
        display.print((char)247);
      }

      display.setTextSize(4);
      display.setCursor(display.width() / 2 - 1 + 17, 22);
      display.print(getTimer());

      if (lastValidFrame.length() >= 24) {
        display.setTextSize(2);
        display.setCursor(1, 1);
        if (currentMode == 'C') {
          display.print("C");
        } else if (currentMode == 'V') {
          display.print("S");
        } else {
          display.print("+");
        }

        if (!currentBoost) {
          if (currentHeating) {
            display.fillCircle(45, 7, 6, SSD1306_WHITE);
          } else {
            display.drawCircle(45, 7, 6, SSD1306_WHITE);
          }
        } else {
          if (currentHeating) {
            display.fillRect(39, 1, 12, 12, SSD1306_WHITE);
          } else {
            display.drawRect(39, 1, 12, 12, SSD1306_WHITE);
          }
        }

        display.setTextSize(3);
        display.setCursor(1, 20);
        display.print(currentHxTemp);
        display.print((char)247);
        if (currentHxTemp < 100) {
          display.print("C");
        }

        display.setTextSize(2);
        display.setCursor(1, 48);
        display.print(currentSteamTemp);
        display.print((char)247);
        display.print("C");
      }
    }
  }
  display.display();
}
