// =====================================================================================
//  AquaWatch ESP32 - all sensors + Wi-Fi + MQTT to the Raspberry Pi dashboard
//
//    * Wi-Fi + MQTT (PubSubClient) to Mosquitto on the Pi, port 1884, user esp32_water
//        publish   water-monitoring/tank/telemetry     JSON every 5 s (dashboard field names)
//        publish   water-monitoring/tank/status        "online" / "offline" (retained, last will)
//        subscribe water-monitoring/tank/pump/command  "ON" | "OFF" | "AUTO"
//    * Pump modes AUTO / MANUAL_ON / MANUAL_OFF (button cycles them, MQTT sets them)
//    * AUTO = filling latch: starts at <= 30 %, keeps filling past 90 %, stops when float is FULL
//    * Safety: float FULL, invalid level and the 10 s startup lock override EVERY ON request
//    * Float FULL must be steady for 50 ms (ignores electrical noise from the pump motor),
//      checked every 5 ms, then the relay is cut at once
//    * Leak rule: outlet >= 1 L/min for 60 s -> leak_suspected + buzzer
//      (outlet pulses are ignored while the pump runs: pump motor noise makes fake pulses)
//    * Water quality alarms: buzzer when turbidity > TURB_ALARM_NTU or TDS > TDS_ALARM_PPM
//
//  Fill in WIFI_SSID, WIFI_PASS and MQTT_PASS below before uploading. Never commit real passwords.
//
// Float : one wire to GPIO5, the other to GND. Internal pull-up.
// Button: one leg to GPIO4, the other leg to GND. Internal pull-up: pressed -> LOW.
// LEDs  : GPIO -> 220-330 ohm resistor -> LED (+ long leg) -> LED (- short leg) -> GND
// TDS   : board + -> 3V3, - -> GND, A -> GPIO34
// Temp  : DS18B20 red -> 3V3, black -> GND, yellow -> GPIO32 (T1) / GPIO33 (T2),
//         4.7k resistor from each yellow wire to 3V3
// Flow  : red -> 5V, black -> GND, yellow -> 10k -> GPIO36 (in) / GPIO39 (out),
//         20k from GPIO36 / GPIO39 to GND (divider: 5V pulses -> ~3.3V)
// Turb  : board V -> 5V, G -> GND, A/OUT -> 10k -> GPIO35, 20k from GPIO35 to GND. Switch on "A".
// Buzzer: active buzzer + -> GPIO19, - -> GND
// Libraries: "PubSubClient" (Nick O'Leary), "LiquidCrystal I2C", "OneWire" (Paul Stoffregen),
//            "DallasTemperature" (Miles Burton)
// =====================================================================================
#include <WiFi.h>
#include <PubSubClient.h>
#include <time.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ---------------------------------------------------------------- network settings (FILL IN)
const char *WIFI_SSID = "YOUR_WIFI_NAME";
const char *WIFI_PASS = "YOUR_WIFI_PASSWORD";
const char *MQTT_HOST = "192.168.45.121";     // Raspberry Pi
const int   MQTT_PORT = 1884;                 // authenticated listener
const char *MQTT_USER = "esp32_water";
const char *MQTT_PASS = "YOUR_MQTT_PASSWORD";
const char *TANK_ID   = "tank-01";

const char *TOPIC_TELEMETRY = "water-monitoring/tank/telemetry";
const char *TOPIC_STATUS    = "water-monitoring/tank/status";
const char *TOPIC_COMMAND   = "water-monitoring/tank/pump/command";
const unsigned long PUBLISH_MS    = 5000;     // telemetry every 5 s
const unsigned long MQTT_RETRY_MS = 5000;     // reconnect attempt interval

// ---------------------------------------------------------------- pins
LiquidCrystal_I2C lcd(0x27, 16, 2);
const int PIN_FLOAT = 5;      // boot strapping pin - hold BOOT if upload fails
const int PIN_BUTTON = 4;     // push button to GND
const int PIN_TDS = 34;       // TDS board analog out (input-only pin)
const int PIN_TURBIDITY = 35; // turbidity board analog out via divider (input-only pin)
const int PIN_TEMP1 = 32;     // DS18B20 #1 - water temperature (used for TDS)
const int PIN_TEMP2 = 33;     // DS18B20 #2
const int PIN_FLOW_IN = 36;   // flow sensor - inlet  (input-only pin, needs divider)
const int PIN_FLOW_OUT = 39;  // flow sensor - outlet (input-only pin, needs divider)
const int PIN_BUZZER = 19;    // active buzzer
const int PIN_LED_LOW = 2;    // LED1 red - level 30% or less
const int PIN_LED_HIGH = 23;  // LED2     - level 90% or more / float full  (use 25 if you moved it)
const int PIN_LED_PUMP = 15;  // LED3     - pump running
const int PIN_RELAY = 18;
const int trigPin = 17;
const int echoPin = 16;

