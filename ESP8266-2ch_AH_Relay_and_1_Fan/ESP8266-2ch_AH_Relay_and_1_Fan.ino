// #define ENABLE_DEBUG
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <EEPROM.h>
#include <arduino-timer.h>
#include <AceButton.h>

using namespace ace_button;

// --- Default Fallback Credentials & Hostname ---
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

const char* DEFAULT_WEB_USER = "admin";
const char* DEFAULT_WEB_PASS = "admin1234S";

// --- Runtime Configuration Variables ---
String mdns_hostname;
String stored_ssid;
String stored_password;
bool mqtt_enabled;
String mqtt_server;
int mqtt_port;
String mqtt_user;
String mqtt_pass;
String mqtt_topic_cmd;
String mqtt_topic_state;
String stored_web_user;
String stored_web_pass;

// --- Controller State (2 Relays + Fan Dimmer 0..9) ---
bool relayStates[2] = {false, false};
uint8_t dimm_value = 0;      // 0 to 9
uint8_t lastActiveSpeed = 9; // Remembered non-zero speed (1 to 9)
volatile bool triacState = false;

// 10 stages (0 to 9) mapped to microsecond delays from Zero Cross
const uint16_t spd[10] = {
    8500, // Stage 0: Lowest Speed (~8.5ms delay)
    7700, // Stage 1
    6900, // Stage 2
    6100, // Stage 3
    5300, // Stage 4
    4500, // Stage 5
    3700, // Stage 6
    2900, // Stage 7
    2100, // Stage 8
    800   // Stage 9: Highest Speed (~0.8ms delay)
};

auto timer = timer_create_default();

// --- ESP8266 Pin Definitions (2 Relays, 2 Switches, Dimmer, Zero-Cross, Buzzer, Triac) ---
#define RelayPin1      5   // D1 - Relay Out 1 (Active-HIGH)
#define RelayPin2      4   // D2 - Relay Out 2 (Active-HIGH)

#define SwitchPin1     14  // D5 - Wall Switch for Relay 1
#define SwitchPin2     12  // D6 - Wall Switch for Relay 2

#define DimmerDownPin  13  // D7 - Dimmer Step Down Button
#define DimmerUpPin    3   // RX - Dimmer Step Up Button
#define ZeroCrossPin   2   // D4 - Zero Cross Detect
#define BuzzerPin      16  // D0 - Piezo Buzzer Output
#define TriacPin       15  // D8 - Triac Gate Output

#define BUZZER_FREQ    2400

// --- EEPROM Layout (1024 bytes) ---
#define EEPROM_TOTAL_SIZE        1024
#define EEPROM_RELAY1            0
#define EEPROM_RELAY2            1
#define EEPROM_DIMMER            7
#define EEPROM_TRIAC_STATE       8
#define EEPROM_LAST_ACTIVE_DIMM  9  // Remembered non-zero speed (1..9)
#define EEPROM_FIRST_BOOT        10 // 0x5A = configured
#define EEPROM_CFG_START         16
#define EEPROM_CFG_SIZE          1008

#define DIMMER_MIN 0
#define DIMMER_MAX 9

// --- AceButton Instances ---
AceButton buttonRelay1;
AceButton buttonRelay2;
AceButton buttonDimDown;
AceButton buttonDimUp;

// --- Web Server, WebSocket & MQTT ---
ESP8266WebServer server(80);
WebSocketsServer webSocket(81);
WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

// --- WebSocket Authentication State Tracking ---
bool wsAuthenticated[10] = {false};

// --- Serial Buffering State ---
String serialBuffer = "";
unsigned long lastCharTime = 0;
const unsigned long SERIAL_TIMEOUT = 50;

// --- Wi-Fi Reconnection & AP Fallback State ---
bool mdnsStarted = false;
unsigned long lastWiFiCheckTime = 0;
const unsigned long WIFI_RETRY_INTERVAL = 10000;
unsigned long wifiDisconnectedStartTime = 0;
const unsigned long WIFI_AP_FALLBACK_TIMEOUT = 600000; // 10 minutes
bool apModeActive = false;

// --- GPIO 0 Button Press States (3s AP Mode & 10s Factory Reset) ---
const int CONFIG_BUTTON_PIN = 0;
unsigned long buttonPressStartTime = 0;
bool buttonStateLast = HIGH;
const unsigned long LONG_PRESS_DURATION = 3000;       // 3 seconds for AP Mode
const unsigned long VERY_LONG_PRESS_DURATION = 10000; // 10 seconds for Factory Reset
bool apTriggered = false;
bool factoryResetTriggered = false;

// Forward declarations
void loadConfig();
void saveConfig(String host, String ssid, String pass, bool mEn, String srv, int prt, String usr, String pwd, String tCmd, String tState, String wUser, String wPass);
void setupMDNS();
void handleCommand(String cmd);
void reconnectMQTT();
void callbackMQTT(char* topic, byte* payload, unsigned int length);
void logMessage(String msg);
void broadcastState();
void checkWiFiConnection();
void checkButton();
void enterAPMode();
void performFactoryReset();
void setupOTARoutes(bool requireAuth);
void setRelayState(int relay, bool turnOn);
void relayToggle(int relay);
void setDimmerLevel(uint8_t val);
void triacOn();
void triacOff();
void dimm_Up();
void dimm_Dn();
void handleDimUpLongPress();
void handleDimDownLongPress();
void beepBuzzer(uint16_t freq, unsigned long durationMs);
bool stopBuzzerTask(void*);
void eepromState();
bool sendPeriodicStatus(void*);
void handleButtonEvent(AceButton* button, uint8_t eventType, uint8_t buttonState);
void webSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length);

// --- Non-Blocking Buzzer Feedback ---
bool stopBuzzerTask(void*) {
    noTone(BuzzerPin);
    digitalWrite(BuzzerPin, LOW);
    return false;
}

void beepBuzzer(uint16_t freq, unsigned long durationMs) {
    tone(BuzzerPin, freq);
    timer.in(durationMs, stopBuzzerTask);
}

// --- Phase Control: ESP8266 Timer1 Callback (Fires Triac Pulse) ---
// With TIM_DIV16 (80 MHz / 16 = 5 MHz -> 0.2 us per tick), 1 us = 5 ticks
void IRAM_ATTR onTimer1Fire() {
    digitalWrite(TriacPin, HIGH);
    delayMicroseconds(30);
    digitalWrite(TriacPin, LOW);
}

