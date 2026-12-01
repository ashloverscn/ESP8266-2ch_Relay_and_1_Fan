# ESP8266 Smart Home Automation & AC Phase Dimmer Controller

A feature-rich firmware for the **ESP8266** (NodeMCU / Wemos D1 Mini) to control a dual-relay module and an AC phase-controlled fan/dimmer. It combines local physical wall switches and push-buttons, non-blocking piezo buzzer feedback, an embedded Web GUI dashboard with WebSocket updates and mDNS support, encrypted MQTTS cloud integration, SinricPro 5.0.0 smart-home support, multi-channel state echoes, and a `115200` baud **Serial Command Line Interface (CLI)** over hardware TX/RX.

---

## 🌟 Features & Detailed Description

### 1. First-Boot Auto Provisioning & EEPROM Reset
- **Description:** Detects unconfigured devices out of the box and starts setup mode automatically.
- **Mechanism:** On first boot—or whenever `EEPROM_FIRST_BOOT` (byte `10`) is not `0x5A`—the ESP8266 zeros the 496-byte configuration region (`EEPROM_CFG_START` at byte `16` to `511`), commits EEPROM, loads defaults, and enters **AP Mode** (`ESP8266-Setup-AP`, IP `192.168.4.1`). Saving settings via `/save-settings` writes `0x5A` to address `10` and reboots the device.

### 2. Manual AP Mode Trigger & Background Fallback
- **Description:** Allows entering AP setup mode on demand via command or after prolonged Wi-Fi disconnection.
- **Mechanism:** Sending the `AP_MODE` command—or remaining disconnected from Wi-Fi for `600000 ms` (10 minutes, `WIFI_AP_FALLBACK_TIMEOUT`)—calls `enterAPMode()`, switching to `WIFI_AP` (`ESP8266-Setup-AP` with password `12345678`) and serving the configuration portal at `/`.
- *Hardware Note:* `ZeroCrossPin` (`D3` / GPIO 0) uses `INPUT_PULLUP` with a `RISING` edge interrupt after startup; avoid holding GPIO 0 low during power-on boot so the bootloader is not disturbed.

### 3. Instant Multi-Channel State Echo (`broadcastState`)
- **Description:** Synchronizes device state across connected clients, MQTT subscribers, and serial logs.
- **Mechanism:** Any state change (relay toggle, dimmer step, global command, `STATUS`, or the `10000 ms` periodic timer) invokes `broadcastState()`, building a JSON payload (`POWER1`, `POWER2`, `Dimmer`), logging it via `logMessage()` (printing to `Serial` and broadcasting `console_log` JSON frames over WebSocket port `81`), and publishing to `mqtt_topic_state` when MQTT is connected.

### 4. AC Phase Angle Dimming (Fan Speed Control)
- **Description:** Regulates AC power across 10 levels (`0` to `9`) synchronized with AC zero crossings.
- **Mechanism:** `handleZeroCross()` fires on a `RISING` interrupt at `D3` (GPIO 0) and, when `triacState` is true and `dimm_value > 0`, arms hardware Timer 1 with `spd[dimm_value] * 5` ticks using the `spd[10]` delay table (`8500` us at level `0` down to `800` us at level `9`). When `onTimer1Fire()` runs, `TriacPin` (`D8` / GPIO 15) outputs a `30` us `HIGH` gate pulse (`os_delay_us(30)`) before returning `LOW`.

### 5. Dual Relay Management & Buzzer Feedback
- **Description:** Independently switches two active-LOW relay channels (`RelayPin1` on `D1` / GPIO 5 and `RelayPin2` on `D2` / GPIO 4) with audible tone cues.
- **Mechanism:** Turning a relay `ON` drives its pin `LOW` (`OFF` drives `HIGH`), writes the state to EEPROM (`EEPROM_RELAY1` / `EEPROM_RELAY2`), plays a non-blocking `2400 Hz` (`BUZZER_FREQ`) tone (`+/- 200 Hz`, `50 ms`) on `BuzzerPin` (`D7` / GPIO 13), broadcasts state, and sends a SinricPro power state event if enabled and connected.