// ---------------------------------------------------------------- polarity (as tested on our board)
const int RELAY_ON_LEVEL   = HIGH;  // tested: GPIO18 HIGH = pump ON
                                    // (if the pump runs when it should be off, change this to LOW)
const int RELAY_OFF_LEVEL  = (RELAY_ON_LEVEL == HIGH) ? LOW : HIGH;
const int FLOAT_FULL_LEVEL = HIGH;  // tested: pin HIGH (switch open) = float up = FULL

// ---------------------------------------------------------------- control settings
const unsigned long STARTUP_LOCK_MS = 10000; // relay locked at least this long after power-up
const unsigned long LEVEL_HOLD_MS   = 5000;  // keep last good ultrasonic value this long, then invalid
const unsigned long FLOAT_FULL_CONFIRM_MS = 50; // float must read FULL this long (filters pump noise)
const unsigned long FLOAT_CLEAR_MS  = 3000;  // float must read "not full" this long before we believe it

// Ultrasonic calibration (measured)
const float DIST_EMPTY_CM = 19.0;  // 0%   - tank completely low
const float DIST_FULL_CM  = 3.0;   // 100% - float switch went HIGH (full)
const int   LOW_LEVEL_PCT  = 30;   // LED1 + low alarm + AUTO starts filling at or below this
const int   HIGH_LEVEL_PCT = 90;   // LED2 at or above this

// TDS settings
const float TDS_DEFAULT_TEMP_C = 25.0;  // used only if temperature probe T1 is not working
const float TDS_K = 1.0;                // calibration factor - 1.0 = uncalibrated (calibrate later)

// Turbidity settings
const float TURB_DIVIDER = 1.5;   // 10k + 20k divider: sensor volts = pin volts x 1.5
const float TURB_CLEAR_V = 4.63;  // measured in clean water

// Flow settings
const float FLOW_K = 98.0;                 // YF-S401: 98 pulses per second per 1 L/min
const bool  USE_FLOW_OUT_READING = true;   // true = real outlet sensor on GPIO39 (connected)
                                           // false = outlet shown as the constant below
const float FLOW_OUT_FIXED_LPM   = 0.0;    // outlet value used only while USE_FLOW_OUT_READING is false
const float LEAK_LPM = 1.0;                // leak rule: outlet >= 1 L/min ...
const unsigned long LEAK_MS = 60000;       // ... for 60 s

// Buzzer settings
const bool BUZZER_ACTIVE_LOW = false;  // set true if the buzzer is silent on HIGH and beeps on LOW

// Water quality alarm settings
const float TURB_ALARM_NTU = 2000;  // cloudy water: buzzer above this (tank reads ~900, coffee ~2600)
const float TDS_ALARM_PPM  = 500;   // dissolved solids: buzzer above 500 ppm

// ---------------------------------------------------------------- objects / state
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

OneWire oneWire1(PIN_TEMP1);
OneWire oneWire2(PIN_TEMP2);
DallasTemperature tempSensor1(&oneWire1);
DallasTemperature tempSensor2(&oneWire2);
float temp1C = DEVICE_DISCONNECTED_C;   // -127 = no reading
float temp2C = DEVICE_DISCONNECTED_C;

// pump / control
enum PumpMode { MODE_AUTO, MODE_MANUAL_ON, MODE_MANUAL_OFF };
PumpMode pumpMode = MODE_AUTO;
bool pumpOn = false;
bool filling = false;              // AUTO filling latch
bool controlEnabled = false;       // false during the startup lock
unsigned long bootMs = 0;

