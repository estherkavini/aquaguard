/*
 * ---------------------------------------------------------------------------
 * Water Quality Monitoring System
 * ---------------------------------------------------------------------------
 * Hardware: ESP32-WROOM + TDS Sensor + Turbidity Sensor + pH Sensor
 *           + Active Buzzer + 16x2 I2C LCD + Mute Push Button
 *
 * Features:
 *   - Continuously samples three water quality parameters (TDS, turbidity, pH)
 *   - Displays readings on a 16x2 LCD (cycles through pages every few seconds)
 *   - Pushes live readings + history log to Firebase Realtime Database
 *   - Sends Telegram alerts when any parameter crosses a safety threshold
 *   - Buzzer sounds on alert; user can mute it for 2 minutes via a button
 *
 * ESD Final Project - CMU Africa
 * ---------------------------------------------------------------------------
 */

// ----- Library Includes ------------------------------------------------------
#include <WiFi.h>                       // ESP32 Wi-Fi stack
#include <WiFiClientSecure.h>           // TLS client (needed for Telegram HTTPS)
#include <Wire.h>                       // I2C bus driver (for the LCD)
#include <LiquidCrystal_I2C.h>          // 16x2 LCD over I2C
#include <Firebase_ESP_Client.h>        // Firebase Realtime Database client
#include <UniversalTelegramBot.h>       // Telegram Bot API wrapper

// Helper headers shipped with the Firebase library
#include "addons/TokenHelper.h"         // Prints auth token status to Serial
#include "addons/RTDBHelper.h"          // Helper macros/utilities for RTDB

// ----- Wi-Fi Credentials -----------------------------------------------------
#define WIFI_SSID     "Pixel_3495"
#define WIFI_PASSWORD "qwerty12345"

// ----- Firebase Project Credentials ------------------------------------------
// API_KEY: Web API key from Firebase project settings
// DATABASE_URL: Realtime Database URL (NOT Firestore)
#define API_KEY       "AIzaSyBPiveXbH-EpduRdZsFMp463yeO2F6DfqI"
#define DATABASE_URL  "https://water-quality-monitor-6c742-default-rtdb.firebaseio.com"

// ----- Telegram Bot Credentials ----------------------------------------------
// TELEGRAM_TOKEN: Bot token from @BotFather
// TELEGRAM_CHAT_ID: ID of the chat/user that will receive alerts
#define TELEGRAM_TOKEN   "8621182365:AAFS3F267ArwYXOosICdi1DS7R0kmSPiOaI"
#define TELEGRAM_CHAT_ID "746723461"

// ----- GPIO Pin Assignments --------------------------------------------------
// ESP32 ADC1 pins are used for analog sensors so they keep working with Wi-Fi on.
#define TDS_PIN         34   // TDS sensor analog output (input-only pin)
#define TURBIDITY_PIN   35   // Turbidity sensor analog output (input-only pin)
#define PH_PIN          32   // pH sensor analog output
#define BUZZER_PIN      25   // Active buzzer (HIGH = on)
#define MUTE_BUTTON_PIN 13   // Push button to mute the buzzer (uses internal pull-up)

// ----- Safety Thresholds (WHO / drinking-water guidance) ---------------------
// If any reading falls outside these bounds the system raises an alert.
#define TDS_MAX           500.0   // Max acceptable Total Dissolved Solids in ppm
#define TURBIDITY_NTU_MAX 40.0    // Max acceptable turbidity in NTU
#define PH_MIN            6.5     // Lower pH bound (acidic side)
#define PH_MAX            8.5     // Upper pH bound (alkaline side)

// ----- ADC / Sensor Calibration Constants ------------------------------------
#define VREF           3.3      // ESP32 ADC reference voltage (volts)
#define ADC_RESOLUTION 4095.0   // 12-bit ADC: max raw count = 4095
#define TDS_TEMP_COMP  25.0     // Assumed water temperature for TDS compensation (°C)
                                // (Not measured; using a fixed value as a simplification.)

// ----- Timing Intervals (all in milliseconds) --------------------------------
#define SENSOR_READ_INTERVAL    5000      // Sample sensors every 5 s
#define FIREBASE_PUSH_INTERVAL  15000     // Push to Firebase every 15 s
#define LCD_CYCLE_INTERVAL      3000      // Flip LCD page every 3 s
#define TELEGRAM_COOLDOWN       1800000   // 30 min between repeat alerts
#define MUTE_DURATION           120000    // Mute buzzer for 2 min when button pressed
#define NUM_SAMPLES             30        // Samples per analog read (for averaging)