### 6. Physical Wall Switch & Dimmer Push-Button Integration
- **Description:** Supports 4 physical inputs via the **AceButton** library (`1000 ms` long-press delay, internal pull-ups):
  - **Wall Switches 1 & 2 (`D5` / `D6`):** Pressing toggles Relay 1 or Relay 2.
  - **Dimmer Up Button (`D0`):** Short press steps up from `lastActiveSpeed` (or `1`) when off, or increments `dimm_value` up to `9`. Long press turns on to `lastActiveSpeed` when off, jumps to `9` when on and below `9`, or turns off (`0`) when already at `9`.
  - **Dimmer Down Button (`D4`):** Short press decrements `dimm_value` down to `0` when active. Long press turns on to `lastActiveSpeed` when off, jumps to `1` when `dimm_value > 1`, or turns off (`0`) when at `1` or below.

### 7. Embedded Web GUI Dashboard, WebSockets & Fast Reboot Redirection
- **Description:** Serves a single-page dashboard (`MAIN_PAGE`) and configuration page (`CONFIG_PAGE`) on port `80`, paired with a WebSocket server on port `81` and mDNS (`<hostname>.local`).
- **Mechanism:** The dashboard connects to `ws://<host>:81/`, sends JSON `{"command":"..."}` payloads, and updates relay buttons, the `0`–`9` dimmer slider, and the on-page console from incoming messages. Submitting `/save-settings` saves config to EEPROM, responds with `Settings Saved! Rebooting...`, redirects via JavaScript after `3500 ms`, and reboots with `ESP.restart()`.

### 8. Wi-Fi Auto-Reconnection & AP Portal Fallback
- **Description:** Maintains station connectivity with periodic retries and automatic fallback to AP mode.
- **Mechanism:** `checkWiFiConnection()` retries `WiFi.begin()` every `10000 ms` (`WIFI_RETRY_INTERVAL`) while disconnected. If disconnected continuously for `10` minutes (`600000 ms`), it calls `enterAPMode()` to start `ESP8266-Setup-AP` (`12345678`) with the configuration page on `/`.

### 9. Secure Cloud MQTT Integration (`MQTTS`) & SinricPro
- **Description:** Connects over TLS (`WiFiClientSecure` with `espClient.setInsecure()` and a `512`-byte `PubSubClient` buffer) to MQTT brokers and integrates with SinricPro 5.0.0.
- **Mechanism:** When `mqtt_enabled` is active and Wi-Fi is connected, `reconnectMQTT()` retries every `15000 ms` (`<mdns_hostname>-<ChipId>`), subscribes to `mqtt_topic_cmd`, and forwards commands to `handleCommand()`. When `sinric_enabled` is active, `setupSinricPro()` registers two `SinricProSwitch` relays and a `CustomRangeFan` device (`PowerStateController`, `RangeController` `0`–`9`, and `PowerLevelController`), with `flushSinricFanEvents()` pacing outbound fan events at least `1100 ms` apart.

### 10. Serial CLI & Terminal Echo
- **Description:** Serial command interpreter running at `115200` baud over `TX` (GPIO 1) and `RX` (GPIO 3) using a `512`-byte buffer and `50 ms` (`SERIAL_TIMEOUT`) frame timeout.
- **Mechanism:** Prints status/diagnostic logs and accepts commands (`POWER1 ON`, `POWER1 OFF`, `POWER2 ON`, `POWER2 OFF`, `DIMMER <0-9>`, `DIMM_UP`, `DIMM_DN`, `ALL_ON`, `ALL_OFF`, `AP_MODE`, `STATUS`).

---

## 🔌 Pin Mapping (`D0` to `D8` Layout & Serial CLI)

The firmware uses all 9 `D0`–`D8` pins while keeping hardware `TX`/`RX` available for `115200` baud serial commands and logs.

