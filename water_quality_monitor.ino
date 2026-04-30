/*
 * Water Quality Monitoring System
 * ESP32-WROOM + TDS + Turbidity + pH + Buzzer + 16x2 LCD + Telegram + Mute Button
 * Pushes readings to Firebase Realtime Database
 * Sends alerts via Telegram bot
 *
 * ESD Final Project - CMU Africa
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <Firebase_ESP_Client.h>
#include <UniversalTelegramBot.h>

#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"

#define WIFI_SSID     "Pixel_3495"
#define WIFI_PASSWORD "qwerty12345"

#define API_KEY       "AIzaSyBPiveXbH-EpduRdZsFMp463yeO2F6DfqI"
#define DATABASE_URL  "https://water-quality-monitor-6c742-default-rtdb.firebaseio.com"

#define TELEGRAM_TOKEN   "8621182365:AAFS3F267ArwYXOosICdi1DS7R0kmSPiOaI"
#define TELEGRAM_CHAT_ID "746723461"

#define TDS_PIN       34
#define TURBIDITY_PIN 35
#define PH_PIN        32
#define BUZZER_PIN    25
#define MUTE_BUTTON_PIN 13

#define TDS_MAX          500.0
#define TURBIDITY_NTU_MAX 40.0
#define PH_MIN           6.5
#define PH_MAX           8.5

#define VREF             3.3
#define ADC_RESOLUTION   4095.0
#define TDS_TEMP_COMP    25.0

#define SENSOR_READ_INTERVAL    5000
#define FIREBASE_PUSH_INTERVAL  15000
#define LCD_CYCLE_INTERVAL      3000
#define TELEGRAM_COOLDOWN       1800000
#define MUTE_DURATION           120000
#define NUM_SAMPLES             30

FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

WiFiClientSecure telegramClient;
UniversalTelegramBot telegramBot(TELEGRAM_TOKEN, telegramClient);

LiquidCrystal_I2C lcd(0x27, 16, 2);

unsigned long lastSensorRead = 0;
unsigned long lastFirebasePush = 0;
unsigned long lastLCDCycle = 0;
unsigned long lastTelegramAlert = 0;
unsigned long muteUntil = 0;
unsigned long lastButtonPress = 0;
int lcdPage = 0;
bool firebaseReady = false;

float tdsValue = 0.0;
float turbidityVoltage = 0.0;
float turbidityNTU = 0.0;
float phValue = 0.0;
float phRawVoltage = 0.0;
bool alertActive = false;

float readAnalogAverage(int pin, int samples) {
  long total = 0;
  for (int i = 0; i < samples; i++) {
    total += analogRead(pin);
    delay(10);
  }
  float avgADC = (float)total / samples;
  float voltage = avgADC * VREF / ADC_RESOLUTION;
  return voltage;
}

float voltageToPPM(float voltage, float temperature) {
  float compensationCoeff = 1.0 + 0.02 * (temperature - 25.0);
  float compensatedVoltage = voltage / compensationCoeff;
  float tds = (133.42 * compensatedVoltage * compensatedVoltage * compensatedVoltage
              - 255.86 * compensatedVoltage * compensatedVoltage
              + 857.39 * compensatedVoltage) * 0.5;
  if (tds < 0) tds = 0;
  return tds;
}

float voltageToNTU(float voltage) {
  float cleanVoltage = 2.32;
  float dirtyVoltage = 1.05;
  float maxNTU = 500.0;
  float ntu = (cleanVoltage - voltage) / (cleanVoltage - dirtyVoltage) * maxNTU;
  if (ntu < 0) ntu = 0;
  if (ntu > 3000) ntu = 3000;
  return ntu;
}

float voltageToPH(float voltage) {
  float pH7Voltage = 1.48;
  float pH4Voltage = 2.02;
  float slope = (7.0 - 4.0) / (pH7Voltage - pH4Voltage);
  float ph = 7.0 + slope * (voltage - pH7Voltage);
  if (ph < 0) ph = 0;
  if (ph > 14) ph = 14;
  return ph;
}

bool checkThresholds() {
  if (tdsValue > TDS_MAX) return true;
  if (turbidityNTU > TURBIDITY_NTU_MAX) return true;
  if (phValue < PH_MIN) return true;
  if (phValue > PH_MAX) return true;
  return false;
}

bool isMuted() {
  return millis() < muteUntil;
}

void triggerBuzzer() {
  if (isMuted()) return;
  digitalWrite(BUZZER_PIN, HIGH);
  delay(200);
  digitalWrite(BUZZER_PIN, LOW);
  delay(100);
  digitalWrite(BUZZER_PIN, HIGH);
  delay(200);
  digitalWrite(BUZZER_PIN, LOW);
}

void checkMuteButton() {
  if (digitalRead(MUTE_BUTTON_PIN) == LOW) {
    unsigned long now = millis();
    if (now - lastButtonPress > 300) {
      lastButtonPress = now;
      muteUntil = now + MUTE_DURATION;

      Serial.println("Buzzer muted for 2 minutes");

      digitalWrite(BUZZER_PIN, HIGH);
      delay(50);
      digitalWrite(BUZZER_PIN, LOW);

      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Buzzer muted");
      lcd.setCursor(0, 1);
      lcd.print("for 2 minutes");
      delay(1500);
    }
  }
}

void sendTelegramAlert() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Telegram: WiFi not connected");
    return;
  }

  telegramClient.setInsecure();

  String msg = "*Water Quality Alert*\n\n";
  msg += "Current readings:\n";
  msg += "- TDS: " + String(tdsValue, 1) + " ppm";
  if (tdsValue > TDS_MAX) msg += " UNSAFE";
  msg += "\n";
  msg += "- Turbidity: " + String(turbidityNTU, 1) + " NTU";
  if (turbidityNTU > TURBIDITY_NTU_MAX) msg += " UNSAFE";
  msg += "\n";
  msg += "- pH: " + String(phValue, 2);
  if (phValue < PH_MIN || phValue > PH_MAX) msg += " UNSAFE";
  msg += "\n\n";
  msg += "Thresholds:\n";
  msg += "- TDS max: " + String(TDS_MAX, 0) + " ppm\n";
  msg += "- Turbidity max: " + String(TURBIDITY_NTU_MAX, 0) + " NTU\n";
  msg += "- pH range: " + String(PH_MIN, 1) + " - " + String(PH_MAX, 1);

  Serial.println("Telegram: sending alert...");
  bool sent = telegramBot.sendMessage(TELEGRAM_CHAT_ID, msg, "Markdown");
  Serial.println(sent ? "Telegram: alert sent OK" : "Telegram: send FAILED");
}

void sendTelegramAllClear() {
  if (WiFi.status() != WL_CONNECTED) return;

  telegramClient.setInsecure();

  String msg = "*All Clear*\n\n";
  msg += "Water quality has returned to safe levels.\n\n";
  msg += "Current readings:\n";
  msg += "- TDS: " + String(tdsValue, 1) + " ppm\n";
  msg += "- Turbidity: " + String(turbidityNTU, 1) + " NTU\n";
  msg += "- pH: " + String(phValue, 2);

  Serial.println("Telegram: sending all-clear...");
  bool sent = telegramBot.sendMessage(TELEGRAM_CHAT_ID, msg, "Markdown");
  Serial.println(sent ? "Telegram: all-clear sent OK" : "Telegram: all-clear FAILED");
}

void sendTelegramStartup() {
  if (WiFi.status() != WL_CONNECTED) return;
  telegramClient.setInsecure();
  String msg = "*Water Quality Monitor Online*\nSystem booted and monitoring.";
  telegramBot.sendMessage(TELEGRAM_CHAT_ID, msg, "Markdown");
  Serial.println("Telegram: startup message sent");
}

void updateLCD() {
  lcd.clear();
  switch (lcdPage % 4) {
    case 0:
      lcd.setCursor(0, 0);
      lcd.print("pH: ");
      lcd.print(phValue, 2);
      lcd.setCursor(0, 1);
      if (phValue >= PH_MIN && phValue <= PH_MAX) {
        lcd.print("Status: SAFE");
      } else {
        lcd.print("Status: ALERT!");
      }
      break;
    case 1:
      lcd.setCursor(0, 0);
      lcd.print("TDS: ");
      lcd.print(tdsValue, 0);
      lcd.print(" ppm");
      lcd.setCursor(0, 1);
      if (tdsValue <= TDS_MAX) {
        lcd.print("Status: SAFE");
      } else {
        lcd.print("Status: ALERT!");
      }
      break;
    case 2:
      lcd.setCursor(0, 0);
      lcd.print("Turb: ");
      lcd.print(turbidityNTU, 1);
      lcd.print(" NTU");
      lcd.setCursor(0, 1);
      if (turbidityNTU <= TURBIDITY_NTU_MAX) {
        lcd.print("Status: SAFE");
      } else {
        lcd.print("Status: ALERT!");
      }
      break;
    case 3:
      lcd.setCursor(0, 0);
      lcd.print("Water Quality");
      lcd.setCursor(0, 1);
      if (!alertActive) {
        lcd.print(">> ALL SAFE <<");
      } else if (isMuted()) {
        lcd.print(">> ALERT MUTED");
      } else {
        lcd.print(">> ALERT!! <<");
      }
      break;
  }
}

void connectWiFi() {
  Serial.print("Connecting to WiFi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println();
    Serial.print("Connected! IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println();
    Serial.println("WiFi connection failed - running in offline mode");
  }
}

void setupFirebase() {
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  if (Firebase.signUp(&config, &auth, "", "")) {
    Serial.println("Firebase sign-up OK");
    firebaseReady = true;
  } else {
    Serial.printf("Firebase sign-up failed: %s\n", config.signer.signupError.message.c_str());
  }
  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectNetwork(true);
}

void pushToFirebase() {
  if (!firebaseReady || WiFi.status() != WL_CONNECTED) return;

  FirebaseJson latestJson;
  latestJson.set("tds", tdsValue);
  latestJson.set("turbidity_voltage", turbidityVoltage);
  latestJson.set("turbidity_ntu", turbidityNTU);
  latestJson.set("ph", phValue);
  latestJson.set("alert", alertActive);
  latestJson.set("timestamp/.sv", "timestamp");

  if (Firebase.RTDB.setJSON(&fbdo, "/sensor_readings/latest", &latestJson)) {
    Serial.println("Firebase: latest updated");
  } else {
    Serial.print("Firebase error: ");
    Serial.println(fbdo.errorReason());
  }

  FirebaseJson historyJson;
  historyJson.set("tds", tdsValue);
  historyJson.set("turbidity_voltage", turbidityVoltage);
  historyJson.set("turbidity_ntu", turbidityNTU);
  historyJson.set("ph", phValue);
  historyJson.set("alert", alertActive);
  historyJson.set("timestamp/.sv", "timestamp");

  if (Firebase.RTDB.pushJSON(&fbdo, "/sensor_readings/history", &historyJson)) {
    Serial.println("Firebase: history logged");
  } else {
    Serial.print("Firebase history error: ");
    Serial.println(fbdo.errorReason());
  }
}

void setup() {
  Serial.begin(115200);
  Serial.println("\n--- Water Quality Monitor ---");

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  pinMode(MUTE_BUTTON_PIN, INPUT_PULLUP);

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Water Quality");
  lcd.setCursor(0, 1);
  lcd.print("Initializing...");

  connectWiFi();
  telegramClient.setInsecure();

  if (WiFi.status() == WL_CONNECTED) {
    setupFirebase();
    sendTelegramStartup();
  }

  digitalWrite(BUZZER_PIN, HIGH);
  delay(100);
  digitalWrite(BUZZER_PIN, LOW);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("System Ready");

  Serial.println("System ready.\n");
  delay(1500);
}

void loop() {
  unsigned long now = millis();
  static bool wasAlertingTelegram = false;

  checkMuteButton();

  if (now - lastSensorRead >= SENSOR_READ_INTERVAL) {
    lastSensorRead = now;

    float tdsVoltage = readAnalogAverage(TDS_PIN, NUM_SAMPLES);
    tdsValue = voltageToPPM(tdsVoltage, TDS_TEMP_COMP);

    turbidityVoltage = readAnalogAverage(TURBIDITY_PIN, NUM_SAMPLES) * 2.0;
    turbidityNTU = voltageToNTU(turbidityVoltage);

    phRawVoltage = readAnalogAverage(PH_PIN, NUM_SAMPLES);
    phValue = voltageToPH(phRawVoltage);

    alertActive = checkThresholds();

    if (alertActive) {
      triggerBuzzer();

      bool freshAlert = !wasAlertingTelegram;
      bool cooldownPassed = (now - lastTelegramAlert) >= TELEGRAM_COOLDOWN;

      if (freshAlert || cooldownPassed) {
        sendTelegramAlert();
        lastTelegramAlert = now;
      }
      wasAlertingTelegram = true;
    } else {
      if (wasAlertingTelegram) {
        sendTelegramAllClear();
      }
      wasAlertingTelegram = false;
    }

    Serial.println("--- Sensor Readings ---");
    Serial.printf("TDS:        %.1f ppm (voltage: %.3fV)\n", tdsValue, tdsVoltage);
    Serial.printf("Turbidity:  %.1f NTU (voltage: %.3fV)\n", turbidityNTU, turbidityVoltage);
    Serial.printf("pH:         %.2f (raw voltage: %.3fV)\n", phValue, phRawVoltage);
    Serial.printf("Alert:      %s  Muted: %s\n", alertActive ? "YES" : "no", isMuted() ? "YES" : "no");
    Serial.println();
  }

  if (now - lastLCDCycle >= LCD_CYCLE_INTERVAL) {
    lastLCDCycle = now;
    lcdPage++;
    updateLCD();
  }

  if (now - lastFirebasePush >= FIREBASE_PUSH_INTERVAL) {
    lastFirebasePush = now;
    pushToFirebase();
  }
}