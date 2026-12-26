#include <math.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>

// ===== HOTSPOT (AP) SETTINGS =====
const char* apSSID = "ESP32_Overload_AP";
const char* apPASS = "12345678";
WebServer server(80);
Preferences prefs;

// ===== PIN CONFIGURATION (ESP32) =====
const int sensorPin = 34; // D34 (Use voltage divider if ACS712 is powered at 5V!)
const int relayPin  = 27; // D27

// Set true if relay turns ON with HIGH, false if relay is Active-LOW
const bool ACTIVE_HIGH_RELAY = false;

// ===== ACS712 & CALIBRATION SETTINGS =====
const int numSamples = 200;
float sensitivity = 0.066;            // 30A module (~66 mV/A)
const float voltageDividerRatio = 1.5f; // Example: R1=10k, R2=20k -> (10+20)/20 = 1.5 (Use 1.0f if no divider)
const float currentCalFactor = 0.2157f; // Example from 0.33A actual / 1.53A shown (adjust to your exact meter reading)
const float minCurrentCutoff = 0.12f;   // Lowered so ~0.33A readings are not zeroed out
int offset = 0;

// ===== TIMING (ms) =====
const unsigned long firstWaitTime  = 5000;
const unsigned long repeatWaitTime = 3000;
const unsigned long relayOnTime    = 4000;

// ===== PROTECTION =====
const int normalReadingsRequired = 3;

float maxCurrentLimit = 5.00; // Saved in Preferences
bool masterSwitchOn = true;   // Saved in Preferences (persists across reboot)

enum SystemState {
  STATE_NORMAL,
  STATE_FIRST_WAIT,
  STATE_TRIPPED,
  STATE_WAIT_RETRY
};

SystemState state = STATE_NORMAL;

int normalReadings = 0;
int safeReadingsDuringWait = 0;

unsigned long stateStartTime = 0;
unsigned long lastSampleTime = 0;
const unsigned long sampleIntervalMs = 2;

// RMS accumulation variables (non-blocking)
int sampleIndex = 0;
float sumSquares = 0.0;
float latestCurrentRMS = 0.0;
bool rmsReady = false;

String serialInput = "";

// ===== RELAY CONTROL =====
// loadOff = true  -> Load OFF
// loadOff = false -> Load ON
void relayControl(bool loadOff) {
  bool pinState = ACTIVE_HIGH_RELAY ? (loadOff ? HIGH : LOW) : (loadOff ? LOW : HIGH);
  digitalWrite(relayPin, pinState ? HIGH : LOW);
}

void saveSettings() {
  prefs.begin("overload_cfg", false);
  prefs.putFloat("limit", maxCurrentLimit);
  prefs.putBool("sw_on", masterSwitchOn);
  prefs.end();
}

void loadSettings() {
  prefs.begin("overload_cfg", true);
  float savedLimit = prefs.getFloat("limit", 5.00f);
  bool savedSw = prefs.getBool("sw_on", true);
  prefs.end();

  if (!isnan(savedLimit) && savedLimit >= 0.0f && savedLimit <= 100.0f) {
    maxCurrentLimit = savedLimit;
  } else {
    maxCurrentLimit = 5.00f;
  }
  masterSwitchOn = savedSw;
}

void startTrip() {
  Serial.println("OVERLOAD TRIP - LOAD OFF");
  relayControl(true);
  stateStartTime = millis();
  state = STATE_TRIPPED;
}

void resetProtection(const char* reason) {
  relayControl(false);
  state = STATE_NORMAL;
  normalReadings = 0;
  safeReadingsDuringWait = 0;
  if (reason != nullptr) {
    Serial.println(reason);
  }
}

void applyMasterSwitchState() {
  if (!masterSwitchOn) {
    // Keep load OFF; stays OFF even after reboot
    relayControl(true);
    state = STATE_NORMAL;
    normalReadings = 0;
    safeReadingsDuringWait = 0;
  } else {
    // Enabled: allow normal operation / overload protection
    relayControl(false);
    state = STATE_NORMAL;
    normalReadings = 0;
    safeReadingsDuringWait = 0;
  }
}

const char* getStateName() {
  if (!masterSwitchOn) return "MASTER OFF";
  switch (state) {
    case STATE_NORMAL:     return "NORMAL";
    case STATE_FIRST_WAIT: return "FIRST WAIT (5s)";
    case STATE_TRIPPED:    return "TRIPPED (LOAD OFF)";
    case STATE_WAIT_RETRY: return "WAIT RETRY (3s)";
    default:               return "UNKNOWN";
  }
}