// ----- Firebase Globals ------------------------------------------------------
FirebaseData   fbdo;     // Holds Firebase request/response data
FirebaseAuth   auth;     // Authentication object (anonymous sign-in here)
FirebaseConfig config;   // Configuration (API key, DB URL, etc.)

// ----- Telegram Globals ------------------------------------------------------
WiFiClientSecure   telegramClient;                            // TLS client used by the bot
UniversalTelegramBot telegramBot(TELEGRAM_TOKEN, telegramClient);

// ----- LCD Object ------------------------------------------------------------
// I2C address 0x27 is typical for PCF8574-based 16x2 LCD backpacks.
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ----- State Variables (timers & flags) --------------------------------------
unsigned long lastSensorRead    = 0;   // Last time sensors were sampled
unsigned long lastFirebasePush  = 0;   // Last time data was pushed to Firebase
unsigned long lastLCDCycle      = 0;   // Last time LCD page was flipped
unsigned long lastTelegramAlert = 0;   // Last time a Telegram alert was sent
unsigned long muteUntil         = 0;   // Timestamp until which buzzer is muted
unsigned long lastButtonPress   = 0;   // For software debouncing of the mute button
int  lcdPage      = 0;                 // Current LCD page index (0..3)
bool firebaseReady = false;            // True once Firebase sign-up succeeds

// ----- Latest Sensor Readings ------------------------------------------------
float tdsValue         = 0.0;   // TDS in ppm
float turbidityVoltage = 0.0;   // Raw turbidity sensor voltage (post-scaling)
float turbidityNTU     = 0.0;   // Turbidity in NTU
float phValue          = 0.0;   // pH (0..14)
float phRawVoltage     = 0.0;   // Raw pH sensor voltage (for debugging)
bool  alertActive      = false; // True when any threshold is violated


// ---------------------------------------------------------------------------
// SENSOR READING HELPERS
// ---------------------------------------------------------------------------

/*
 * Read an analog pin many times and return the AVERAGE voltage.
 * Averaging smooths out ADC noise that's typical on the ESP32.
 *   pin     - GPIO to read
 *   samples - how many readings to average
 * Returns the average voltage in volts.
 */
float readAnalogAverage(int pin, int samples) {
  long total = 0;
  for (int i = 0; i < samples; i++) {
    total += analogRead(pin);   // 0..4095 raw count
    delay(10);                  // Small delay so samples aren't all from one instant
  }
  float avgADC = (float)total / samples;
  float voltage = avgADC * VREF / ADC_RESOLUTION;  // Convert raw count -> volts
  return voltage;
}

/*
 * Convert TDS sensor voltage to TDS concentration in ppm.
 * Uses the polynomial provided by the DFRobot Gravity TDS sensor datasheet,
 * with a linear temperature compensation factor.
 */
float voltageToPPM(float voltage, float temperature) {
  // Compensation: conductivity rises ~2% per °C above 25°C.
  float compensationCoeff = 1.0 + 0.02 * (temperature - 25.0);
  float compensatedVoltage = voltage / compensationCoeff;

  // Datasheet cubic fit, then *0.5 because TDS ≈ 0.5 * EC for typical water.
  float tds = (133.42 * compensatedVoltage * compensatedVoltage * compensatedVoltage
             - 255.86 * compensatedVoltage * compensatedVoltage
             + 857.39 * compensatedVoltage) * 0.5;

  if (tds < 0) tds = 0;   // Clamp negative values that can come out of the curve fit
  return tds;
}

/*
 * Convert turbidity sensor voltage to NTU using a simple linear interpolation
 * between two empirically-measured points:
 *   - cleanVoltage: voltage seen in clear water
 *   - dirtyVoltage: voltage seen in very turbid water
 * Cleaner water -> higher voltage, so NTU rises as voltage drops.
 */
float voltageToNTU(float voltage) {
  float cleanVoltage = 2.32;   // Calibrated in clean water
  float dirtyVoltage = 1.05;   // Calibrated in dirty water
  float maxNTU = 500.0;        // NTU value assigned to dirtyVoltage

  float ntu = (cleanVoltage - voltage) / (cleanVoltage - dirtyVoltage) * maxNTU;

  // Clamp to a sensible range (negative = cleaner than calibration; cap at 3000)
  if (ntu < 0) ntu = 0;
  if (ntu > 3000) ntu = 3000;
  return ntu;
}

