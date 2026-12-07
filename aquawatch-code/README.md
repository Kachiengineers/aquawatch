# AquaWatch: Smart Water Tank Monitor

Team 1, 04-645 Internet of Things, Carnegie Mellon University Africa.

AquaWatch is an ESP32-based IoT system that keeps a water tank filled automatically and safely, monitors water quality (TDS, turbidity, temperature) and flow, and reports everything over MQTT to a Raspberry Pi. On the Pi, a database stores the readings and a web dashboard shows them live.

```
ESP32 ──Wi-Fi/MQTT──► Mosquitto (Pi) ──► mqtt_subscriber.py ──► SQLite ──► FastAPI (port 8000)
                           │
                           └──WebSockets (9001)──► Dashboard (live view + pump control)
```

## Repository layout

| Folder | Contents |
|---|---|
| `esp32/aquawatch/` | ESP32 firmware (Arduino IDE sketch) |
| `raspberry-pi/` | MQTT subscriber, SQLite database layer, FastAPI backend |
| `dashboard/` | Web dashboard (single HTML file) |

## Features

- **Automatic refill (AUTO mode):** the pump starts when the level falls to 30% or below and stops when the float switch reports full.
- **Pump modes:** AUTO / MANUAL_ON / MANUAL_OFF, cycled by a push button or set from the dashboard (MQTT commands `ON`, `OFF`, `AUTO`).
- **Safety rules that override every ON request:**
  - a 10 s startup lock, released only after two valid ultrasonic readings;
  - float switch FULL cuts the relay at once (FULL must hold for 50 ms, so pump motor noise is ignored);
  - the pump is locked out when there has been no valid level reading for 5 s.
- **Leak detection:** outlet flow of at least 1 L/min for 60 s, on the ESP32 (buzzer) and on the Pi (stored leak events).
- **Water-quality alarms:** the buzzer sounds when turbidity is above 2000 NTU or TDS is above 500 ppm.
- **Local display:** 16x2 LCD, three LEDs (low level, high level, pump), and a buzzer.
- **Telemetry:** JSON every 5 s; the online/offline status uses the MQTT last-will message.

### Buzzer patterns

| Event | Sound |
|---|---|
| Tank low (≤30%) | 2 long beeps |
| Tank full | 3 short beeps |
| Leak suspected | 5 quick beeps |
| Cloudy water | 4 medium beeps |
| TDS above 500 ppm | 1 long beep |

## Hardware and wiring (ESP32)

| Part | Connection |
|---|---|
| HC-SR04 ultrasonic | TRIG GPIO17, ECHO GPIO16 |
| Float switch | GPIO5 to GND (internal pull-up) |
| Push button | GPIO4 to GND (internal pull-up) |
| Relay (pump) | GPIO18 (HIGH = pump on) |
| LEDs (low / high / pump) | GPIO2 / GPIO23 / GPIO15, each through 220–330 Ω |
| Buzzer (active) | GPIO19 |
| LCD 16x2 I2C (0x27) | SDA GPIO21, SCL GPIO22 |
| TDS sensor | Signal to GPIO34, powered from 3V3 |
| Turbidity sensor | Signal through a 10k/20k divider to GPIO35, powered from 5V |
| DS18B20 temperature probes ×2 | GPIO32 (T1), GPIO33 (T2), each with 4.7k pull-up to 3V3 |
| YF-S401 flow sensors ×2 | Inlet GPIO36, outlet GPIO39, each through a 10k/20k divider, powered from 5V |

## Setup

### 1. ESP32 firmware
1. In the Arduino IDE, install the ESP32 board package and these libraries: **PubSubClient** (Nick O'Leary), **LiquidCrystal I2C**, **OneWire**, **DallasTemperature**.
2. Open `esp32/aquawatch/aquawatch.ino` and fill in `WIFI_SSID`, `WIFI_PASS`, `MQTT_PASS`, and `MQTT_HOST` (the Pi's IP address). **Never commit real passwords.**
3. Board: **ESP32 Dev Module**. Upload, then open Serial Monitor at 115200 baud.

### 2. Raspberry Pi
1. Install Mosquitto with:
   - a password-protected listener on **1884** for the ESP32 (user `esp32_water`),
   - a WebSockets listener on **9001** for the dashboard,
   - a local listener on **1883** for the subscriber.
2. Set up Python:
   ```bash
   python3 -m venv venv
   source venv/bin/activate
   pip install -r raspberry-pi/requirements.txt
   ```
3. Start the services from the `raspberry-pi/` folder:
   ```bash
   python mqtt_subscriber.py
   ```
   ```bash
   uvicorn main:app --host 0.0.0.0 --port 8000
   ```

### 3. Dashboard
Copy `dashboard/aquawatch_dashboard.html` to `raspberry-pi/static/` and open `http://<pi-ip>:8000/dashboard`. You can also open the file directly in a browser on the same network.

## API (FastAPI, port 8000)

| Endpoint | Returns |
|---|---|
| `/api/system-status` | Whether telemetry is live or stale |
| `/api/latest` | The newest stored reading |
| `/api/readings?limit=N` | The last N readings |
| `/api/leak-status` | Leak check over the last 12 readings |
| `/api/leak-events` | Leak event history |
| `/api/analytics` | Seven-day water use and estimated days remaining |
| `/docs` | Interactive API documentation |

## Calibration

| Sensor | Status |
|---|---|
| Ultrasonic | 19 cm = 0%, 3 cm = 100% (measured on our tank) |
| Turbidity | Clean water = 4.63 V, used as the 0 NTU reference |
| TDS | Uncalibrated (`TDS_K = 1.0`); the formula is temperature-compensated using T1 |
| Flow | Manufacturer constant of 5880 pulses/L (`FLOW_K = 98`) |

## Known limitations

- Pump motor noise creates false outlet pulses and shifts the analog readings. Outlet flow is therefore ignored while the pump runs. The proper fix is a separate pump power supply.
- Readings sent while the Pi is offline are not buffered.
- The broker does not use TLS yet.