// float
bool floatFull = true;               // start as "full" = safe
unsigned long floatFullSeenMs = 0;
bool floatCandidate = false;         // pin reads FULL, waiting for FLOAT_FULL_CONFIRM_MS
unsigned long floatCandidateMs = 0;
uint32_t floatGlitches = 0;          // short FULL blips that were ignored (= electrical noise)

// ultrasonic level
float lastDistanceCm = -1;
unsigned long lastValidMs = 0;
int consecutiveValid = 0;
bool levelValid = false;
float levelPctF = -1;              // 0..100 with decimals, -1 = invalid
int levelPct = -1;

float tdsVolts, tdsPpm;
float turbVolts, turbNtu;

// flow
volatile uint32_t flowPulsesIn = 0;
volatile uint32_t flowPulsesOut = 0;
volatile uint32_t flowLastUsIn = 0;
volatile uint32_t flowLastUsOut = 0;
uint32_t flowPrevIn = 0, flowPrevOut = 0;
unsigned long flowLastCalcMs = 0;
float flowInLpm = 0, flowOutLpm = 0;
float totalInL = 0, totalOutL = 0;
unsigned long outflowHighSinceMs = 0;
bool leakSuspected = false;

// buzzer
int  beepToggles = 0;
unsigned long beepLenMs = 0;
unsigned long beepNextMs = 0;
bool buzzerOn = false;
bool fullAlerted = false;
bool lowAlerted = false;
bool turbAlerted = false;
bool tdsAlerted = false;

// button
bool btnStable = false;
bool btnLastRaw = false;
unsigned long btnChangedMs = 0;

// network
bool wifiWasConnected = false;
bool timeStarted = false;
bool publishNow = false;
unsigned long lastMqttTryMs = 0;
unsigned long lastPublishMs = 0;

// ---------------------------------------------------------------- interrupts
// Flow pulses. The pin must still be LOW when we get here: rejects the tiny fake pulses
// GPIO36/39 get while the ADC is reading. 500 us = ignore bounce.
void IRAM_ATTR flowInIsr() {
  uint32_t now = micros();
  if (digitalRead(PIN_FLOW_IN) == LOW && now - flowLastUsIn > 500) { flowPulsesIn++; flowLastUsIn = now; }
}
void IRAM_ATTR flowOutIsr() {
  uint32_t now = micros();
  if (digitalRead(PIN_FLOW_OUT) == LOW && now - flowLastUsOut > 500) { flowPulsesOut++; flowLastUsOut = now; }
}

// ---------------------------------------------------------------- pump + modes
const char *modeName(PumpMode m) {
  return m == MODE_AUTO ? "AUTO" : m == MODE_MANUAL_ON ? "MANUAL_ON" : "MANUAL_OFF";
}