/*
 * Convert pH probe voltage to pH using a 2-point linear calibration:
 *   - pH 7.0 buffer -> pH7Voltage
 *   - pH 4.0 buffer -> pH4Voltage
 * Slope is computed from those two points; the rest is point-slope form.
 */
float voltageToPH(float voltage) {
  float pH7Voltage = 1.48;   // Voltage measured in pH 7 buffer
  float pH4Voltage = 2.02;   // Voltage measured in pH 4 buffer

  float slope = (7.0 - 4.0) / (pH7Voltage - pH4Voltage);
  float ph = 7.0 + slope * (voltage - pH7Voltage);

  // pH must lie in [0, 14]
  if (ph < 0) ph = 0;
  if (ph > 14) ph = 14;
  return ph;
}


// ---------------------------------------------------------------------------
// ALERT / OUTPUT HELPERS
// ---------------------------------------------------------------------------

/*
 * Returns true if ANY parameter is outside its safe range.
 * Used to drive the buzzer, the LCD status line, and Telegram alerts.
 */
bool checkThresholds() {
  if (tdsValue       > TDS_MAX)           return true;
  if (turbidityNTU   > TURBIDITY_NTU_MAX) return true;
  if (phValue        < PH_MIN)            return true;
  if (phValue        > PH_MAX)            return true;
  return false;
}

/* Returns true while the buzzer is currently muted by user request. */
bool isMuted() {
  return millis() < muteUntil;
}

/*
 * Sound the buzzer in a short two-beep pattern.
 * Skipped entirely if the user has muted the system.
 * NOTE: Uses delay() so it briefly blocks the main loop (~500 ms).
 */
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

/*
 * Poll the mute button on every loop iteration.
 * Button is wired between GPIO and GND with INPUT_PULLUP, so LOW = pressed.
 * A 300 ms cooldown between presses provides simple debouncing.
 * On a valid press: extend muteUntil, give a quick audible "click"
 * confirmation, and show a message on the LCD.
 */
void checkMuteButton() {
  if (digitalRead(MUTE_BUTTON_PIN) == LOW) {
    unsigned long now = millis();
    if (now - lastButtonPress > 300) {       // Debounce window
      lastButtonPress = now;
      muteUntil = now + MUTE_DURATION;       // Mute for 2 minutes from now

      Serial.println("Buzzer muted for 2 minutes");

      // Tiny acknowledgment beep so the user knows the press registered
      digitalWrite(BUZZER_PIN, HIGH);
      delay(50);
      digitalWrite(BUZZER_PIN, LOW);

      // Tell the user on the LCD as well
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Buzzer muted");
      lcd.setCursor(0, 1);
      lcd.print("for 2 minutes");
      delay(1500);
    }
  }
}


// ---------------------------------------------------------------------------
// TELEGRAM NOTIFICATIONS
// ---------------------------------------------------------------------------

/*
 * Build and send a Markdown-formatted alert message containing the latest
 * readings and the configured thresholds. Aborts silently if Wi-Fi is down.
 */
void sendTelegramAlert() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Telegram: WiFi not connected");
    return;
  }

  // setInsecure() skips TLS cert validation. It's simple and works, but a
  // production system should pin a root CA instead.
  telegramClient.setInsecure();

  // Compose the message piece by piece. Each value gets an "UNSAFE" tag if
  // it is the one violating its threshold, so the recipient sees at a
  // glance which parameter caused the alert.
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

/*
 * Sent once when ALL parameters return to safe levels after an alert,
 * so the recipient knows the situation has resolved.
 */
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

/*
 * One-shot startup notification — useful for confirming the device booted
 * after a power outage or reflash.
 */
void sendTelegramStartup() {
  if (WiFi.status() != WL_CONNECTED) return;
  telegramClient.setInsecure();
  String msg = "*Water Quality Monitor Online*\nSystem booted and monitoring.";
  telegramBot.sendMessage(TELEGRAM_CHAT_ID, msg, "Markdown");
  Serial.println("Telegram: startup message sent");
}


// ---------------------------------------------------------------------------
// LCD DISPLAY
// ---------------------------------------------------------------------------

