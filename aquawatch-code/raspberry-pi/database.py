import sqlite3

DATABASE = "water_monitoring.db"
LEAK_WINDOW_READINGS = 12
LEAK_THRESHOLD_LPM = 1.0


def initialise_database():
    connection = sqlite3.connect(DATABASE)

    connection.execute("""
        CREATE TABLE IF NOT EXISTS tank_readings (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp TEXT NOT NULL,
            tank_id TEXT NOT NULL,
            water_level_percent REAL,
            inlet_flow_lpm REAL,
            outlet_flow_lpm REAL,
            tds_ppm REAL,
            temperature_c REAL
        )
    """)

    connection.execute("""
        CREATE TABLE IF NOT EXISTS leak_events (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            tank_id TEXT NOT NULL,
            started_at TEXT NOT NULL,
            last_updated_at TEXT NOT NULL,
            ended_at TEXT,
            status TEXT NOT NULL,
            minimum_flow_lpm REAL NOT NULL,
            average_flow_lpm REAL NOT NULL,
            detection_readings INTEGER NOT NULL
        )
    """)

    connection.commit()
    connection.close()

    print("Database initialised successfully.")


def save_reading(reading):
    connection = sqlite3.connect(DATABASE)
    try:
        _insert_reading(connection, reading)
        connection.commit()
    finally:
        connection.close()   # always close, even if the insert fails (else the DB stays locked)


def _insert_reading(connection, reading):
    connection.execute("""
        INSERT INTO tank_readings (
            timestamp,
            tank_id,
            water_level_percent,
            inlet_flow_lpm,
            outlet_flow_lpm,
            tds_ppm,
            temperature_c
        )
        VALUES (?, ?, ?, ?, ?, ?, ?)
    """, (
        reading["timestamp"],
        reading["tank_id"],
        reading["water_level_percent"],
        reading["inlet_flow_lpm"],
        reading["outlet_flow_lpm"],
        reading["tds_ppm"],
        reading["temperature_c"]
    ))


def update_leak_event():
    connection = sqlite3.connect(DATABASE)
    connection.row_factory = sqlite3.Row

    latest = connection.execute("""
        SELECT timestamp, tank_id
        FROM tank_readings
        ORDER BY id DESC
        LIMIT 1
    """).fetchone()

    if latest is None:
        connection.close()
        return {"transition": None, "leak_detected": False}

    readings = connection.execute("""
        SELECT timestamp, outlet_flow_lpm
        FROM tank_readings
        WHERE tank_id = ?
        ORDER BY id DESC
        LIMIT ?
    """, (latest["tank_id"], LEAK_WINDOW_READINGS)).fetchall()

    active_event = connection.execute("""
        SELECT *
        FROM leak_events
        WHERE tank_id = ? AND status = 'active'
        ORDER BY id DESC
        LIMIT 1
    """, (latest["tank_id"],)).fetchone()

    if len(readings) < LEAK_WINDOW_READINGS:
        connection.close()
        return {"transition": None, "leak_detected": False}

    flows = [float(reading["outlet_flow_lpm"] or 0) for reading in readings]
    minimum_flow = min(flows)
    average_flow = sum(flows) / len(flows)
    leak_detected = minimum_flow >= LEAK_THRESHOLD_LPM
    transition = None

    if leak_detected and active_event is None:
        connection.execute("""
            INSERT INTO leak_events (
                tank_id,
                started_at,
                last_updated_at,
                ended_at,
                status,
                minimum_flow_lpm,
                average_flow_lpm,
                detection_readings
            )
            VALUES (?, ?, ?, NULL, 'active', ?, ?, ?)
        """, (
            latest["tank_id"],
            readings[-1]["timestamp"],
            latest["timestamp"],
            minimum_flow,
            average_flow,
            LEAK_WINDOW_READINGS
        ))
        transition = "started"

    elif leak_detected and active_event is not None:
        event_minimum = min(
            float(active_event["minimum_flow_lpm"]),
            minimum_flow
        )
        connection.execute("""
            UPDATE leak_events
            SET last_updated_at = ?,
                minimum_flow_lpm = ?,
                average_flow_lpm = ?,
                detection_readings = ?
            WHERE id = ?
        """, (
            latest["timestamp"],
            event_minimum,
            average_flow,
            LEAK_WINDOW_READINGS,
            active_event["id"]
        ))

    elif not leak_detected and active_event is not None:
        connection.execute("""
            UPDATE leak_events
            SET last_updated_at = ?,
                ended_at = ?,
                status = 'cleared'
            WHERE id = ?
        """, (
            latest["timestamp"],
            latest["timestamp"],
            active_event["id"]
        ))
        transition = "cleared"

    connection.commit()
    connection.close()

    return {
        "transition": transition,
        "leak_detected": leak_detected,
        "minimum_flow_lpm": round(minimum_flow, 2),
        "average_flow_lpm": round(average_flow, 2)
    }


if __name__ == "__main__":
    initialise_database()