void setPump(bool on) {
  if (on != pumpOn) {
    pumpOn = on;
    Serial.printf("[pump] %s (mode %s)\n", on ? "ON" : "OFF", modeName(pumpMode));
    publishNow = true;
  }
  digitalWrite(PIN_RELAY, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
  digitalWrite(PIN_LED_PUMP, on ? HIGH : LOW);
}

void setMode(PumpMode m, const char *source) {
  if (m == pumpMode) { publishNow = true; return; }
  pumpMode = m;
  filling = false;           // a new mode starts clean; AUTO re-latches at <= 30 %
  Serial.printf("[mode] %s (from %s)\n", modeName(m), source);
  publishNow = true;
}

// Float: FULL is believed after it has read FULL steadily for FLOAT_FULL_CONFIRM_MS (50 ms) -
// a pump motor's electrical noise only lasts microseconds, rising water lasts much longer.
// "Not full" is believed only after FLOAT_CLEAR_MS without any confirmed FULL.
void updateFloat() {
  unsigned long now = millis();
  bool rawFull = digitalRead(PIN_FLOAT) == FLOAT_FULL_LEVEL;
  if (rawFull) {
    if (!floatCandidate) { floatCandidate = true; floatCandidateMs = now; }
    if (now - floatCandidateMs >= FLOAT_FULL_CONFIRM_MS) {
      floatFullSeenMs = now;
      if (!floatFull) {
        floatFull = true;
        setPump(false);                  // cut the relay right here, don't wait for control()
        Serial.println("[float] FULL");
        publishNow = true;
      }
    }
    return;
  }
  if (floatCandidate && !floatFull && now - floatCandidateMs < FLOAT_FULL_CONFIRM_MS) {
    floatGlitches++;                     // a FULL blip shorter than 50 ms = noise, ignored
  }
  floatCandidate = false;
  if (floatFull && now - floatFullSeenMs >= FLOAT_CLEAR_MS) {
    floatFull = false;
    Serial.println("[float] not full");
    publishNow = true;
  }
}

// AUTO: start at <= 30 %, keep going until the float says FULL.
// Safety (overrides AUTO, button and MQTT): startup lock, float FULL, invalid level.
void control() {
  if (pumpMode == MODE_AUTO && controlEnabled && levelValid && levelPct <= LOW_LEVEL_PCT && !floatFull)
    filling = true;
  if (floatFull) filling = false;

  bool want = (pumpMode == MODE_AUTO) ? filling : (pumpMode == MODE_MANUAL_ON);
  if (!controlEnabled || floatFull || !levelValid) want = false;
  setPump(want);
}

// ---------------------------------------------------------------- buzzer
void buzzerWrite(bool on) { digitalWrite(PIN_BUZZER, (on ^ BUZZER_ACTIVE_LOW) ? HIGH : LOW); }

void startBeeps(int count, unsigned long ms) {
  buzzerOn = false;
  buzzerWrite(false);
  beepToggles = count * 2;
  beepLenMs = ms;
  beepNextMs = millis();
}

void updateBuzzer() {
  if (beepToggles > 0 && millis() >= beepNextMs) {
    buzzerOn = !buzzerOn;
    buzzerWrite(buzzerOn);
    beepToggles--;
    beepNextMs = millis() + beepLenMs;
  }
}

// Full: 3 short beeps once. Low (<= 30%): 2 long beeps once. Each re-arms only after a clear change.
void checkAlarms() {
  bool full = floatFull || (levelValid && levelPct >= 100);
  if (full && !fullAlerted) { fullAlerted = true; startBeeps(3, 150); Serial.println("[buzzer] tank FULL"); }
  if (!full && levelValid && levelPct <= HIGH_LEVEL_PCT) fullAlerted = false;

  if (levelValid && levelPct <= LOW_LEVEL_PCT && !lowAlerted) {
    lowAlerted = true; startBeeps(2, 600); Serial.println("[buzzer] tank LOW");
  }
  if (levelValid && levelPct >= LOW_LEVEL_PCT + 5) lowAlerted = false;

  // Cloudy water: 4 beeps (0.3 s) once. Re-arms when it drops below 1700 NTU.
  if (turbNtu > TURB_ALARM_NTU && !turbAlerted) {
    turbAlerted = true; startBeeps(4, 300); Serial.println("[buzzer] water CLOUDY");
  }
  if (turbNtu < TURB_ALARM_NTU - 300) turbAlerted = false;

  // High TDS: 1 long beep (1.5 s) once. Re-arms when it drops below 450 ppm.
  if (tdsPpm > TDS_ALARM_PPM && !tdsAlerted) {
    tdsAlerted = true; startBeeps(1, 1500); Serial.println("[buzzer] TDS HIGH");
  }
  if (tdsPpm < TDS_ALARM_PPM - 50) tdsAlerted = false;
}

// ---------------------------------------------------------------- button: AUTO -> MANUAL_ON -> MANUAL_OFF -> AUTO
void checkButton() {
  bool raw = digitalRead(PIN_BUTTON) == LOW;
  if (raw != btnLastRaw) { btnLastRaw = raw; btnChangedMs = millis(); }
  if (raw != btnStable && millis() - btnChangedMs >= 30) {
    btnStable = raw;
    if (btnStable) {
      PumpMode next = pumpMode == MODE_AUTO ? MODE_MANUAL_ON
                    : pumpMode == MODE_MANUAL_ON ? MODE_MANUAL_OFF : MODE_AUTO;
      setMode(next, "button");
      control();               // apply at once (MANUAL_OFF stops the pump immediately)
    }
  }
}

// ---------------------------------------------------------------- sensors
bool tempValid(float t) { return t > -100.0; }   // DEVICE_DISCONNECTED_C is -127

void readTemperatures() {
  temp1C = tempSensor1.getTempCByIndex(0);
  temp2C = tempSensor2.getTempCByIndex(0);
  tempSensor1.requestTemperatures();
  tempSensor2.requestTemperatures();
}

// One ultrasonic reading. Keeps the last good value for LEVEL_HOLD_MS, then marks the level invalid.
void readUltrasonic() {
  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);
  long us = pulseIn(echoPin, HIGH, 30000);    // wait at most 30 ms for the echo
  unsigned long now = millis();

  float cm = us * 0.0343 / 2;
  if (us > 0 && cm >= 1.0 && cm <= 400.0) {
    lastDistanceCm = cm;
    lastValidMs = now;
    if (consecutiveValid < 100) consecutiveValid++;
  } else {
    consecutiveValid = 0;
  }

  levelValid = lastDistanceCm > 0 && now - lastValidMs <= LEVEL_HOLD_MS;
  if (levelValid) {
    float pct = (DIST_EMPTY_CM - lastDistanceCm) * 100.0 / (DIST_EMPTY_CM - DIST_FULL_CM);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    levelPctF = pct;
    levelPct = (int)(pct + 0.5);
  } else {
    levelPctF = -1;
    levelPct = -1;
  }
}