/*
 * Refresh the LCD with the current page's content.
 * The page index is incremented in loop() every LCD_CYCLE_INTERVAL ms,
 * so the display rotates automatically through 4 views:
 *   0: pH         + safe/alert
 *   1: TDS (ppm)  + safe/alert
 *   2: Turbidity  + safe/alert
 *   3: Overall system status
 */
void updateLCD() {
  lcd.clear();
  switch (lcdPage % 4) {
    case 0:  // pH page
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

    case 1:  // TDS page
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

    case 2:  // Turbidity page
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

    case 3:  // Overall status page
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


// ---------------------------------------------------------------------------
// NETWORKING / FIREBASE
// ---------------------------------------------------------------------------

/*
 * Try to associate with the configured Wi-Fi network. Gives up after ~15 s
 * (30 attempts x 500 ms) and falls back to "offline mode" - sensors and LCD
 * still work, but no Firebase or Telegram traffic until next boot.
 */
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

/*
 * Configure and initialize the Firebase RTDB client.
 * Uses anonymous sign-up (empty email/password) — fine for a class demo,
 * but in production you'd want proper auth + database security rules.
 */
void setupFirebase() {
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;

  // Anonymous sign-up: creates a new anonymous user on first boot.
  if (Firebase.signUp(&config, &auth, "", "")) {
    Serial.println("Firebase sign-up OK");
    firebaseReady = true;
  } else {
    Serial.printf("Firebase sign-up failed: %s\n", config.signer.signupError.message.c_str());
  }

  config.token_status_callback = tokenStatusCallback; // From TokenHelper.h
  Firebase.begin(&config, &auth);
  Firebase.reconnectNetwork(true);                    // Auto-reconnect on Wi-Fi drop
}

/*
 * Push the latest readings to Firebase in two places:
 *   /sensor_readings/latest  -> overwritten each time (current snapshot)
 *   /sensor_readings/history -> appended to (time-series log via push())
 *
 * The "timestamp/.sv": "timestamp" trick asks Firebase to fill in the
 * server-side timestamp, so devices with bad clocks still get correct times.
 */
void pushToFirebase() {
  if (!firebaseReady || WiFi.status() != WL_CONNECTED) return;

  // -- Build the "latest" snapshot --
  FirebaseJson latestJson;
  latestJson.set("tds", tdsValue);
  latestJson.set("turbidity_voltage", turbidityVoltage);
  latestJson.set("turbidity_ntu", turbidityNTU);
  latestJson.set("ph", phValue);
  latestJson.set("alert", alertActive);
  latestJson.set("timestamp/.sv", "timestamp");  // Server-side timestamp

  if (Firebase.RTDB.setJSON(&fbdo, "/sensor_readings/latest", &latestJson)) {
    Serial.println("Firebase: latest updated");
  } else {
    Serial.print("Firebase error: ");
    Serial.println(fbdo.errorReason());
  }

  // -- Append a history entry --
  FirebaseJson historyJson;
  historyJson.set("tds", tdsValue);
  historyJson.set("turbidity_voltage", turbidityVoltage);
  historyJson.set("turbidity_ntu", turbidityNTU);
  historyJson.set("ph", phValue);
  historyJson.set("alert", alertActive);
  historyJson.set("timestamp/.sv", "timestamp");

  // pushJSON generates a unique key, so each call adds a new history record.
  if (Firebase.RTDB.pushJSON(&fbdo, "/sensor_readings/history", &historyJson)) {
    Serial.println("Firebase: history logged");
  } else {
    Serial.print("Firebase history error: ");
    Serial.println(fbdo.errorReason());
  }
}


// ---------------------------------------------------------------------------
// SETUP - runs once at boot
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Serial.println("\n--- Water Quality Monitor ---");

  // Configure GPIO directions
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);              // Make sure buzzer is off at boot
  pinMode(MUTE_BUTTON_PIN, INPUT_PULLUP);     // Button is active-LOW

  // Configure ADC: 12-bit resolution and 11dB attenuation
  // (11dB allows the ADC to read up to ~3.3V; default is much lower).
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  // I2C bus for the LCD on default ESP32 pins (SDA=21, SCL=22)
  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Water Quality");
  lcd.setCursor(0, 1);
  lcd.print("Initializing...");

  // Bring up Wi-Fi, then cloud services if Wi-Fi succeeded
  connectWiFi();
  telegramClient.setInsecure();   // Skip TLS validation for Telegram

  if (WiFi.status() == WL_CONNECTED) {
    setupFirebase();
    sendTelegramStartup();        // Notify operator that the device is alive
  }

  // Single short beep so the user can hear that boot finished
  digitalWrite(BUZZER_PIN, HIGH);
  delay(100);
  digitalWrite(BUZZER_PIN, LOW);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("System Ready");

  Serial.println("System ready.\n");
  delay(1500);
}


