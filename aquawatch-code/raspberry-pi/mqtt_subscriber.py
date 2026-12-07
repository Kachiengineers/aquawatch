import json
import sqlite3
from datetime import datetime, timezone

import paho.mqtt.client as mqtt

from database import initialise_database, save_reading, update_leak_event

BROKER = "localhost"
PORT = 1883
TOPIC = "water-monitoring/tank/telemetry"


def on_connect(client, userdata, flags, reason_code, properties):
    print(f"Connected to MQTT broker: {reason_code}")
    client.subscribe(TOPIC)


def on_message(client, userdata, message):
    try:
        reading = json.loads(message.payload.decode())

        # The ESP32 sends "timestamp": null until it has internet time (NTP).
        # Stamp those readings with the Pi's clock so they are not rejected.
        if not reading.get("timestamp"):
            reading["timestamp"] = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

        save_reading(reading)
        leak_result = update_leak_event()

        print("\n--- WATER TANK TELEMETRY SAVED ---")
        for key, value in reading.items():
            print(f"{key}: {value}")

        if leak_result["transition"] == "started":
            print("LEAK EVENT STARTED: continuous outlet flow detected.")
        elif leak_result["transition"] == "cleared":
            print("LEAK EVENT CLEARED: continuous flow ended.")

    except (json.JSONDecodeError, KeyError, TypeError, ValueError, sqlite3.Error) as error:
        print(f"Error processing reading: {error}")


initialise_database()

client = mqtt.Client(
    callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
    client_id="water-tank-subscriber"
)

client.on_connect = on_connect
client.on_message = on_message

client.connect(BROKER, PORT, 60)

print(f"Listening on: {TOPIC}")
print("Incoming readings will be saved to SQLite.")

client.loop_forever()