float readTds() {
  long sumMv = 0;
  for (int i = 0; i < 30; i++) { sumMv += analogReadMilliVolts(PIN_TDS); delay(1); }
  tdsVolts = sumMv / 30.0 / 1000.0;
  float waterC = tempValid(temp1C) ? temp1C : TDS_DEFAULT_TEMP_C;
  float v = tdsVolts / (1.0 + 0.02 * (waterC - 25.0));
  float ppm = (133.42 * v * v * v - 255.86 * v * v + 857.39 * v) * 0.5 * TDS_K;
  return ppm < 0 ? 0 : ppm;
}

float readTurbidity() {
  long sumMv = 0;
  for (int i = 0; i < 30; i++) { sumMv += analogReadMilliVolts(PIN_TURBIDITY); delay(1); }
  turbVolts = sumMv / 30.0 / 1000.0 * TURB_DIVIDER;
  float v = turbVolts + (4.2 - TURB_CLEAR_V);
  float ntu;
  if (v >= 4.2)      ntu = 0;
  else if (v < 2.5)  ntu = 3000;
  else               ntu = -1120.4 * v * v + 5742.3 * v - 4352.9;
  return ntu < 0 ? 0 : ntu;
}

// Once a second: pulses -> L/min, totals, leak rule
void updateFlow() {
  unsigned long now = millis();
  unsigned long dt = now - flowLastCalcMs;
  if (dt < 1000) return;
  flowLastCalcMs = now;
  uint32_t in = flowPulsesIn, out = flowPulsesOut;
  uint32_t dIn = in - flowPrevIn, dOut = out - flowPrevOut;
  flowPrevIn = in;  flowPrevOut = out;
  float sec = dt / 1000.0;

  flowInLpm = (dIn / sec) / FLOW_K;
  totalInL += dIn / (FLOW_K * 60.0);
  if (USE_FLOW_OUT_READING) {
    if (pumpOn) dOut = 0;   // pump motor noise makes fake outlet pulses - ignore them while pumping
    flowOutLpm = (dOut / sec) / FLOW_K;
    totalOutL += dOut / (FLOW_K * 60.0);
  } else {
    flowOutLpm = FLOW_OUT_FIXED_LPM;
    totalOutL += FLOW_OUT_FIXED_LPM * sec / 60.0;
  }

  // leak rule: outlet >= 1 L/min continuously for 60 s
  if (flowOutLpm >= LEAK_LPM) { if (!outflowHighSinceMs) outflowHighSinceMs = now; }
  else outflowHighSinceMs = 0;
  bool leak = outflowHighSinceMs && now - outflowHighSinceMs >= LEAK_MS;
  if (leak && !leakSuspected) { startBeeps(5, 100); Serial.println("[leak] SUSPECTED"); publishNow = true; }
  leakSuspected = leak;
}

