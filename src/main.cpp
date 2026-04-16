#include <Arduino.h>
#include <math.h>
#include <WiFi.h>
#include <Wire.h>
#include <HTTPClient.h>
#include <LiquidCrystal_I2C.h>
#include <HX711.h>

LiquidCrystal_I2C LCD = LiquidCrystal_I2C(0x27, 16, 2);
HX711 scale;

#define NTP_SERVER          "pool.ntp.org"
#define UTC_OFFSET          19800
#define UTC_OFFSET_DST      0
#define LOADCELL_DOUT_PIN   27
#define LOADCELL_SCK_PIN    26

// ── Server config ─────────────────────────────────────────────────────────────
#define SERVER_URL          "http://192.168.50.102:3000"   // ← replace with your machine's LAN IP
#define POST_INTERVAL_MS    2000UL                        // send reading every 2 s
#define ALERT_THRESHOLD_G   250.0f

static const float         calibrationFactor        = 0.42f;
static constexpr float     CALIBRATION_WEIGHT_GRAMS = 1000.0f;
static constexpr bool      RUN_CALIBRATION_ON_BOOT  = false;

// Derived once in setup() from MAC — e.g. "jar-a4b3c2d1e0f5"
static char jarUUID[20];

// ── spinner ───────────────────────────────────────────────────────────────────
void spinner() {
  static int8_t counter = 0;
  static constexpr int GLYPH_COUNT = 3;
  const char* glyphs = "\xa1\xa5\xdb";
  LCD.setCursor(15, 1);
  LCD.print(glyphs[counter++]);
  if (counter == GLYPH_COUNT) counter = 0;
}

// ── calibration ───────────────────────────────────────────────────────────────
void calibrateScale() {
  Serial.println();
  Serial.println(F("=== HX711 calibration mode ==="));
  Serial.println(F("1. Remove all weight from the load cell."));
  Serial.println(F("2. Keep the platform stable."));
  delay(5000);

  scale.set_scale();
  scale.tare(20);

  Serial.println(F("Tare complete."));
  Serial.print(F("3. Place the reference weight: "));
  Serial.print(CALIBRATION_WEIGHT_GRAMS, 1);
  Serial.println(F(" g"));
  delay(8000);

  float rawReading = scale.get_value(20);
  float newFactor  = rawReading / CALIBRATION_WEIGHT_GRAMS;

  Serial.print(F("Raw reading: "));
  Serial.println(rawReading, 2);
  Serial.print(F("Suggested calibration factor: "));
  Serial.println(newFactor, 4);
  Serial.println(F("Copy that value into calibrationFactor and upload again."));

  scale.set_scale(newFactor);
}

// ── weight reading ────────────────────────────────────────────────────────────
float readWeight() {
  if (!scale.wait_ready_timeout(1000)) return 0.0f;
  float weight = scale.get_units(10);
  return (fabs(weight) < 0.5f || weight < 0) ? 0.0f : weight;
}

// ── display ───────────────────────────────────────────────────────────────────
void printLocalTime(float weight) {
  struct tm timeinfo;
  const bool hasTime = getLocalTime(&timeinfo);

  LCD.setCursor(0, 0);
  if (hasTime) {
    char line1[17];
    snprintf(line1, sizeof(line1), "Online %02d:%02d:%02d",
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    LCD.print(line1);
  } else {
    LCD.print(F("Online --:--:--  "));
  }

  LCD.setCursor(0, 1);
  LCD.print(F("Weight "));
  if (weight > 0) {
    LCD.print(weight / 1000.0f, 1);
    LCD.print(F(" kg"));
  } else {
    LCD.print(F("--.- kg"));
  }
  LCD.print(F("   "));
}

// ── HTTP POST helper ──────────────────────────────────────────────────────────
// Returns true on HTTP 2xx, false otherwise.
static bool httpPost(const char* endpoint, const char* body) {
  if (WiFi.status() != WL_CONNECTED) return false;

  HTTPClient http;
  char url[64];
  snprintf(url, sizeof(url), "%s%s", SERVER_URL, endpoint);

  http.begin(url);
  http.addHeader(F("Content-Type"), F("application/json"));
  http.setTimeout(1500);           // don't block the loop for long

  int code = http.POST((uint8_t*)body, strlen(body));
  http.end();

  return (code >= 200 && code < 300);
}

// ── build ISO-8601 timestamp from timeinfo ────────────────────────────────────
static void buildTimestamp(char* buf, size_t len) {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo)) {
    snprintf(buf, len, "%04d-%02d-%02dT%02d:%02d:%02d+05:30",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
  } else {
    strncpy(buf, "unknown", len);
  }
}