// --- Zero-Cross Interrupt (Arms ESP8266 Timer1) ---
void IRAM_ATTR handleZeroCross() {
    if (triacState && dimm_value > 0 && dimm_value <= DIMMER_MAX) {
        uint32_t ticks = (uint32_t)spd[dimm_value] * 5UL;
        timer1_write(ticks);
    }
}

// --- Main Dashboard HTML Template with WebSocket Client ---
const char MAIN_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>ESP8266 Home Automation Web Controller</title>
    <style>
        body { font-family: Arial, sans-serif; background-color: #f4f6f8; margin: 0; padding: 20px; display: flex; justify-content: center; }
        .container { width: 100%; max-width: 650px; background: #ffffff; border-radius: 8px; padding: 20px; box-shadow: 0 4px 10px rgba(0,0,0,0.1); position: relative; }
        .config-link { position: absolute; top: 20px; right: 20px; text-decoration: none; background-color: #6c757d; color: white; padding: 8px 12px; font-size: 13px; border-radius: 4px; font-weight: bold; }
        .config-link:hover { background-color: #5a6268; }
        h2 { text-align: center; margin-top: 0; color: #333; }
        .card { border: 1px solid #ddd; border-radius: 6px; padding: 15px; margin-bottom: 15px; background: #fafafa; }
        .card-title { font-weight: bold; margin-bottom: 10px; color: #555; font-size: 14px; text-transform: uppercase; }
        .row { display: flex; gap: 10px; align-items: center; flex-wrap: wrap; }
        button { padding: 10px 15px; font-size: 14px; border-radius: 4px; border: none; cursor: pointer; background-color: #007bff; color: white; transition: 0.2s; }
        button:hover { background-color: #0056b3; }
        .relay-grid { display: grid; grid-template-columns: repeat(2, 1fr); gap: 10px; }
        .relay-btn { height: 70px; font-weight: bold; background-color: #e0e0e0; color: #000; border-radius: 6px; }
        .relay-btn.on { background-color: #4CAF50; color: #fff; }
        #console { width: 100%; height: 150px; background-color: #1e1e1e; color: #00ff00; font-family: monospace; font-size: 12px; padding: 10px; box-sizing: border-box; overflow-y: scroll; border-radius: 4px; white-space: pre-wrap; }
        .flex-fill { flex: 1; }
        #connectionStatus { font-weight: bold; padding: 5px 10px; border-radius: 4px; display: inline-block; }
        .status-disconnected { background: #ffebee; color: #c62828; }
        .status-connected { background: #e8f5e9; color: #2e7d32; }
        .dimmer-val { font-weight: bold; min-width: 55px; text-align: center; font-size: 14px; }
    </style>
</head>
<body>
<div class="container">
    <a href="/config" class="config-link">⚙️ Config</a>
    <h2>ESP8266 Home Automation</h2>
    <div class="card">
        <div class="card-title">ESP8266 Status</div>
        <div id="connectionStatus" class="status-disconnected">Status: Connecting...</div>
    </div>
    <div class="card">
        <div class="card-title">Relay Controls</div>
        <div class="relay-grid">
            <button id="relay-1" class="relay-btn" onclick="toggleRelay(1)">Relay 1<br>OFF</button>
            <button id="relay-2" class="relay-btn" onclick="toggleRelay(2)">Relay 2<br>OFF</button>
        </div>
    </div>
    <div class="card">
        <div class="card-title">Fan Dimmer Control (0-9)</div>
        <div class="row">
            <button onclick="sendCommand('DIMMER 0')">MIN (0)</button>
            <button onclick="sendCommand('DIMM_DN')">Step -</button>
            <input type="range" id="dimmerSlider" class="flex-fill" min="0" max="9" value="0" oninput="onSliderPreview(this.value)" onchange="onSliderChange(this.value)">
            <span id="dimmerReadout" class="dimmer-val">Lvl: 0</span>
            <button onclick="sendCommand('DIMM_UP')">Step +</button>
            <button onclick="sendCommand('DIMMER 9')">MAX (9)</button>
        </div>
    </div>
    <div class="card">
        <div class="card-title">Global Commands & Status</div>
        <div class="row">
            <button class="flex-fill" onclick="sendCommand('ALL_ON')">ALL ON</button>
            <button class="flex-fill" onclick="sendCommand('ALL_OFF')">ALL OFF</button>
            <button class="flex-fill" onclick="sendCommand('STATUS')">Get Status</button>
        </div>
    </div>
    <div class="card">
        <div class="card-title">Web Console / Feedback</div>
        <div id="console"></div>
    </div>
</div>
<script>
    let ws;
    let relayStates = [false, false];
    let reconnectAttempts = 0;

    function initWebSocket() {
        const wsHost = window.location.hostname || 'HomeAutomationController.local';
        ws = new WebSocket('ws://' + wsHost + ':81/');

        ws.onopen = function() {
            reconnectAttempts = 0;
            updateConnectionBanner(true);
            appendConsole("Connected. Authenticating WebSocket...");
            ws.send(JSON.stringify({
                auth: {
                    user: "{{WEB_USER}}",
                    pass: "{{WEB_PASS}}"
                }
            }));
        };

        ws.onclose = function() {
            updateConnectionBanner(false);
            let timeout = Math.min(1000 * Math.pow(1.5, reconnectAttempts), 10000);
            appendConsole(`Disconnected. Reconnecting in ${Math.round(timeout/1000)}s...`);
            setTimeout(initWebSocket, timeout);
            reconnectAttempts++;
        };

        ws.onmessage = function(event) {
            try {
                const data = JSON.parse(event.data);
                if (data.type === 'console_log') {
                    appendConsole(data.message);
                } else {
                    applyStatePayload(data);
                }
            } catch (e) {
                appendConsole(event.data);
            }
        };
    }

    function applyStatePayload(data) {
        if (data.POWER1 !== undefined) updateRelayUI(1, String(data.POWER1).toUpperCase() === 'ON');
        if (data.POWER2 !== undefined) updateRelayUI(2, String(data.POWER2).toUpperCase() === 'ON');
        if (data.Dimmer !== undefined) {
            const lvl = Number(data.Dimmer);
            const slider = document.getElementById('dimmerSlider');
            const readout = document.getElementById('dimmerReadout');
            if (slider && !Number.isNaN(lvl)) slider.value = lvl;
            if (readout && !Number.isNaN(lvl)) readout.innerText = `Lvl: ${lvl}`;
        }
    }

    function updateConnectionBanner(connected) {
        const banner = document.getElementById('connectionStatus');
        if (connected) {
            banner.innerText = "Status: Connected";
            banner.className = "status-connected";
        } else {
            banner.innerText = "Status: Disconnected";
            banner.className = "status-disconnected";
        }
    }

    function toggleRelay(relayNum) {
        const nextState = !relayStates[relayNum - 1];
        sendCommand(`POWER${relayNum} ${nextState ? 'ON' : 'OFF'}`);
    }

    function onSliderPreview(val) {
        const readout = document.getElementById('dimmerReadout');
        if (readout) readout.innerText = `Lvl: ${val}`;
    }

    function onSliderChange(val) {
        onSliderPreview(val);
        sendCommand(`DIMMER ${val}`);
    }

    function sendCommand(cmd) {
        if (ws && ws.readyState === WebSocket.OPEN) {
            ws.send(JSON.stringify({command: cmd}));
        } else {
            appendConsole("WebSocket not connected; cannot send: " + cmd);
        }
    }

    function updateRelayUI(relayNum, isOn) {
        relayStates[relayNum - 1] = isOn;
        const btn = document.getElementById(`relay-${relayNum}`);
        if (btn) {
            if (isOn) {
                btn.innerText = `Relay ${relayNum}\nON`;
                btn.classList.add('on');
            } else {
                btn.innerText = `Relay ${relayNum}\nOFF`;
                btn.classList.remove('on');
            }
        }
    }

    function appendConsole(msg) {
        const consoleEl = document.getElementById('console');
        if (consoleEl) {
            consoleEl.innerHTML += msg + '\n';
            consoleEl.scrollTop = consoleEl.scrollHeight;
        }
    }

    window.onload = initWebSocket;
</script>
</body>
</html>
)rawliteral";

// --- Dedicated Configuration Page HTML ---
const char CONFIG_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Device Configuration</title>
    <style>
        body { font-family: Arial, sans-serif; background-color: #f4f6f8; margin: 0; padding: 20px; display: flex; justify-content: center; }
        .container { width: 100%; max-width: 500px; background: #ffffff; border-radius: 8px; padding: 20px; box-shadow: 0 4px 10px rgba(0,0,0,0.1); }
        h2 { text-align: center; margin-top: 0; color: #333; }
        .back-link { display: inline-block; margin-bottom: 15px; text-decoration: none; color: #007bff; font-weight: bold; font-size: 14px; }
        .back-link:hover { text-decoration: underline; }
        label { font-weight: bold; font-size: 13px; color: #555; display: block; margin-top: 10px; }
        input[type="text"], input[type="password"], input[type="number"], input[type="file"], select { padding: 8px; border: 1px solid #ccc; border-radius: 4px; width: 100%; box-sizing: border-box; margin-top: 5px; margin-bottom: 5px; }
        .section-header-row { display: flex; justify-content: space-between; align-items: center; margin-top: 16px; margin-bottom: 8px; }
        .section-header-row h3 { margin: 0; color: #333; }
        .checkbox-container { display: flex; align-items: center; gap: 6px; font-weight: bold; font-size: 13px; color: #333; cursor: pointer; }
        .checkbox-container input { transform: scale(1.2); cursor: pointer; }
        hr { border: 0; border-top: 1px solid #eee; margin: 20px 0; }
        button { width: 100%; padding: 12px; font-size: 15px; border-radius: 4px; border: none; cursor: pointer; background-color: #28a745; color: white; font-weight: bold; margin-top: 15px; transition: 0.2s; }
        button:hover { background-color: #218838; }
        .btn-primary { background-color: #007bff; color: #fff; }
        .btn-primary:hover { background-color: #0056b3; }
        .btn-warning { background-color: #ffc107; color: #000; }
        .btn-warning:hover { background-color: #e0a800; }
        .btn-danger { background-color: #dc3545; color: #fff; }
        .btn-danger:hover { background-color: #c82333; }
        #otaStatus { margin-top: 10px; font-weight: bold; font-size: 13px; color: #007bff; text-align: center; }
    </style>
</head>
<body>
<div class="container">
    <a href="/" class="back-link">&larr; Back to Dashboard</a>
    <h2>Device Configuration</h2>
    <form action="/save-settings" method="POST">
        <h3>Wi-Fi & Network Settings</h3>
        <label>Wi-Fi SSID:</label><input type="text" name="wifi_ssid" id="cfg_ssid">
        <label>Wi-Fi Password:</label><input type="password" name="wifi_pass" id="cfg_pass_wifi">
        <label>mDNS Hostname (.local):</label><input type="text" name="mdns_hostname" id="cfg_hostname" placeholder="HomeAutomationController">
        <hr>
        <div class="section-header-row">
            <h3>MQTT Settings</h3>
            <label class="checkbox-container"><input type="checkbox" name="mqtt_enabled" id="cfg_mqtt_enabled"> Enable MQTT</label>
        </div>
        <label>MQTT Server:</label><input type="text" name="mqtt_server" id="cfg_server">
        <label>MQTT Port:</label><input type="number" name="mqtt_port" id="cfg_port">
        <label>MQTT Username:</label><input type="text" name="mqtt_user" id="cfg_user">
        <label>MQTT Password:</label><input type="password" name="mqtt_pass" id="cfg_pass">
        <label>Command Topic:</label><input type="text" name="mqtt_topic_cmd" id="cfg_tcmd">
        <label>State Topic:</label><input type="text" name="mqtt_topic_state" id="cfg_tstate">
        <hr>
        <h3>Web Login Security</h3>
        <label>Web Username:</label><input type="text" name="web_user" id="cfg_wuser">
        <label>Web Password:</label><input type="password" name="web_pass" id="cfg_wpass">
        <button type="submit">Save & Reboot</button>
    </form>

    <hr>
    <h3>Firmware Update (OTA)</h3>
    <form method="POST" action="/update" enctype="multipart/form-data" onsubmit="document.getElementById('otaStatus').innerText = 'Uploading & Flashing Firmware... Do not power off!';">
        <label>Select Compiled Firmware (.bin):</label>
        <input type="file" name="update" accept=".bin" required>
        <button type="submit" class="btn-primary">Upload & Flash Firmware</button>
        <div id="otaStatus"></div>
    </form>

    <hr>
    <h3>Device Actions</h3>
    <button type="button" class="btn-warning" onclick="if(confirm('Reboot into AP Mode?')) location.href='/reboot-ap'">Reboot to AP Mode</button>
    <button type="button" class="btn-danger" onclick="if(confirm('WARNING: This will erase all settings and factory reset! Continue?')) location.href='/factory-reset'">Factory Reset</button>
</div>
<script>
    fetch('/get-config').then(res => res.json()).then(data => {
        document.getElementById('cfg_hostname').value = data.hostname || 'HomeAutomationController';
        document.getElementById('cfg_ssid').value = data.ssid || '';
        document.getElementById('cfg_pass_wifi').value = data.pass_wifi || '';
        document.getElementById('cfg_mqtt_enabled').checked = !!data.mqtt_enabled;
        document.getElementById('cfg_server').value = data.server;
        document.getElementById('cfg_port').value = data.port;
        document.getElementById('cfg_user').value = data.user;
        document.getElementById('cfg_pass').value = data.pass;
        document.getElementById('cfg_tcmd').value = data.tcmd;
        document.getElementById('cfg_tstate').value = data.tstate;
        document.getElementById('cfg_wuser').value = data.wuser || 'admin';
        document.getElementById('cfg_wpass').value = data.wpass || 'admin1234S';
    });
</script>
</body>
</html>
)rawliteral";

// --- EEPROM Config Storage Helpers ---
String sanitizeHostname(String rawHost) {
    rawHost.trim();
    if (rawHost.endsWith(".local")) {
        rawHost.remove(rawHost.length() - 6);
    }
    String clean = "";
    for (unsigned int i = 0; i < rawHost.length(); i++) {
        char c = rawHost[i];
        if (isAlphaNumeric(c) || c == '-') {
            clean += c;
        }
    }
    while (clean.startsWith("-")) clean.remove(0, 1);
    while (clean.endsWith("-")) clean.remove(clean.length() - 1);
    if (clean.length() == 0) {
        return String(DEFAULT_HOSTNAME);
    }
    return clean;
}

void setDefaultConfig() {
    mdns_hostname = DEFAULT_HOSTNAME;
    stored_ssid = DEFAULT_SSID;
    stored_password = DEFAULT_PASSWORD;
    mqtt_enabled = DEFAULT_MQTT_ENABLED;
    mqtt_server = DEFAULT_MQTT_SERVER;
    mqtt_port = DEFAULT_MQTT_PORT;
    mqtt_user = DEFAULT_MQTT_USER;
    mqtt_pass = DEFAULT_MQTT_PASS;
    mqtt_topic_cmd = DEFAULT_MQTT_TOPIC_CMD;
    mqtt_topic_state = DEFAULT_MQTT_TOPIC_STATE;
    stored_web_user = DEFAULT_WEB_USER;
    stored_web_pass = DEFAULT_WEB_PASS;
}

void loadConfig() {
    char buffer[EEPROM_CFG_SIZE];
    for (int i = 0; i < EEPROM_CFG_SIZE; i++) {
        buffer[i] = EEPROM.read(EEPROM_CFG_START + i);
    }
    buffer[EEPROM_CFG_SIZE - 1] = '\0';

    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, buffer);
    if (error) {
        setDefaultConfig();
        return;
    }

    mdns_hostname = sanitizeHostname(doc["host"] | DEFAULT_HOSTNAME);
    stored_ssid = doc["ssid"] | DEFAULT_SSID;
    stored_password = doc["pass"] | DEFAULT_PASSWORD;
    mqtt_enabled = doc["mEn"] | DEFAULT_MQTT_ENABLED;
    mqtt_server = doc["srv"] | DEFAULT_MQTT_SERVER;
    mqtt_port = doc["prt"] | DEFAULT_MQTT_PORT;
    mqtt_user = doc["usr"] | DEFAULT_MQTT_USER;
    mqtt_pass = doc["pwd"] | DEFAULT_MQTT_PASS;
    mqtt_topic_cmd = doc["tCmd"] | DEFAULT_MQTT_TOPIC_CMD;
    mqtt_topic_state = doc["tState"] | DEFAULT_MQTT_TOPIC_STATE;
    stored_web_user = doc["wUser"] | DEFAULT_WEB_USER;
    stored_web_pass = doc["wPass"] | DEFAULT_WEB_PASS;

    if (stored_web_user.length() == 0 || stored_web_user.length() > 32) {
        stored_web_user = DEFAULT_WEB_USER;
    }
    if (stored_web_pass.length() == 0 || stored_web_pass.length() > 32) {
        stored_web_pass = DEFAULT_WEB_PASS;
    }
}

void saveConfig(String host, String ssid, String pass, bool mEn, String srv, int prt, String usr, String pwd, String tCmd, String tState, String wUser, String wPass) {
    String cleanHost = sanitizeHostname(host);

    JsonDocument doc;
    doc["host"] = cleanHost;
    doc["ssid"] = ssid;
    doc["pass"] = pass;
    doc["mEn"] = mEn;
    doc["srv"] = srv;
    doc["prt"] = prt;
    doc["usr"] = usr;
    doc["pwd"] = pwd;
    doc["tCmd"] = tCmd;
    doc["tState"] = tState;
    doc["wUser"] = wUser;
    doc["wPass"] = wPass;

    char buffer[EEPROM_CFG_SIZE];
    memset(buffer, 0, EEPROM_CFG_SIZE);
    serializeJson(doc, buffer, EEPROM_CFG_SIZE);

    for (int i = 0; i < EEPROM_CFG_SIZE; i++) {
        EEPROM.write(EEPROM_CFG_START + i, buffer[i]);
    }

    EEPROM.write(EEPROM_FIRST_BOOT, 0x5A);
    EEPROM.commit();
}

void performFactoryReset() {
    for (int i = 0; i < EEPROM_TOTAL_SIZE; i++) {
        EEPROM.write(i, 0xFF);
    }
    EEPROM.commit();
    setDefaultConfig();
}

void setupMDNS() {
    if (apModeActive || WiFi.status() != WL_CONNECTED) return;

    WiFi.hostname(mdns_hostname.c_str());

    if (MDNS.begin(mdns_hostname.c_str())) {
        MDNS.addService("http", "tcp", 80);
        MDNS.addService("ws", "tcp", 81);
        mdnsStarted = true;
        logMessage(">> mDNS responder started: http://" + mdns_hostname + ".local/");
    } else {
        mdnsStarted = false;
        logMessage(">> mDNS responder failed for hostname: " + mdns_hostname);
    }
}

void logMessage(String msg) {
    Serial.println(msg);
    JsonDocument doc;
    doc["type"] = "console_log";
    doc["message"] = msg;
    String output;
    serializeJson(doc, output);
    webSocket.broadcastTXT(output);
}

// --- Instant State Broadcast (Serial, MQTT & WebSocket Echo) ---
void broadcastState() {
    JsonDocument doc;
    doc["POWER1"] = relayStates[0] ? "ON" : "OFF";
    doc["POWER2"] = relayStates[1] ? "ON" : "OFF";
    doc["Dimmer"] = dimm_value;
    String out;
    serializeJson(doc, out);

    Serial.println(">> STATE BROADCAST: " + out);
    webSocket.broadcastTXT(out);

    if (mqtt_enabled && mqttClient.connected()) {
        mqttClient.publish(mqtt_topic_state.c_str(), out.c_str());
    }
}

// --- Dimmer & Triac Control ---
void setDimmerLevel(uint8_t val) {
    if (val > DIMMER_MAX) val = DIMMER_MAX;

    if (val == DIMMER_MIN && dimm_value > DIMMER_MIN && dimm_value <= DIMMER_MAX) {
        lastActiveSpeed = dimm_value;
        EEPROM.write(EEPROM_LAST_ACTIVE_DIMM, lastActiveSpeed);
    }

    dimm_value = val;
    triacState = (dimm_value > DIMMER_MIN);

    if (dimm_value > DIMMER_MIN) {
        lastActiveSpeed = dimm_value;
        EEPROM.write(EEPROM_LAST_ACTIVE_DIMM, lastActiveSpeed);
    }

    EEPROM.write(EEPROM_DIMMER, dimm_value);
    EEPROM.write(EEPROM_TRIAC_STATE, triacState ? 1 : 0);
    EEPROM.commit();
    logMessage(">> Dimmer set to: " + String(dimm_value) + " (Last active: " + String(lastActiveSpeed) + ")");
    broadcastState();
}

void triacOn() {
    uint8_t target = (lastActiveSpeed > DIMMER_MIN && lastActiveSpeed <= DIMMER_MAX)
                     ? lastActiveSpeed
                     : DIMMER_MAX;
    setDimmerLevel(target);
}

void triacOff() {
    setDimmerLevel(DIMMER_MIN);
}

void dimm_Up() {
    if (!triacState) {
        uint8_t startLevel = (lastActiveSpeed > DIMMER_MIN && lastActiveSpeed <= DIMMER_MAX)
                             ? lastActiveSpeed
                             : 1;
        setDimmerLevel(startLevel);
        beepBuzzer(BUZZER_FREQ, 45);
        return;
    }
    if (dimm_value < DIMMER_MAX) {
        setDimmerLevel(dimm_value + 1);
        beepBuzzer(BUZZER_FREQ, 35);
    }
}

void dimm_Dn() {
    if (!triacState) return;
    if (dimm_value > DIMMER_MIN) {
        setDimmerLevel(dimm_value - 1);
        beepBuzzer(BUZZER_FREQ - 300, 35);
    }
}

void handleDimUpLongPress() {
    if (!triacState) {
        logMessage(">> Long Press UP (OFF -> ON): Restoring speed " + String(lastActiveSpeed));
        triacOn();
        beepBuzzer(BUZZER_FREQ + 400, 90);
    } else if (dimm_value < DIMMER_MAX) {
        logMessage(">> Long Press UP (ON -> MAX 9)");
        setDimmerLevel(DIMMER_MAX);
        beepBuzzer(BUZZER_FREQ + 600, 120);
    } else {
        logMessage(">> Long Press UP (MAX 9 -> OFF)");
        triacOff();
        beepBuzzer(BUZZER_FREQ - 500, 120);
    }
}

void handleDimDownLongPress() {
    if (!triacState) {
        logMessage(">> Long Press DOWN (OFF -> ON): Restoring speed " + String(lastActiveSpeed));
        triacOn();
        beepBuzzer(BUZZER_FREQ + 400, 90);
    } else if (dimm_value > 1) {
        logMessage(">> Long Press DOWN (ON -> MIN ACTIVE 1)");
        setDimmerLevel(1);
        beepBuzzer(BUZZER_FREQ - 200, 90);
    } else {
        logMessage(">> Long Press DOWN -> OFF");
        triacOff();
        beepBuzzer(BUZZER_FREQ - 500, 120);
    }
}

// --- Relay Control (Active-HIGH, 2 Channels) ---
void setRelayState(int relay, bool turnOn) {
    if (relay < 1 || relay > 2) return;
    int pin = (relay == 1) ? RelayPin1 : RelayPin2;
    int addr = (relay == 1) ? EEPROM_RELAY1 : EEPROM_RELAY2;

    digitalWrite(pin, turnOn ? HIGH : LOW);
    EEPROM.write(addr, turnOn ? HIGH : LOW);
    EEPROM.commit();
    relayStates[relay - 1] = turnOn;
    logMessage(">> Relay " + String(relay) + " -> " + (turnOn ? "ON" : "OFF"));
    beepBuzzer(turnOn ? BUZZER_FREQ + 200 : BUZZER_FREQ - 200, 50);
    broadcastState();
}

void relayToggle(int relay) {
    if (relay < 1 || relay > 2) return;
    setRelayState(relay, !relayStates[relay - 1]);
}

void eepromState() {
    uint8_t r1 = EEPROM.read(EEPROM_RELAY1);
    uint8_t r2 = EEPROM.read(EEPROM_RELAY2);
    relayStates[0] = (r1 == HIGH);
    relayStates[1] = (r2 == HIGH);
    digitalWrite(RelayPin1, relayStates[0] ? HIGH : LOW);
    digitalWrite(RelayPin2, relayStates[1] ? HIGH : LOW);

    uint8_t storedLast = EEPROM.read(EEPROM_LAST_ACTIVE_DIMM);
    if (storedLast > DIMMER_MIN && storedLast <= DIMMER_MAX) {
        lastActiveSpeed = storedLast;
    } else {
        lastActiveSpeed = DIMMER_MAX;
    }

    uint8_t storedDimmer = EEPROM.read(EEPROM_DIMMER);
    dimm_value = (storedDimmer <= DIMMER_MAX) ? storedDimmer : DIMMER_MAX;
    if (dimm_value > DIMMER_MIN) {
        lastActiveSpeed = dimm_value;
    }
    triacState = (EEPROM.read(EEPROM_TRIAC_STATE) == 1 && dimm_value > DIMMER_MIN);
    if (!triacState) {
        dimm_value = DIMMER_MIN;
    }
}

void handleButtonEvent(AceButton* button, uint8_t eventType, uint8_t buttonState) {
    uint8_t pin = button->getPin();
    logMessage("[BTN] pin=" + String(pin) + " evt=" + String(eventType) + " state=" + String(buttonState));

    if (eventType == AceButton::kEventPressed) {
        if (pin == SwitchPin1) {
            relayToggle(1);
        } else if (pin == SwitchPin2) {
            relayToggle(2);
        } else if (pin == DimmerDownPin) {
            dimm_Dn();
        } else if (pin == DimmerUpPin) {
            dimm_Up();
        }
    } else if (eventType == AceButton::kEventLongPressed) {
        if (pin == DimmerDownPin) {
            handleDimDownLongPress();
        } else if (pin == DimmerUpPin) {
            handleDimUpLongPress();
        }
    }
}

// --- GPIO 0 Button Handler (3s AP Mode & 10s Factory Reset) ---
void checkButton() {
    int currentState = digitalRead(CONFIG_BUTTON_PIN);

    if (currentState == LOW && buttonStateLast == HIGH) {
        buttonPressStartTime = millis();
        buttonStateLast = LOW;
        apTriggered = false;
        factoryResetTriggered = false;
    } else if (currentState == LOW && buttonStateLast == LOW) {
        unsigned long heldTime = millis() - buttonPressStartTime;

        if (heldTime >= VERY_LONG_PRESS_DURATION && !factoryResetTriggered) {
            factoryResetTriggered = true;
            logMessage(">> [FACTORY RESET] 10s Very Long Press detected! Erasing EEPROM and entering AP Mode...");
            beepBuzzer(BUZZER_FREQ - 600, 250);
            performFactoryReset();
            delay(500);
            enterAPMode();
        } else if (heldTime >= LONG_PRESS_DURATION && heldTime < VERY_LONG_PRESS_DURATION && !apTriggered && !apModeActive) {
            apTriggered = true;
            logMessage(">> 3s Long Press detected! Entering AP Configuration Mode...");
            enterAPMode();
        }
    } else if (currentState == HIGH && buttonStateLast == LOW) {
        buttonStateLast = HIGH;
    }
}

// --- ESP8266 Web OTA Firmware Update Handler ---
void setupOTARoutes(bool requireAuth) {
    server.on("/update", HTTP_POST, [requireAuth]() {
        if (requireAuth && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        server.sendHeader("Connection", "close");
        if (Update.hasError()) {
            server.send(200, "text/html", "<h3>OTA Update Failed! Rebooting...</h3><script>setTimeout(()=>{window.location='/'}, 4000);</script>");
        } else {
            server.send(200, "text/html", "<h3>OTA Update Successful! Rebooting ESP8266...</h3><script>setTimeout(()=>{window.location='/'}, 6000);</script>");
        }
        delay(1000);
        ESP.restart();
    }, [requireAuth]() {
        if (requireAuth && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return;
        }
        HTTPUpload& upload = server.upload();
        if (upload.status == UPLOAD_FILE_START) {
            WiFiUDP::stopAll();
            Serial.printf(">> [OTA] Update Start: %s\n", upload.filename.c_str());
            uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
            if (!Update.begin(maxSketchSpace)) {
                Update.printError(Serial);
            }
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
                Update.printError(Serial);
            }
        } else if (upload.status == UPLOAD_FILE_END) {
            if (Update.end(true)) {
                Serial.printf(">> [OTA] Update Success: %u bytes\nRebooting...\n", upload.totalSize);
            } else {
                Update.printError(Serial);
            }
        }
    });
}

void registerWebRoutes(bool inAPMode) {
    server.on("/", HTTP_GET, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        if (inAPMode) {
            server.send_P(200, "text/html", CONFIG_PAGE);
        } else {
            String html = FPSTR(MAIN_PAGE);
            html.replace("{{WEB_USER}}", stored_web_user);
            html.replace("{{WEB_PASS}}", stored_web_pass);
            server.send(200, "text/html", html);
        }
    });

    server.on("/config", HTTP_GET, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        server.send_P(200, "text/html", CONFIG_PAGE);
    });

    server.on("/get-config", HTTP_GET, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        JsonDocument doc;
        doc["hostname"] = mdns_hostname;
        doc["ssid"] = stored_ssid;
        doc["pass_wifi"] = stored_password;
        doc["mqtt_enabled"] = mqtt_enabled;
        doc["server"] = mqtt_server;
        doc["port"] = mqtt_port;
        doc["user"] = mqtt_user;
        doc["pass"] = mqtt_pass;
        doc["tcmd"] = mqtt_topic_cmd;
        doc["tstate"] = mqtt_topic_state;
        doc["wuser"] = stored_web_user;
        doc["wpass"] = stored_web_pass;
        String resp;
        serializeJson(doc, resp);
        server.send(200, "application/json", resp);
    });

    server.on("/save-settings", HTTP_POST, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        saveConfig(
            server.hasArg("mdns_hostname") ? server.arg("mdns_hostname") : DEFAULT_HOSTNAME,
            server.hasArg("wifi_ssid") ? server.arg("wifi_ssid") : DEFAULT_SSID,
            server.hasArg("wifi_pass") ? server.arg("wifi_pass") : DEFAULT_PASSWORD,
            server.hasArg("mqtt_enabled"),
            server.hasArg("mqtt_server") ? server.arg("mqtt_server") : DEFAULT_MQTT_SERVER,
            server.hasArg("mqtt_port") ? server.arg("mqtt_port").toInt() : DEFAULT_MQTT_PORT,
            server.hasArg("mqtt_user") ? server.arg("mqtt_user") : DEFAULT_MQTT_USER,
            server.hasArg("mqtt_pass") ? server.arg("mqtt_pass") : DEFAULT_MQTT_PASS,
            server.hasArg("mqtt_topic_cmd") ? server.arg("mqtt_topic_cmd") : DEFAULT_MQTT_TOPIC_CMD,
            server.hasArg("mqtt_topic_state") ? server.arg("mqtt_topic_state") : DEFAULT_MQTT_TOPIC_STATE,
            server.hasArg("web_user") && server.arg("web_user") != "" ? server.arg("web_user") : DEFAULT_WEB_USER,
            server.hasArg("web_pass") && server.arg("web_pass") != "" ? server.arg("web_pass") : DEFAULT_WEB_PASS
        );

        String deviceIp = WiFi.localIP().toString();
        if (apModeActive || deviceIp == "0.0.0.0") {
            deviceIp = "192.168.4.1";
        }

        String html = "<script>setTimeout(function(){ window.location.href = 'http://" + deviceIp + "/'; }, 3500);</script>";
        html += "<h3>Settings Saved! Rebooting...</h3>";

        server.send(200, "text/html", html);
        delay(1000);
        ESP.restart();
    });

    setupOTARoutes(!inAPMode);

    server.on("/reboot-ap", HTTP_GET, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        server.send(200, "text/html", "<h3>Rebooting to AP Mode...</h3>");
        delay(1000);
        enterAPMode();
    });

    server.on("/factory-reset", HTTP_GET, [inAPMode]() {
        if (!inAPMode && !server.authenticate(stored_web_user.c_str(), stored_web_pass.c_str())) {
            return server.requestAuthentication();
        }
        performFactoryReset();
        server.send(200, "text/html", "<h3>Factory Reset Complete! Entering AP Mode...</h3>");
        delay(1000);
        enterAPMode();
    });

    server.begin();
}

void enterAPMode() {
    apModeActive = true;
    mdnsStarted = false;
    WiFi.disconnect();
    WiFi.mode(WIFI_AP);

    const char* apSsid = "ESP8266-Setup-AP";
    const char* apPass = "12345678";

    WiFi.softAP(apSsid, apPass);

    logMessage(">> Entered AP Setup Mode!");
    logMessage(">> AP SSID:     " + String(apSsid));
    logMessage(">> AP Password: " + String(apPass));
    logMessage(">> AP IP Addr:  " + WiFi.softAPIP().toString());
    beepBuzzer(BUZZER_FREQ + 500, 180);

    if (MDNS.begin(mdns_hostname.c_str())) {
        logMessage(">> mDNS responder started in AP mode: http://" + mdns_hostname + ".local/");
    }

    webSocket.close();
    server.stop();
    registerWebRoutes(true);
}

void checkWiFiConnection() {
    if (!apModeActive) {
        if (WiFi.status() != WL_CONNECTED) {
            mdnsStarted = false;
            if (wifiDisconnectedStartTime == 0) wifiDisconnectedStartTime = millis();
            else if (millis() - wifiDisconnectedStartTime >= WIFI_AP_FALLBACK_TIMEOUT) {
                enterAPMode();
                return;
            }
            if (millis() - lastWiFiCheckTime >= WIFI_RETRY_INTERVAL) {
                lastWiFiCheckTime = millis();
                WiFi.disconnect();
                WiFi.hostname(mdns_hostname.c_str());
                WiFi.begin(stored_ssid.c_str(), stored_password.c_str());
            }
        } else {
            wifiDisconnectedStartTime = 0;
            if (!mdnsStarted) {
                setupMDNS();
            }
        }
    }
}

void reconnectMQTT() {
    if (!mqtt_enabled || apModeActive || mqttClient.connected() || WiFi.status() != WL_CONNECTED) return;

    static unsigned long lastRetry = 0;
    if (millis() - lastRetry > 15000) {
        lastRetry = millis();
        String clientId = mdns_hostname + "-" + String(ESP.getChipId(), HEX);
        if (mqttClient.connect(clientId.c_str(), mqtt_user.c_str(), mqtt_pass.c_str())) {
            mqttClient.subscribe(mqtt_topic_cmd.c_str());
            logMessage(">> MQTT Connected & Subscribed!");
            broadcastState();
        } else {
            logMessage(">> MQTT Connection failed (rc=" + String(mqttClient.state()) + "), will retry...");
        }
    }
}

void callbackMQTT(char* topic, byte* payload, unsigned int length) {
    String msg;
    for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
    msg.trim();
    handleCommand(msg);
}

bool sendPeriodicStatus(void*) {
    broadcastState();
    return true;
}

void webSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
    switch (type) {
        case WStype_DISCONNECTED:
            if (num < 10) wsAuthenticated[num] = false;
            break;
        case WStype_CONNECTED:
            if (num < 10) wsAuthenticated[num] = false;
            break;
        case WStype_TEXT: {
            JsonDocument doc;
            DeserializationError error = deserializeJson(doc, payload, length);
            if (error) break;

            if (doc["auth"].is<JsonObject>()) {
                JsonObject auth = doc["auth"];
                String u = auth["user"] | "";
                String p = auth["pass"] | "";
                if (u == stored_web_user && p == stored_web_pass) {
                    if (num < 10) wsAuthenticated[num] = true;
                    JsonDocument resp;
                    resp["type"] = "console_log";
                    resp["message"] = ">> WebSocket authenticated successfully.";
                    String out;
                    serializeJson(resp, out);
                    webSocket.sendTXT(num, out);
                    handleCommand("STATUS");
                } else {
                    JsonDocument resp;
                    resp["type"] = "console_log";
                    resp["message"] = ">> WebSocket authentication failed!";
                    String out;
                    serializeJson(resp, out);
                    webSocket.sendTXT(num, out);
                }
                break;
            }

            if (num < 10 && !wsAuthenticated[num]) {
                JsonDocument resp;
                resp["type"] = "console_log";
                resp["message"] = ">> Unauthorized: Please authenticate first.";
                String out;
                serializeJson(resp, out);
                webSocket.sendTXT(num, out);
                break;
            }

            if (doc["command"].is<const char*>()) {
                String cmd = doc["command"].as<String>();
                handleCommand(cmd);
            }
            break;
        }
        default:
            break;
    }
}

void handleCommand(String cmd) {
    cmd.trim();
    if (cmd == "POWER1 ON") setRelayState(1, true);
    else if (cmd == "POWER1 OFF") setRelayState(1, false);
    else if (cmd == "POWER2 ON") setRelayState(2, true);
    else if (cmd == "POWER2 OFF") setRelayState(2, false);
    else if (cmd.startsWith("DIMMER ")) setDimmerLevel(cmd.substring(7).toInt());
    else if (cmd == "DIMM_UP") dimm_Up();
    else if (cmd == "DIMM_DN") dimm_Dn();
    else if (cmd == "ALL_ON") {
        setRelayState(1, true);
        setRelayState(2, true);
        triacOn();
    } else if (cmd == "ALL_OFF") {
        setRelayState(1, false);
        setRelayState(2, false);
        triacOff();
    } else if (cmd == "AP_MODE") {
        enterAPMode();
    } else if (cmd == "STATUS") {
        logMessage(">> [STATUS REQUEST] Refreshing States...");
        if (mqtt_enabled && !mqttClient.connected()) {
            reconnectMQTT();
        }
        broadcastState();
        logMessage("-> Hostname: http://" + mdns_hostname + ".local/");
        logMessage("-> Relay 1: " + String(relayStates[0] ? "ON" : "OFF"));
        logMessage("-> Relay 2: " + String(relayStates[1] ? "ON" : "OFF"));
        logMessage("-> Fan Dimmer Level: " + String(dimm_value) + " (Triac: " + String(triacState ? "ACTIVE" : "OFF") + ")");
        logMessage("-> MQTT Status: " + String(!mqtt_enabled ? "DISABLED" : (mqttClient.connected() ? "CONNECTED" : "DISCONNECTED")));
    }
}

void setup() {
    pinMode(TriacPin, OUTPUT);
    digitalWrite(TriacPin, LOW);

    Serial.begin(115200);
    EEPROM.begin(EEPROM_TOTAL_SIZE);
    delay(1000);

    pinMode(CONFIG_BUTTON_PIN, INPUT_PULLUP);

    pinMode(RelayPin1, OUTPUT);
    pinMode(RelayPin2, OUTPUT);
    pinMode(BuzzerPin, OUTPUT);
    digitalWrite(RelayPin1, LOW);
    digitalWrite(RelayPin2, LOW);
    digitalWrite(BuzzerPin, LOW);

    pinMode(ZeroCrossPin, INPUT_PULLUP);
    pinMode(SwitchPin1, INPUT_PULLUP);
    pinMode(SwitchPin2, INPUT_PULLUP);
    pinMode(DimmerDownPin, INPUT_PULLUP);
    pinMode(DimmerUpPin, INPUT_PULLUP);

    ButtonConfig* btnConfig = ButtonConfig::getSystemButtonConfig();
    btnConfig->setEventHandler(handleButtonEvent);
    btnConfig->setFeature(ButtonConfig::kFeatureLongPress);
    btnConfig->setLongPressDelay(1000);
    btnConfig->setDebounceDelay(50);

    buttonRelay1.init(SwitchPin1, HIGH, 1);
    buttonRelay2.init(SwitchPin2, HIGH, 2);
    buttonDimDown.init(DimmerDownPin, HIGH, 3);
    buttonDimUp.init(DimmerUpPin, HIGH, 4);

    buttonRelay1.setButtonConfig(btnConfig);
    buttonRelay2.setButtonConfig(btnConfig);
    buttonDimDown.setButtonConfig(btnConfig);
    buttonDimUp.setButtonConfig(btnConfig);

    uint8_t firstBootFlag = EEPROM.read(EEPROM_FIRST_BOOT);
    if (firstBootFlag != 0x5A) {
        logMessage(">> First boot detected: Clearing EEPROM and entering AP mode...");
        for (int i = 0; i < EEPROM_CFG_SIZE; i++) {
            EEPROM.write(EEPROM_CFG_START + i, 0);
        }
        EEPROM.commit();

        setDefaultConfig();
        enterAPMode();
        return;
    }

    loadConfig();

    timer1_attachInterrupt(onTimer1Fire);
    timer1_enable(TIM_DIV16, TIM_EDGE, TIM_SINGLE);
    attachInterrupt(digitalPinToInterrupt(ZeroCrossPin), handleZeroCross, RISING);

    eepromState();

    WiFi.mode(WIFI_STA);
    WiFi.hostname(mdns_hostname.c_str());
    WiFi.begin(stored_ssid.c_str(), stored_password.c_str());
    unsigned long startAttempt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 15000) {
        delay(500);
    }

    if (WiFi.status() == WL_CONNECTED) {
        logMessage(">> WiFi Connected Successfully!");
        logMessage(">> Local IP Address: " + WiFi.localIP().toString());
        setupMDNS();
        beepBuzzer(BUZZER_FREQ + 300, 80);
    } else {
        logMessage(">> WiFi Connection Failed. Entering background retry mode...");
    }

    if (mqtt_enabled) {
        espClient.setInsecure();
        mqttClient.setServer(mqtt_server.c_str(), mqtt_port);
        mqttClient.setCallback(callbackMQTT);
        mqttClient.setBufferSize(512);
    }

    registerWebRoutes(false);

    webSocket.begin();
    webSocket.onEvent(webSocketEvent);

    timer.every(10000, sendPeriodicStatus);
}

void loop() {
    checkButton();

    if (apModeActive) {
        server.handleClient();
        if (mdnsStarted) MDNS.update();
        buttonRelay1.check();
        buttonRelay2.check();
        buttonDimDown.check();
        buttonDimUp.check();
        timer.tick();
        return;
    }

    checkWiFiConnection();
    if (mdnsStarted) MDNS.update();

    if (mqtt_enabled) {
        if (!mqttClient.connected()) {
            reconnectMQTT();
        } else {
            mqttClient.loop();
        }
    }

    webSocket.loop();
    server.handleClient();

    buttonRelay1.check();
    buttonRelay2.check();
    buttonDimDown.check();
    buttonDimUp.check();

    timer.tick();

    while (Serial.available()) {
        char c = Serial.read();
        lastCharTime = millis();
        if (serialBuffer.length() < 512) serialBuffer += c;
        else serialBuffer = "";
    }
    if (serialBuffer.length() > 0 && (millis() - lastCharTime >= SERIAL_TIMEOUT)) {
        serialBuffer.trim();
        handleCommand(serialBuffer);
        serialBuffer = "";
    }
}