// ---------------------------------------------------------------- MQTT
void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  char cmd[16];
  unsigned int n = 0;
  for (unsigned int i = 0; i < len && n < sizeof(cmd) - 1; i++) {
    char c = (char)payload[i];
    if (c != ' ' && c != '\r' && c != '\n' && c != '"') cmd[n++] = toupper(c);
  }
  cmd[n] = 0;
  Serial.printf("[mqtt] command '%s'\n", cmd);
  if      (strcmp(cmd, "ON") == 0)   setMode(MODE_MANUAL_ON, "MQTT");
  else if (strcmp(cmd, "OFF") == 0)  setMode(MODE_MANUAL_OFF, "MQTT");
  else if (strcmp(cmd, "AUTO") == 0) setMode(MODE_AUTO, "MQTT");
  else    Serial.println("[mqtt] unknown command - use ON, OFF or AUTO");
  control();               // apply at once (safety rules still apply inside control())
  publishNow = true;       // dashboard sees the new pump_mode quickly
}

// "null" or a number with <dec> decimals
void numOrNull(char *out, size_t size, bool valid, float value, int dec) {
  if (valid) snprintf(out, size, "%.*f", dec, value);
  else       snprintf(out, size, "null");
}

void publishTelemetry() {
  char ts[32];
  time_t t = time(nullptr);
  if (t > 1700000000) {                         // clock set by NTP
    struct tm g;
    gmtime_r(&t, &g);
    strftime(ts, sizeof(ts), "\"%Y-%m-%dT%H:%M:%SZ\"", &g);
  } else {
    snprintf(ts, sizeof(ts), "null");           // no internet time yet - the Pi can stamp it
  }
  char lvl[12], dist[12], t1[12], t2[12];
  numOrNull(lvl, sizeof(lvl), levelValid, levelPctF, 1);
  numOrNull(dist, sizeof(dist), levelValid, lastDistanceCm, 1);
  numOrNull(t1, sizeof(t1), tempValid(temp1C), temp1C, 2);
  numOrNull(t2, sizeof(t2), tempValid(temp2C), temp2C, 2);
  bool lowLevel  = levelValid && levelPct <= LOW_LEVEL_PCT;
  bool highLevel = (levelValid && levelPct >= HIGH_LEVEL_PCT) || floatFull;

  char json[900];
  snprintf(json, sizeof(json),
    "{\"timestamp\":%s,\"tank_id\":\"%s\","
    "\"water_level_percent\":%s,\"distance_cm\":%s,\"level_valid\":%s,"
    "\"inlet_flow_lpm\":%.3f,\"outlet_flow_lpm\":%.3f,\"inlet_total_l\":%.3f,\"outlet_total_l\":%.3f,"
    "\"tds_ppm\":%.1f,\"turbidity_voltage\":%.3f,\"turbidity_ntu\":%.0f,"
    "\"temperature_c\":%s,\"temperature_1_c\":%s,\"temperature_2_c\":%s,"
    "\"float_full\":%s,\"low_level\":%s,\"high_level\":%s,"
    "\"pump_on\":%s,\"pump_mode\":\"%s\",\"filling\":%s,\"control_enabled\":%s,"
    "\"leak_suspected\":%s,\"rssi_dbm\":%d}",
    ts, TANK_ID,
    lvl, dist, levelValid ? "true" : "false",
    flowInLpm, flowOutLpm, totalInL, totalOutL,
    tdsPpm, turbVolts, turbNtu,
    t1, t1, t2,
    floatFull ? "true" : "false", lowLevel ? "true" : "false", highLevel ? "true" : "false",
    pumpOn ? "true" : "false", modeName(pumpMode), filling ? "true" : "false",
    controlEnabled ? "true" : "false",
    leakSuspected ? "true" : "false", (int)WiFi.RSSI());

  bool ok = mqtt.publish(TOPIC_TELEMETRY, json);
  Serial.printf("[mqtt] telemetry %s (%u bytes)\n", ok ? "sent" : "FAILED", (unsigned)strlen(json));
}