void handleSerialCommand(String cmd) {
  cmd.trim();
  cmd.toUpperCase();

  if (cmd.startsWith("LIMIT:")) {
    float newLimit = cmd.substring(6).toFloat();
    if (newLimit >= 0.0f && newLimit <= 100.0f) {
      maxCurrentLimit = newLimit;
      saveSettings();
      Serial.print("New limit saved: ");
      Serial.print(maxCurrentLimit, 2);
      Serial.println("A");
    } else {
      Serial.println("Invalid limit (0 to 100A).");
    }
  } else if (cmd == "ON") {
    masterSwitchOn = true;
    saveSettings();
    applyMasterSwitchState();
    Serial.println("Master Switch: ON (Saved)");
  } else if (cmd == "OFF") {
    masterSwitchOn = false;
    saveSettings();
    applyMasterSwitchState();
    Serial.println("Master Switch: OFF (Saved)");
  } else if (cmd == "STATUS") {
    Serial.print("Switch: ");
    Serial.print(masterSwitchOn ? "ON" : "OFF");
    Serial.print(" | Current: ");
    Serial.print(latestCurrentRMS, 2);
    Serial.print("A | Limit: ");
    Serial.print(maxCurrentLimit, 2);
    Serial.print("A | State: ");
    Serial.println(getStateName());
  }
}

void readSerialNonBlocking() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialInput.length() > 0) {
        handleSerialCommand(serialInput);
        serialInput = "";
      }
    } else {
      serialInput += c;
    }
  }
}