// ---------------------------------------------------------------------------
// MAIN LOOP - runs forever
// ---------------------------------------------------------------------------
//
// The loop is non-blocking: it checks "is it time to do X?" using millis()
// timestamps rather than calling delay(). This lets the mute button stay
// responsive while sensors, LCD, and Firebase all run on their own schedules.
// ---------------------------------------------------------------------------
void loop() {
  unsigned long now = millis();

  // Tracks the previous alert state across loop iterations so we can detect
  // edges: "just became alerting" vs "just returned to safe".
  static bool wasAlertingTelegram = false;

  // Check the mute button on every iteration so it feels instant.
  checkMuteButton();

  // ---------------------------------------------------------------------------
  // 1) Sensor sampling (every SENSOR_READ_INTERVAL ms)
  // ---------------------------------------------------------------------------
  if (now - lastSensorRead >= SENSOR_READ_INTERVAL) {
    lastSensorRead = now;

    // -- TDS --
    float tdsVoltage = readAnalogAverage(TDS_PIN, NUM_SAMPLES);
    tdsValue = voltageToPPM(tdsVoltage, TDS_TEMP_COMP);

    // -- Turbidity --
    // Multiplied by 2.0 to undo a hardware voltage divider on the sensor
    // module (its raw output exceeds the ESP32's 3.3V ADC range).
    turbidityVoltage = readAnalogAverage(TURBIDITY_PIN, NUM_SAMPLES) * 2.0;
    turbidityNTU = voltageToNTU(turbidityVoltage);

    // -- pH --
    phRawVoltage = readAnalogAverage(PH_PIN, NUM_SAMPLES);
    phValue = voltageToPH(phRawVoltage);

    // Re-evaluate overall safety state
    alertActive = checkThresholds();

    // -----------------------------------------------------------------------
    // Alerting logic:
    //   - On every reading while in alert: sound the buzzer (unless muted).
    //   - Send a Telegram alert when entering an alert state ("fresh alert"),
    //     or every 30 minutes while still in alert (cooldown reached).
    //   - When exiting an alert state, send an "all clear" once.
    // -----------------------------------------------------------------------
    if (alertActive) {
      triggerBuzzer();

      bool freshAlert    = !wasAlertingTelegram;
      bool cooldownPassed = (now - lastTelegramAlert) >= TELEGRAM_COOLDOWN;

      if (freshAlert || cooldownPassed) {
        sendTelegramAlert();
        lastTelegramAlert = now;
      }
      wasAlertingTelegram = true;
    } else {
      if (wasAlertingTelegram) {
        sendTelegramAllClear();   // Edge: alert -> safe
      }
      wasAlertingTelegram = false;
    }

    // Debug dump to Serial Monitor
    Serial.println("--- Sensor Readings ---");
    Serial.printf("TDS:        %.1f ppm (voltage: %.3fV)\n", tdsValue, tdsVoltage);
    Serial.printf("Turbidity:  %.1f NTU (voltage: %.3fV)\n", turbidityNTU, turbidityVoltage);
    Serial.printf("pH:         %.2f (raw voltage: %.3fV)\n", phValue, phRawVoltage);
    Serial.printf("Alert:      %s  Muted: %s\n",
                  alertActive ? "YES" : "no",
                  isMuted()    ? "YES" : "no");
    Serial.println();
  }

  // ---------------------------------------------------------------------------
  // 2) LCD page rotation (every LCD_CYCLE_INTERVAL ms)
  // ---------------------------------------------------------------------------
  if (now - lastLCDCycle >= LCD_CYCLE_INTERVAL) {
    lastLCDCycle = now;
    lcdPage++;       // updateLCD() does (lcdPage % 4) so this can grow forever
    updateLCD();
  }

  // ---------------------------------------------------------------------------
  // 3) Periodic Firebase upload (every FIREBASE_PUSH_INTERVAL ms)
  // ---------------------------------------------------------------------------
  if (now - lastFirebasePush >= FIREBASE_PUSH_INTERVAL) {
    lastFirebasePush = now;
    pushToFirebase();
  }
}