// Wi-Fi reconnects by itself; MQTT is retried every 5 s. Never blocks the pump logic for long.
void networkTask() {
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiWasConnected) { wifiWasConnected = false; Serial.println("[wifi] disconnected - retrying"); }
    return;
  }
  if (!wifiWasConnected) {
    wifiWasConnected = true;
    Serial.printf("[wifi] connected, IP %s, RSSI %d dBm\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    if (!timeStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); timeStarted = true; }
  }

  if (!mqtt.connected()) {
    if (millis() - lastMqttTryMs < MQTT_RETRY_MS) return;
    lastMqttTryMs = millis();
    char clientId[32];
    snprintf(clientId, sizeof(clientId), "aquawatch-%08lx", (unsigned long)(uint32_t)ESP.getEfuseMac());
    Serial.printf("[mqtt] connecting to %s:%d ... ", MQTT_HOST, MQTT_PORT);
    // last will: broker publishes retained "offline" if the ESP32 disappears
    if (mqtt.connect(clientId, MQTT_USER, MQTT_PASS, TOPIC_STATUS, 1, true, "offline")) {
      Serial.println("OK");
      mqtt.publish(TOPIC_STATUS, "online", true);
      mqtt.subscribe(TOPIC_COMMAND);
      publishNow = true;
    } else {
      Serial.printf("failed, state %d  (-2 = can't reach Pi/port, 4/5 = wrong user or password)\n", mqtt.state());
    }
    return;
  }

  mqtt.loop();
  if (publishNow || millis() - lastPublishMs >= PUBLISH_MS) {
    publishNow = false;
    lastPublishMs = millis();
    publishTelemetry();
  }
}

// delay() that keeps the button, float, pump, buzzer and MQTT running
void waitMs(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    checkButton();
    updateFloat();
    control();
    updateBuzzer();
    networkTask();
    delay(5);
  }
}

// ---------------------------------------------------------------- LCD
void showLevel() {
  char buf[10];
  if (levelPct < 0) snprintf(buf, sizeof(buf), "L: -- ");
  else              snprintf(buf, sizeof(buf), "L:%3d%%", levelPct);
  lcd.setCursor(10, 1);
  lcd.print(buf);
}

// Bottom-left: pump state, exactly 9 characters
const char *pumpText() {
  if (!controlEnabled) return "LOCKED   ";
  if (!levelValid)     return "LVL ERR  ";
  if (pumpMode == MODE_AUTO)      return pumpOn ? "AUTO:ON  " : "AUTO:OFF ";
  if (pumpMode == MODE_MANUAL_ON) return pumpOn ? "MAN:ON   " : "MAN:HOLD ";  // HOLD = float full
  return "MAN:OFF  ";
}

// Top row: rotates every 3 s - float+TDS, temperatures, flow, turbidity, network
void showRow0() {
  char buf[24];
  int page = (millis() / 3000) % 5;
  if (page == 1) {
    char t1[8], t2[8];
    if (tempValid(temp1C)) snprintf(t1, sizeof(t1), "%.1f", temp1C); else snprintf(t1, sizeof(t1), "--");
    if (tempValid(temp2C)) snprintf(t2, sizeof(t2), "%.1f", temp2C); else snprintf(t2, sizeof(t2), "--");
    snprintf(buf, sizeof(buf), "T1:%-5sT2:%s", t1, t2);
  } else if (page == 2) {
    snprintf(buf, sizeof(buf), "In:%.2f Out:%.2f", flowInLpm, flowOutLpm);
  } else if (page == 3) {
    snprintf(buf, sizeof(buf), "Turb:%4d NTU", (int)(turbNtu + 0.5));
  } else if (page == 4) {
    snprintf(buf, sizeof(buf), "W:%s M:%s %s",
             WiFi.status() == WL_CONNECTED ? "OK" : "--", mqtt.connected() ? "OK" : "--",
             leakSuspected ? "LEAK" : "");
  } else {
    int t = (int)(tdsPpm + 0.5);
    if (t > 9999) t = 9999;
    snprintf(buf, sizeof(buf), "%-8sTDS:%4d", floatFull ? "Flt:FULL" : "Flt:--", t);
  }
  char line[17];
  snprintf(line, sizeof(line), "%-16s", buf);
  lcd.setCursor(0, 0);
  lcd.print(line);
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  // 1) relay OFF before anything else
  digitalWrite(PIN_RELAY, RELAY_OFF_LEVEL);
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, RELAY_OFF_LEVEL);
  bootMs = millis();

  Serial.begin(115200);
  Serial.println("\nAquaWatch - sensors + Wi-Fi + MQTT");

  pinMode(PIN_BUZZER, OUTPUT);
  buzzerWrite(false);
  pinMode(trigPin, OUTPUT);
  pinMode(echoPin, INPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_LED_LOW, OUTPUT);
  pinMode(PIN_LED_HIGH, OUTPUT);
  pinMode(PIN_LED_PUMP, OUTPUT);

  // float: polled every 5 ms in waitMs(), FULL confirmed after 50 ms
  pinMode(PIN_FLOAT, INPUT_PULLUP);

  // flow sensors (GPIO36/39 have no internal pull-up - the divider sets the level)
  pinMode(PIN_FLOW_IN, INPUT);
  pinMode(PIN_FLOW_OUT, INPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_FLOW_IN), flowInIsr, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_FLOW_OUT), flowOutIsr, FALLING);

  // temperature sensors: 11-bit, non-blocking
  tempSensor1.begin();
  tempSensor2.begin();
  tempSensor1.setResolution(11);
  tempSensor2.setResolution(11);
  tempSensor1.setWaitForConversion(false);
  tempSensor2.setWaitForConversion(false);
  tempSensor1.requestTemperatures();
  tempSensor2.requestTemperatures();
  Serial.printf("[temp] T1 probes found: %d   T2 probes found: %d\n",
                tempSensor1.getDeviceCount(), tempSensor2.getDeviceCount());

  // Wi-Fi + MQTT (connects in the background from loop)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);          // Wi-Fi power save causes false pulses on GPIO36/39
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(1024);      // telemetry JSON is ~520 bytes (default limit is 256)
  mqtt.setKeepAlive(15);

  // LED + buzzer test, splash
  digitalWrite(PIN_LED_LOW, HIGH);
  digitalWrite(PIN_LED_HIGH, HIGH);
  digitalWrite(PIN_LED_PUMP, HIGH);
  buzzerWrite(true);
  delay(100);
  buzzerWrite(false);
  lcd.init();
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("AquaWatch Begin!");
  lcd.setCursor(0, 1);
  lcd.print("Wi-Fi + MQTT    ");
  delay(1000);
  digitalWrite(PIN_LED_LOW, LOW);
  digitalWrite(PIN_LED_HIGH, LOW);
  digitalWrite(PIN_LED_PUMP, LOW);
  delay(2000);
  lcd.clear();
  flowLastCalcMs = millis();
}