// ── send reading & optional alert ─────────────────────────────────────────────
static void sendReading(float weight) {
  char ts[30];
  buildTimestamp(ts, sizeof(ts));

  // Build compact JSON — no heap allocation, no library needed
  char body[160];
  snprintf(body, sizeof(body),
    "{\"jar_id\":\"%s\",\"weight_grams\":%.1f,\"threshold_grams\":%.1f,\"timestamp\":\"%s\"}",
    jarUUID, weight, ALERT_THRESHOLD_G, ts);

  bool ok = httpPost("/reading", body);
  Serial.print(F("POST /reading → "));
  Serial.println(ok ? F("200 OK") : F("FAILED"));

  // Fire an alert if below threshold
  if (weight < ALERT_THRESHOLD_G && weight >= 0) {
    bool alertOk = httpPost("/alert", body);   // same payload is sufficient
    Serial.print(F("POST /alert   → "));
    Serial.println(alertOk ? F("200 OK") : F("FAILED"));
  }
}

// ── setup ─────────────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);

  LCD.init();
  LCD.backlight();

  scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);

  if (RUN_CALIBRATION_ON_BOOT) {
    calibrateScale();
  } else {
    scale.set_scale(calibrationFactor);
    scale.tare();
  }

  LCD.setCursor(0, 0);
  LCD.print(F("Connecting to "));
  LCD.setCursor(0, 1);
  LCD.print(F("WiFi "));

  WiFi.begin("Wokwi-GUEST", "", 6);
  while (WiFi.status() != WL_CONNECTED) {
    delay(250);
    spinner();
  }

  // Build UUID from last 3 bytes of MAC  e.g. "jar-a4b3c2"
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(jarUUID, sizeof(jarUUID), "jar-%02x%02x%02x%02x%02x%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  Serial.println();
  Serial.println(F("WiFi connected"));
  Serial.print(F("IP address: "));
  Serial.println(WiFi.localIP());
  Serial.print(F("Jar UUID: "));
  Serial.println(jarUUID);

  LCD.clear();
  LCD.setCursor(0, 0);
  LCD.print(F("Online"));
  LCD.setCursor(0, 1);
  LCD.print(F("Updating time..."));

  setenv("TZ", "Asia/Kolkata", 1);
  tzset();
  configTime(UTC_OFFSET, UTC_OFFSET_DST, NTP_SERVER);
}

