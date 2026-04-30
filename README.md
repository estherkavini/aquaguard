# AquaGuard

**A low-cost ESP32 IoT system for real-time water quality monitoring.**

AquaGuard is an embedded system that continuously monitors water quality at the household point of use and alerts the user when readings fall outside WHO water quality guidelines. It was built as the final project for *04-633 Embedded Systems Development* at **Carnegie Mellon University Africa**.

> **Scope:** AquaGuard assesses water quality for general household use such as cooking, washing, bathing, and cleaning. It does **not** certify water as safe for drinking, since drinking water requires advanced screening for microbiological contaminants that goes beyond what analog sensors can do.

---

## Live Resources

- **Live dashboard:** https://water-quality-monitor-6c742.web.app
- **Demo video:** https://youtu.be/msny5PWtuCw
- **Source code:** this repository

---

## Features

- Continuous monitoring of three water quality parameters: **pH, total dissolved solids (TDS), and turbidity**
- **Three independent alert channels** for redundancy:
  - Local 16x2 I²C LCD displaying live readings
  - Active buzzer with a **mute button** (silences the buzzer for 2 minutes)
  - Telegram bot notifications with intelligent throttling (30-min cooldown)
- **Firebase Realtime Database** integration with a publicly hosted web dashboard
- **WHO threshold classification** — readings flagged as Safe or Alert with the specific violating parameter named
- **Graceful degradation** — local alerts continue working even when WiFi is unavailable
- **End-to-end latency under 20 seconds** from a change in water quality to a phone notification
- **Total bill of materials under USD 40**

---

## Hardware

| Component | Model | Purpose |
|---|---|---|
| Microcontroller | ESP32-WROOM-32 | Main controller, WiFi, ADC sampling |
| TDS sensor | DFRobot SEN0244 | Total dissolved solids (ppm) |
| Turbidity sensor | DFRobot SEN0189 | Cloudiness / suspended particles (NTU) |
| pH sensor | PH-4502C with BNC probe | Acidity / alkalinity (pH) |
| LCD | 16x2 with PCF8574 I²C backpack | Local display |
| Buzzer | Active 5V buzzer module | Audible alert |
| Push button | Tactile switch | Mute the buzzer for 2 minutes |

### Pin Assignments

| Component | ESP32 Pin | Notes |
|---|---|---|
| TDS signal | GPIO 34 (ADC1_CH6) | 3.3V supply |
| Turbidity signal | GPIO 35 (ADC1_CH7) | 5V supply, 1:1 voltage divider |
| pH signal | GPIO 32 (ADC1_CH4) | Two-point software calibration |
| Buzzer | GPIO 25 | Direct GPIO drive |
| Mute button | GPIO 13 | INPUT_PULLUP, button to GND |
| LCD SDA / SCL | GPIO 21 / 22 | I²C address 0x27 |

> All analog sensors are placed on **ADC1** because ADC2 conflicts with the WiFi peripheral on the ESP32 and produces undefined readings while WiFi is active.

---

## Software Architecture

The firmware runs single-threaded on the ESP32 with three independent `millis()`-based timers in the main loop:

- **Sensor read every 5 s** — sample, calibrate, classify, dispatch alerts
- **LCD page rotation every 3 s** — cycles through pH, TDS, turbidity, and aggregate status
- **Firebase push every 15 s** — writes both `latest` (overwritten) and `history` (appended)

The mute button is polled on every loop iteration with a 300 ms software debounce.

### Calibration Models

- **TDS** — DFRobot third-order polynomial with temperature compensation (assumes 25 °C)
- **Turbidity** — empirical two-point linear model fitted from voltages measured in clean and dirty water
- **pH** — two-point linear interpolation between pH 7 (tap water, 1.48 V) and pH 4 (typical PH-4502C offset, 2.02 V)

---

## Setup

### 1. Install the libraries

In Arduino IDE go to **Tools → Manage Libraries** and install:

- `LiquidCrystal I2C` by Frank de Brabander
- `Firebase ESP Client` by Mobizt
- `UniversalTelegramBot` by Brian Lough

### 2. Configure your credentials

Open `AquaGuard_Firmware.ino` and replace the placeholder credentials at the top of the file:

```cpp
#define WIFI_SSID         "YOUR_WIFI_SSID"
#define WIFI_PASSWORD     "YOUR_WIFI_PASSWORD"

#define API_KEY           "YOUR_FIREBASE_API_KEY"
#define DATABASE_URL      "YOUR_FIREBASE_DATABASE_URL"

#define TELEGRAM_TOKEN    "YOUR_TELEGRAM_BOT_TOKEN"
#define TELEGRAM_CHAT_ID  "YOUR_TELEGRAM_CHAT_ID"
```

### 3. Set the partition scheme

The compiled sketch is approximately 1.37 MB, which exceeds the default Arduino partition. In the IDE go to:

**Tools → Partition Scheme → Huge APP (3MB No OTA / 1MB SPIFFS)**

### 4. Flash and run

Select your ESP32 board, set the COM port, click **Upload**, and open the Serial Monitor at **115200 baud** to see live sensor readings.

---

## Web Dashboard

The dashboard is a single static HTML file deployed via Firebase Hosting. It uses the Firebase JavaScript SDK to subscribe in real time to `/sensor_readings/latest` (live cards) and `/sensor_readings/history` (charts and alert history). Updates appear within ~1 second of the ESP32 writing to the database.

---

## Authors

- **Kavini Nzau** ([@estherkavini](https://github.com/estherkavini)) — pH calibration, mute button logic, web dashboard, report writing
- **Ajibade Adetona** — Telegram bot integration, LCD logic, turbidity calibration, hardware assembly

---

## License

This project is released for educational purposes. Feel free to fork and adapt for your own water quality monitoring projects.

---

## Acknowledgements

Built as the final project for **04-633 Embedded Systems Development** at Carnegie Mellon University Africa, April 2026. Thanks to our instructors and lab partners for support throughout.