void loop() {
  checkButton();
  updateBuzzer();
  updateFloat();

  readUltrasonic();
  readTemperatures();
  tdsPpm = readTds();
  turbNtu = readTurbidity();
  updateFlow();
  updateFloat();

  // startup lock: >= 10 s AND two good ultrasonic readings in a row
  if (!controlEnabled && millis() - bootMs >= STARTUP_LOCK_MS && consecutiveValid >= 2) {
    controlEnabled = true;
    Serial.println("[control] startup lock released - automatic control enabled");
    publishNow = true;
  }
  control();

  // LEDs
  digitalWrite(PIN_LED_LOW, (levelValid && levelPct <= LOW_LEVEL_PCT) ? HIGH : LOW);
  digitalWrite(PIN_LED_HIGH, ((levelValid && levelPct >= HIGH_LEVEL_PCT) || floatFull) ? HIGH : LOW);

  checkAlarms();

  // LCD
  showRow0();
  lcd.setCursor(0, 1);
  lcd.print(pumpText());
  showLevel();

  // Serial
  Serial.printf("Level %d %% (%.2f cm, %s) | float %s (pin %s, noise blips %lu) | mode %s pump %s%s%s | TDS %.0f | Turb %.0f NTU (%.3f V) | "
                "T1 %.2f T2 %.2f | in %.2f L/min (%.3f L, %lu pulses) out %.2f L/min (%.3f L, %lu pulses)%s | WiFi %s MQTT %s\n",
                levelPct, lastDistanceCm, levelValid ? "ok" : "INVALID",
                floatFull ? "FULL" : "not full",
                digitalRead(PIN_FLOAT) == HIGH ? "HIGH" : "LOW", (unsigned long)floatGlitches,
                modeName(pumpMode), pumpOn ? "ON" : "OFF",
                filling ? " (filling)" : "", controlEnabled ? "" : " [startup lock]",
                tdsPpm, turbNtu, turbVolts, temp1C, temp2C,
                flowInLpm, totalInL, (unsigned long)flowPulsesIn,
                flowOutLpm, totalOutL, (unsigned long)flowPulsesOut,
                USE_FLOW_OUT_READING ? "" : " [fixed]",
                WiFi.status() == WL_CONNECTED ? "ok" : "--", mqtt.connected() ? "ok" : "--");

  waitMs(500);
}