| Function | ESP8266 Pin (Silkscreen) | Underlying GPIO | Description |
| :--- | :--- | :--- | :--- |
| **Dimmer Up Button** | `D0` | GPIO 16 | Push button with internal pull-up (step up / long-press cycle) |
| **Relay 1 Output** | `D1` | GPIO 5 | Active-LOW relay 1 driver (`LOW` = ON, `HIGH` = OFF) |
| **Relay 2 Output** | `D2` | GPIO 4 | Active-LOW relay 2 driver (`LOW` = ON, `HIGH` = OFF) |
| **Zero-Cross Detect** | `D3` | GPIO 0 | ZCD interrupt input (`RISING` edge, internal pull-up) |
| **Dimmer Down Button** | `D4` | GPIO 2 | Push button with internal pull-up (step down / long-press cycle) |
| **Wall Switch 1** | `D5` | GPIO 14 | Switch input with internal pull-up (toggles Relay 1) |
| **Wall Switch 2** | `D6` | GPIO 12 | Switch input with internal pull-up (toggles Relay 2) |
| **Piezo Buzzer Output** | `D7` | GPIO 13 | Tone output (`2400 Hz` base frequency, non-blocking timer off) |
| **Triac Gate Output** | `D8` | GPIO 15 | Triac gate trigger (`30` us `HIGH` pulse on Timer 1 interrupt) |
| **Serial CLI / Debug TX** | `TX` | GPIO 1 | Hardware UART transmission (`115200` baud) |
| **Serial CLI / Debug RX** | `RX` | GPIO 3 | Hardware UART reception (`115200` baud) |

---

## 📦 Required Arduino Libraries

Ensure the following libraries are installed for the ESP8266 core:
- **`ESP8266WiFi`**, **`ESP8266WebServer`**, **`ESP8266mDNS`**, **`EEPROM`** — Built into the ESP8266 Arduino core.
- **`WebSockets`** (`WebSocketsServer.h`) — WebSocket server on port `81`.
- **`ArduinoJson`** — JSON serialization and deserialization for WebSocket, MQTT, and EEPROM storage.
- **`PubSubClient`** — MQTT client over `WiFiClientSecure`.
- **`arduino-timer`** — Periodic `10000 ms` status broadcasts and non-blocking buzzer timers.
- **`AceButton`** — Click and `1000 ms` long-press button handling.
- **`SinricPro`** (v5.0.0 with `PowerStateController`, `RangeController`, `PowerLevelController`, and `SinricProSwitch`) — Smart-home cloud integration.

---

## ⚙️ Configuration & Credentials

On initial unconfigured boot, the firmware falls back to these default values in `ESP8266-2ch_Relay_and_1_Fan.ino`:

```cpp
const char* DEFAULT_HOSTNAME = "HomeAutomationController";
const char* DEFAULT_SSID = "ash_jio_2G";
const char* DEFAULT_PASSWORD = "ThundersnO0w@,,#";

const bool  DEFAULT_MQTT_ENABLED = true;
const char* DEFAULT_MQTT_SERVER = "i11b0026.ala.eu-central-1.emqxsl.com";
const int   DEFAULT_MQTT_PORT = 8883;
const char* DEFAULT_MQTT_USER = "admin";
const char* DEFAULT_MQTT_PASS = "admin1234S";
const char* DEFAULT_MQTT_TOPIC_CMD = "home/esp8266/command";
const char* DEFAULT_MQTT_TOPIC_STATE = "home/esp8266/state";

const bool  DEFAULT_SINRIC_ENABLED = true;
const char* DEFAULT_SINRIC_APP_KEY = "167aca6d-6a18-4130-87a0-4eb35903e60b";
const char* DEFAULT_SINRIC_APP_SECRET = "fc5c8d46-ac77-4f95-86ea-a4720be13ab6-ed999d04-2a0b-4335-ba52-7112f10d2f4d";
const char* DEFAULT_SINRIC_RELAY1_ID = "6b087b4b7tg4ce9fd668ec20";
const char* DEFAULT_SINRIC_RELAY2_ID = "6b087b4b7d04ce9fd668ec20";
const char* DEFAULT_SINRIC_FAN_ID = "6b08870e7d04ce9fd669007d";
const char* DEFAULT_SINRIC_FAN_MODE = "fan";
```