// ===== WEB UI HANDLERS =====
String htmlPage() {
  String page = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 Overload Control</title>
<style>
  body { font-family: Arial, sans-serif; margin: 20px; background: #121212; color: #f1f1f1; }
  .card { max-width: 420px; margin: auto; background: #1e1e1e; padding: 20px; border-radius: 10px; }
  .live { font-size: 36px; font-weight: bold; color: #00e676; margin: 10px 0; }
  .row { margin: 14px 0; }
  input[type=number] { width: 120px; padding: 8px; font-size: 16px; border-radius: 6px; border: none; }
  button { padding: 10px 16px; font-size: 15px; border: none; border-radius: 6px; cursor: pointer; margin-right: 8px; }
  .btn-save { background: #2196f3; color: #fff; }
  .btn-on { background: #2e7d32; color: #fff; }
  .btn-off { background: #c62828; color: #fff; }
  .meta { color: #bbbbbb; font-size: 14px; line-height: 1.6; }
</style>
</head>
<body>
<div class="card">
  <h2>Overload Controller</h2>
  <div>Live Current:</div>
  <div class="live"><span id="curr">0.00</span> A</div>
  <div class="meta">
    <div>Saved Limit: <b><span id="lim">5.00</span> A</b></div>
    <div>Master Switch: <b><span id="sw">ON</span></b></div>
    <div>State: <b><span id="st">NORMAL</span></b></div>
  </div>
  <hr>
  <div class="row">
    <label>Set Limit (A): </label>
    <input type="number" id="limInput" step="0.01" min="0" max="100">
    <button class="btn-save" onclick="setLimit()">Save</button>
  </div>
  <div class="row">
    <button class="btn-on" onclick="setSwitch(1)">Switch ON</button>
    <button class="btn-off" onclick="setSwitch(0)">Switch OFF</button>
  </div>
</div>
<script>
async function refreshData() {
  try {
    const r = await fetch('/data');
    const d = await r.json();
    document.getElementById('curr').innerText = d.current.toFixed(2);
    document.getElementById('lim').innerText = d.limit.toFixed(2);
    document.getElementById('sw').innerText = d.switchOn ? 'ON' : 'OFF';
    document.getElementById('st').innerText = d.state;
    if (document.activeElement.id !== 'limInput') {
      document.getElementById('limInput').value = d.limit.toFixed(2);
    }
  } catch (e) {}
}
async function setLimit() {
  const val = document.getElementById('limInput').value;
  await fetch('/set?limit=' + encodeURIComponent(val));
  refreshData();
}
async function setSwitch(v) {
  await fetch('/switch?state=' + v);
  refreshData();
}
setInterval(refreshData, 1000);
window.onload = refreshData;
</script>
</body>
</html>
)rawliteral";
  return page;
}

void handleRoot() {
  server.send(200, "text/html", htmlPage());
}

void handleData() {
  String json = "{";
  json += "\"current\":" + String(latestCurrentRMS, 2) + ",";
  json += "\"limit\":" + String(maxCurrentLimit, 2) + ",";
  json += "\"switchOn\":" + String(masterSwitchOn ? "true" : "false") + ",";
  json += "\"state\":\"" + String(getStateName()) + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleSetLimit() {
  if (server.hasArg("limit")) {
    float newLimit = server.arg("limit").toFloat();
    if (!isnan(newLimit) && newLimit >= 0.0f && newLimit <= 100.0f) {
      maxCurrentLimit = newLimit;
      saveSettings();
      server.send(200, "text/plain", "OK");
      return;
    }
  }
  server.send(400, "text/plain", "Invalid limit");
}

void handleSwitch() {
  if (server.hasArg("state")) {
    int s = server.arg("state").toInt();
    masterSwitchOn = (s != 0);
    saveSettings();
    applyMasterSwitchState();
    server.send(200, "text/plain", "OK");
    return;
  }
  server.send(400, "text/plain", "Invalid state");
}

void setup() {
  Serial.begin(115200);
  pinMode(relayPin, OUTPUT);

  // Set ADC attenuation for 0..3.3V range
  analogSetPinAttenuation(sensorPin, ADC_11db);

  loadSettings();
  applyMasterSwitchState();

  // ACS712 zero calibration (keep load OFF during startup calibration!)
  long sum = 0;
  const int calSamples = 500;
  for (int i = 0; i < calSamples; i++) {
    sum += analogRead(sensorPin);
    delay(2);
  }
  offset = sum / calSamples;

  // Start own Wi-Fi Hotspot
  WiFi.mode(WIFI_AP);
  WiFi.softAP(apSSID, apPASS);

  server.on("/", handleRoot);
  server.on("/data", handleData);
  server.on("/set", handleSetLimit);
  server.on("/switch", handleSwitch);
  server.begin();

  Serial.print("Hotspot SSID: ");
  Serial.println(apSSID);
  Serial.print("IP Address: ");
  Serial.println(WiFi.softAPIP());
  Serial.print("Sensor zero offset: ");
  Serial.println(offset);
  Serial.print("Saved Limit: ");
  Serial.print(maxCurrentLimit, 2);
  Serial.print("A | Switch: ");
  Serial.println(masterSwitchOn ? "ON" : "OFF");
}

void updateCurrentRMSNonBlocking(unsigned long now) {
  if (now - lastSampleTime < sampleIntervalMs) {
    return;
  }
  lastSampleTime = now;

  int value = analogRead(sensorPin);
  // ESP32 12-bit ADC (0..4095) with ~3.3V reference
  float pinVoltage = (value - offset) * (3.3f / 4095.0f);
  float sensorVoltage = pinVoltage * voltageDividerRatio;
  float currentInstant = (sensorVoltage / sensitivity) * currentCalFactor;

  sumSquares += currentInstant * currentInstant;
  sampleIndex++;

  if (sampleIndex >= numSamples) {
    float rms = sqrt(sumSquares / numSamples);
    if (rms < minCurrentCutoff) {
      rms = 0.0f;
    }
    latestCurrentRMS = rms;
    rmsReady = true;

    sumSquares = 0.0;
    sampleIndex = 0;
  }
}

void loop() {
  unsigned long now = millis();
  server.handleClient();
  readSerialNonBlocking();

  // Always measure live current so IP page shows real-time amps
  updateCurrentRMSNonBlocking(now);

  // If Master Switch is OFF, keep load OFF and do not run trip logic
  if (!masterSwitchOn) {
    relayControl(true);
    if (rmsReady) {
      rmsReady = false;
    }
    return;
  }

  // Handle active trip window without delay()
  if (state == STATE_TRIPPED) {
    if (now - stateStartTime >= relayOnTime) {
      relayControl(false);
      Serial.println("Trip finished - checking current");
      stateStartTime = now;
      state = STATE_WAIT_RETRY;
    }
    return;
  }

  if (!rmsReady) {
    return;
  }
  rmsReady = false;

  float current = latestCurrentRMS;
  float maxCurrent = maxCurrentLimit;

  Serial.print("Current: ");
  Serial.print(current, 2);
  Serial.print("A | Limit: ");
  Serial.print(maxCurrent, 2);
  Serial.print("A | State: ");
  Serial.println(getStateName());

  bool isOverload = (current > maxCurrent);

  if (state == STATE_NORMAL) {
    if (isOverload) {
      normalReadings = 0;
      safeReadingsDuringWait = 0;
      stateStartTime = now;
      state = STATE_FIRST_WAIT;
      Serial.println("Overcurrent! Waiting 5 seconds...");
    } else {
      normalReadings++;
      if (normalReadings >= normalReadingsRequired) {
        normalReadings = normalReadingsRequired;
      }
    }
  }
  else if (state == STATE_FIRST_WAIT) {
    if (!isOverload) {
      safeReadingsDuringWait++;
      if (safeReadingsDuringWait >= normalReadingsRequired) {
        Serial.println("Current recovered. No trip.");
        safeReadingsDuringWait = 0;
        state = STATE_NORMAL;
        return;
      }
    } else {
      safeReadingsDuringWait = 0;
    }

    if (now - stateStartTime >= firstWaitTime) {
      startTrip();
    }
  }
  else if (state == STATE_WAIT_RETRY) {
    if (!isOverload) {
      normalReadings++;
      if (normalReadings >= normalReadingsRequired) {
        resetProtection("Current normal.");
      }
    } else {
      normalReadings = 0;
      if (now - stateStartTime >= repeatWaitTime) {
        startTrip();
      }
    }
  }
}