// ── loop ──────────────────────────────────────────────────────────────────────
void loop() {
  static unsigned long lastPostMs = 0;

  float weight   = readWeight();
  float weightKg = weight / 1000.0f;

  struct tm timeinfo;
  bool hasTime = getLocalTime(&timeinfo);

  // Serial debug
  Serial.print(F("Time: "));
  if (hasTime) {
    Serial.printf("%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
  } else {
    Serial.print(F("--:--:--"));
  }
  Serial.print(F(" | Weight: "));
  Serial.print(weight, 2);
  Serial.print(F(" g | "));
  Serial.print(weightKg, 3);
  Serial.println(F(" kg"));

  // LCD update every loop (~400 ms)
  printLocalTime(weight);

  // HTTP POST every POST_INTERVAL_MS (2 s), non-blocking check
  unsigned long now = millis();
  if (now - lastPostMs >= POST_INTERVAL_MS) {
    lastPostMs = now;
    sendReading(weight);
  }

  delay(250);
}



// What is working: The code is for an ESP32-based smart jar that uses a load cell to measure the weight of its contents. It connects to Wi-Fi, reads the weight, and sends the data to a backend server. It also has a calibration mode and displays information on an LCD.
// #include <Arduino.h>
// #include <math.h>
// #include <WiFi.h>
// #include <Wire.h>
// #include <LiquidCrystal_I2C.h>
// #include <HX711.h>

// LiquidCrystal_I2C LCD = LiquidCrystal_I2C(0x27, 16, 2);
// HX711 scale;

// #define NTP_SERVER     "pool.ntp.org"
// #define UTC_OFFSET     19800
// #define UTC_OFFSET_DST 0
// #define LOADCELL_DOUT_PIN 27
// #define LOADCELL_SCK_PIN  26

// static const float          calibrationFactor         = 0.42f;
// static constexpr float      CALIBRATION_WEIGHT_GRAMS  = 1000.0f;
// static constexpr bool       RUN_CALIBRATION_ON_BOOT   = false;

// // ── spinner ───────────────────────────────────────────────────────────────────
// void spinner() {
//   static int8_t counter = 0;
//   static constexpr int GLYPH_COUNT = 3;
//   const char* glyphs = "\xa1\xa5\xdb";
//   LCD.setCursor(15, 1);
//   LCD.print(glyphs[counter++]);
//   if (counter == GLYPH_COUNT) counter = 0;
// }

// // ── calibration ───────────────────────────────────────────────────────────────
// void calibrateScale() {
//   Serial.println();
//   Serial.println(F("=== HX711 calibration mode ==="));
//   Serial.println(F("1. Remove all weight from the load cell."));
//   Serial.println(F("2. Keep the platform stable."));
//   delay(5000);

//   scale.set_scale();
//   scale.tare(20);

//   Serial.println(F("Tare complete."));
//   Serial.print(F("3. Place the reference weight: "));
//   Serial.print(CALIBRATION_WEIGHT_GRAMS, 1);
//   Serial.println(F(" g"));
//   delay(8000);

//   float rawReading = scale.get_value(20);
//   float newFactor  = rawReading / CALIBRATION_WEIGHT_GRAMS;

//   Serial.print(F("Raw reading: "));
//   Serial.println(rawReading, 2);
//   Serial.print(F("Suggested calibration factor: "));
//   Serial.println(newFactor, 4);
//   Serial.println(F("Copy that value into calibrationFactor and upload again."));

//   scale.set_scale(newFactor);
// }

// // ── weight reading ────────────────────────────────────────────────────────────
// float readWeight() {
//   if (!scale.wait_ready_timeout(1000)) return 0.0f;
//   float weight = scale.get_units(10);
//   return (fabs(weight) < 0.5f || weight < 0) ? 0.0f : weight;
// }

// // ── display ───────────────────────────────────────────────────────────────────
// void printLocalTime(float weight) {
//   struct tm timeinfo;
//   const bool hasTime = getLocalTime(&timeinfo);

//   LCD.setCursor(0, 0);
//   if (hasTime) {
//     char line1[17];
//     snprintf(line1, sizeof(line1), "Online %02d:%02d:%02d",
//              timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
//     LCD.print(line1);
//   } else {
//     LCD.print(F("Online --:--:--  "));
//   }

//   LCD.setCursor(0, 1);
//   LCD.print(F("Weight "));
//   if (weight > 0) {
//     LCD.print(weight / 1000.0f, 1);
//     LCD.print(F(" kg"));
//   } else {
//     LCD.print(F("--.- kg"));
//   }
//   LCD.print(F("   "));
// }

// // ── setup ─────────────────────────────────────────────────────────────────────
// void setup() {
//   Serial.begin(115200);

//   LCD.init();
//   LCD.backlight();

//   scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);

//   if (RUN_CALIBRATION_ON_BOOT) {
//     calibrateScale();
//   } else {
//     scale.set_scale(calibrationFactor);
//     scale.tare();
//   }

//   LCD.setCursor(0, 0);
//   LCD.print(F("Connecting to "));
//   LCD.setCursor(0, 1);
//   LCD.print(F("WiFi "));

//   WiFi.begin("Wokwi-GUEST", "", 6);
//   while (WiFi.status() != WL_CONNECTED) {
//     delay(250);
//     spinner();
//   }

//   Serial.println();
//   Serial.println(F("WiFi connected"));
//   Serial.print(F("IP address: "));
//   Serial.println(WiFi.localIP());

//   LCD.clear();
//   LCD.setCursor(0, 0);
//   LCD.print(F("Online"));
//   LCD.setCursor(0, 1);
//   LCD.print(F("Updating time..."));

//   setenv("TZ", "Asia/Kolkata", 1);
//   tzset();
//   configTime(UTC_OFFSET, UTC_OFFSET_DST, NTP_SERVER);
// }

// // ── loop ──────────────────────────────────────────────────────────────────────
// void loop() {
//   float weight    = readWeight();
//   float weightKg  = weight / 1000.0f;
//   float rawReading = scale.get_value(3);

//   struct tm timeinfo;
//   bool hasTime = getLocalTime(&timeinfo);

//   Serial.print(F("Time: "));
//   if (hasTime) {
//     Serial.printf("%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
//   } else {
//     Serial.print(F("--:--:--"));
//   }

//   Serial.print(F(" | Weight: "));
//   Serial.print(weight, 2);
//   Serial.print(F(" g | "));
//   Serial.print(weightKg, 3);
//   Serial.print(F(" kg | Raw: "));
//   Serial.println(rawReading, 0);

//   printLocalTime(weight);
//   delay(250);
// }





























// #include <Arduino.h>

// #include <math.h>
// #include <WiFi.h>
// #include <Wire.h>
// #include <LiquidCrystal_I2C.h>
// #include <HX711.h>

// LiquidCrystal_I2C LCD = LiquidCrystal_I2C(0x27, 16, 2);
// HX711 scale;

// #define NTP_SERVER     "pool.ntp.org"
// #define UTC_OFFSET     19800
// #define UTC_OFFSET_DST 0
// #define LOADCELL_DOUT_PIN 27
// #define LOADCELL_SCK_PIN 26

// // Calibrated from a reading of about 21000 raw counts with a 50 kg load:
// // 21000 / 50000 g = 0.42 counts-per-gram for this setup.
// static float calibrationFactor = 0.42f;

// // Set this to the exact weight you place on the load cell during calibration.
// static constexpr float CALIBRATION_WEIGHT_GRAMS = 1000.0f;

// // Change to true once, upload, read the new factor from Serial, then paste it
// // into calibrationFactor above and set this back to false.
// static constexpr bool RUN_CALIBRATION_ON_BOOT = false;

// void spinner() {
//   static int8_t counter = 0;
//   const char* glyphs = "\xa1\xa5\xdb";
//   LCD.setCursor(15, 1);
//   LCD.print(glyphs[counter++]);
//   if (counter == strlen(glyphs)) {
//     counter = 0;
//   }
// }

// void calibrateScale() {
//   Serial.println();
//   Serial.println("=== HX711 calibration mode ===");
//   Serial.println("1. Remove all weight from the load cell.");
//   Serial.println("2. Keep the platform stable.");
//   delay(5000);

//   scale.set_scale();
//   scale.tare(20);

//   Serial.println("Tare complete.");
//   Serial.print("3. Place the reference weight: ");
//   Serial.print(CALIBRATION_WEIGHT_GRAMS, 1);
//   Serial.println(" g");
//   delay(8000);

//   float rawReading = scale.get_value(20);
//   float newFactor = rawReading / CALIBRATION_WEIGHT_GRAMS;

//   Serial.print("Raw reading: ");
//   Serial.println(rawReading, 2);
//   Serial.print("Suggested calibration factor: ");
//   Serial.println(newFactor, 4);
//   Serial.println("Copy that value into calibrationFactor and upload again.");

//   scale.set_scale(newFactor);
// }

// float readWeight() {
//   if (!scale.wait_ready_timeout(1000)) {
//     return 0.0;
//   }
//   float weight = scale.get_units(10);
//   if (fabs(weight) < 0.5f) {
//     weight = 0;
//   } else if (weight < 0) {
//     weight = 0;
//   }
//   return weight;
// }

// void printLocalTime(float weight) {
//   struct tm timeinfo;
//   if (!getLocalTime(&timeinfo)) {
//     LCD.setCursor(0, 0);
//     LCD.print("Online --:--:--  ");
//     LCD.setCursor(0, 1);
//     LCD.print("Vivek ");
//     if (weight > 0) {
//       LCD.print(weight, 0);
//       LCD.print("g");
//     } else {
//       LCD.print("--g");
//     }
//     LCD.print("    ");
//     return;
//   }

//   char line1[17];
//   snprintf(line1, sizeof(line1), "Online %02d:%02d:%02d", timeinfo.tm_hour,
//            timeinfo.tm_min, timeinfo.tm_sec);

//   LCD.setCursor(0, 0);
//   LCD.print(line1);
//   LCD.print("        ");
//   LCD.setCursor(0, 1);
//   LCD.print("Vivek ");
//   if (weight > 0) {
//     LCD.print(weight, 0);
//     LCD.print("g");
//   } else {
//     LCD.print("--g");
//   }
//   LCD.print("    ");
// }

// void setup() {
//   Serial.begin(115200);

//   LCD.init();
//   LCD.backlight();

//   // ✅ ADD THESE THREE LINES
//   scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);

//   if (RUN_CALIBRATION_ON_BOOT) {
//     calibrateScale();
//   } else {
//     scale.set_scale(calibrationFactor);
//     scale.tare(); // zeros out the scale on startup
//   }

//   LCD.setCursor(0, 0);
//   LCD.print("Connecting to ");
//   LCD.setCursor(0, 1);
//   LCD.print("WiFi ");

//   WiFi.begin("Wokwi-GUEST", "", 6);
//   while (WiFi.status() != WL_CONNECTED) {
//     delay(250);
//     spinner();
//   }

//   Serial.println("");
//   Serial.println("WiFi connected");
//   Serial.print("IP address: ");
//   Serial.println(WiFi.localIP());

//   LCD.clear();
//   LCD.setCursor(0, 0);
//   LCD.println("Online");
//   LCD.setCursor(0, 1);
//   LCD.println("Updating time...");

//   setenv("TZ", "Asia/Kolkata", 1);
//   tzset();
//   configTime(UTC_OFFSET, UTC_OFFSET_DST, NTP_SERVER);
// }

// void loop() {
//   float weight = readWeight();
//   float weightKg = weight / 1000.0f;
//   float rawReading = scale.get_value(3);

//   struct tm timeinfo;
//   bool hasTime = getLocalTime(&timeinfo);

//   Serial.print("Time: ");
//   if (hasTime) {
//     Serial.printf("%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
//   } else {
//     Serial.print("--:--:--");
//   }

//   Serial.print(" | Weight: ");
//   Serial.print(weight, 2);
//   Serial.print(" g");
//   Serial.print(" | ");
//   Serial.print(weightKg, 3);
//   Serial.print(" kg");
//   Serial.print(" | Raw: ");
//   Serial.println(rawReading, 0);

//   printLocalTime(weight);
//   delay(250);
// }






// #include <Arduino.h>

// #include <HTTPClient.h>
// #include <HX711.h>
// #include <WiFi.h>

// // Replace with your Wi-Fi credentials
// const char *WIFI_SSID = "Wokwi-GUEST";
// const char *WIFI_PASSWORD = "";

// // Replace with your backend endpoint if you want to post readings
// const char *BACKEND_URL = "http://10.0.2.2:3000/reading";
// const char *ALERT_URL = "http://10.0.2.2:3000/alert";

// // ESP32 pins used for HX711
// const int LOADCELL_DOUT_PIN = 27;
// const int LOADCELL_SCK_PIN = 26;

// HX711 scale;

// const float CALIBRATION_FACTOR = 2280.0; // Adjust this after calibration
// const float EMPTY_WEIGHT_GRAMS = 40.0; // Weight of the jar lid / platform if any
// const float FULL_WEIGHT_GRAMS = 1000.0;  // Expected max weight for a 1kg jar
// const float LOW_THRESHOLD_GRAMS = 250.0; // Trigger alert when below this weight

// unsigned long lastSendMs = 0;
// unsigned long sendIntervalMs = 2UL * 1000UL; // Reduced to 2 seconds for testing
// unsigned long lastAlertMs = 0;
// const unsigned long alertCooldownMs = 2UL * 60UL * 60UL * 1000UL; // 2 hours
// bool alertSent = false;

// // Function Prototypes
// void connectWiFi();
// float readWeight();
// String makeJsonPayload(const String &jarId, float weight);
// bool postJson(const char *url, const String &payload);
// void sendReading(float weight);
// void sendAlert(float weight);

// void connectWiFi() {
//   if (WiFi.status() == WL_CONNECTED) {
//     return;
//   }

//   Serial.print("Connecting to Wi-Fi");
//   WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

//   unsigned long start = millis();
//   while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
//     Serial.print('.');
//     delay(500);
//   }

//   if (WiFi.status() == WL_CONNECTED) {
//     Serial.println("\nWi-Fi connected");
//     Serial.print("IP: ");
//     Serial.println(WiFi.localIP());
//   } else {
//     Serial.println("\nWi-Fi connection failed");
//   }
// }

// float readWeight() {
//   float sum = 0.0;
//   const int samples = 5;
//   for (int i = 0; i < samples; i++) {
//     if (scale.wait_ready_timeout(1000)) {
//       sum += scale.get_units(1);
//     } else {
//       Serial.println("HX711 not ready");
//     }
//     delay(50);
//   }

//   float average = sum / samples;
//   float weight = average - EMPTY_WEIGHT_GRAMS;
//   if (weight < 0) {
//     weight = 0;
//   }

//   return weight;
// }

// String makeJsonPayload(const String &jarId, float weight) {
//   String payload = "{";
//   payload += "\"jar_id\": \"" + jarId + "\",";
//   payload += "\"weight_grams\": " + String(weight, 1) + ",";
//   payload += "\"threshold_grams\": " + String(LOW_THRESHOLD_GRAMS, 1) + ",";
//   payload += "\"timestamp\": \"" + String(millis()) + "\"";
//   payload += "}";
//   return payload;
// }

// bool postJson(const char *url, const String &payload) {
//   if (WiFi.status() != WL_CONNECTED) {
//     Serial.println("Not connected to Wi-Fi, skipping POST");
//     return false;
//   }

//   HTTPClient http;
//   http.begin(url);
//   http.addHeader("Content-Type", "application/json");

//   int statusCode = http.POST(payload);
//   String response = http.getString();
//   http.end();

//   Serial.print("POST ");
//   Serial.print(url);
//   Serial.print(" -> ");
//   Serial.print(statusCode);
//   Serial.print(" response: ");
//   Serial.println(response);

//   return (statusCode >= 200 && statusCode < 300);
// }

// void sendReading(float weight) {
//   String payload = makeJsonPayload("sugar", weight);
//   postJson(BACKEND_URL, payload);
// }

// void sendAlert(float weight) {
//   if (millis() - lastAlertMs < alertCooldownMs) {
//     Serial.println("Alert cooldown active, not sending duplicate alert.");
//     return;
//   }

//   String payload = makeJsonPayload("sugar", weight);
//   if (postJson(ALERT_URL, payload)) {
//     alertSent = true;
//     lastAlertMs = millis();
//     Serial.println("Low-weight alert sent.");
//   }
// }

// void setup() {
//   Serial.begin(115200);
//   Serial.println("SmartJar firmware starting...");
//   delay(2000);

//   scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);
//   scale.set_scale(CALIBRATION_FACTOR);
//   scale.tare();

//   connectWiFi();

//   // Immediate test send to verify connection
//   float initialWeight = readWeight();
//   sendReading(initialWeight);

//   lastSendMs = millis();
// }

// void loop() {
//   float weight = readWeight();
//   bool isLow = weight < LOW_THRESHOLD_GRAMS;

//   Serial.print("Weight: ");
//   Serial.print(weight, 1);
//   Serial.print(" g  | Threshold: ");
//   Serial.print(LOW_THRESHOLD_GRAMS, 1);
//   Serial.print(" g  | Status: ");
//   Serial.println(isLow ? "LOW" : "OK");

//   if (millis() - lastSendMs >= sendIntervalMs) {
//     sendReading(weight);
//     lastSendMs = millis();
//   }

//   if (isLow && !alertSent) {
//     sendAlert(weight);
//   }

//   if (!isLow) {
//     alertSent = false;
//   }

//   delay(1000);
// }
