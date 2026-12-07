import sqlite3
from datetime import datetime, timedelta, timezone

from fastapi import FastAPI, Query
from fastapi.responses import FileResponse

DATABASE = "water_monitoring.db"
SAMPLE_INTERVAL_SECONDS = 5
STALE_AFTER_SECONDS = 20

app = FastAPI(
    title="Water Monitoring API",
    description="API for household and campus water tank monitoring",
    version="1.1.0"
)


def get_database_connection():
    connection = sqlite3.connect(DATABASE)
    connection.row_factory = sqlite3.Row
    return connection


@app.get("/")
def home():
    return {
        "message": "Water Monitoring API is running",
        "status": "online"
    }


@app.get("/dashboard", include_in_schema=False)
def dashboard():
    return FileResponse("static/aquawatch_dashboard.html")


@app.get("/health")
def health():
    return {"status": "healthy"}


@app.get("/api/system-status")
def get_system_status():
    connection = get_database_connection()

    latest = connection.execute("""
        SELECT timestamp, tank_id
        FROM tank_readings
        ORDER BY id DESC
        LIMIT 1
    """).fetchone()

    connection.close()

    if latest is None:
        return {
            "api_status": "online",
            "telemetry_status": "unavailable",
            "tank_id": None,
            "last_reading_timestamp": None,
            "age_seconds": None,
            "stale_after_seconds": STALE_AFTER_SECONDS
        }

    try:
        reading_time = datetime.fromisoformat(
            latest["timestamp"].replace("Z", "+00:00")
        )
        if reading_time.tzinfo is None:
            reading_time = reading_time.replace(tzinfo=timezone.utc)
        age_seconds = max(
            0.0,
            (datetime.now(timezone.utc) - reading_time).total_seconds()
        )
    except (TypeError, ValueError):
        age_seconds = None

    telemetry_is_live = (
        age_seconds is not None
        and age_seconds <= STALE_AFTER_SECONDS
    )

    return {
        "api_status": "online",
        "telemetry_status": "live" if telemetry_is_live else "stale",
        "tank_id": latest["tank_id"],
        "last_reading_timestamp": latest["timestamp"],
        "age_seconds": (
            round(age_seconds, 1)
            if age_seconds is not None else None
        ),
        "stale_after_seconds": STALE_AFTER_SECONDS
    }


@app.get("/api/latest")
def get_latest_reading():
    connection = get_database_connection()

    reading = connection.execute("""
        SELECT * FROM tank_readings
        ORDER BY id DESC
        LIMIT 1
    """).fetchone()

    connection.close()

    if reading is None:
        return {"message": "No readings available"}

    return dict(reading)


@app.get("/api/readings")
def get_readings(limit: int = Query(default=20, ge=1, le=500)):
    connection = get_database_connection()

    readings = connection.execute("""
        SELECT * FROM tank_readings
        ORDER BY id DESC
        LIMIT ?
    """, (limit,)).fetchall()

    connection.close()

    return {
        "count": len(readings),
        "readings": [dict(reading) for reading in readings]
    }


@app.get("/api/leak-status")
def get_leak_status():
    connection = get_database_connection()

    readings = connection.execute("""
        SELECT timestamp, outlet_flow_lpm
        FROM tank_readings
        ORDER BY id DESC
        LIMIT 12
    """).fetchall()

    connection.close()

    flows = [
        float(reading["outlet_flow_lpm"] or 0)
        for reading in readings
    ]

    if len(flows) < 12:
        return {
            "status": "insufficient_data",
            "leak_detected": False,
            "readings_checked": len(flows),
            "message": "At least 12 readings are required."
        }

    minimum_flow = min(flows)
    average_flow = sum(flows) / len(flows)
    leak_detected = minimum_flow >= 1.0

    return {
        "status": "possible_leak" if leak_detected else "normal",
        "leak_detected": leak_detected,
        "readings_checked": len(flows),
        "minimum_outlet_flow_lpm": round(minimum_flow, 2),
        "average_outlet_flow_lpm": round(average_flow, 2),
        "rule": "Outlet flow remained at or above 1.0 L/min for 12 readings."
    }


@app.get("/api/leak-events")
def get_leak_events(limit: int = Query(default=20, ge=1, le=100)):
    connection = get_database_connection()

    events = connection.execute("""
        SELECT *
        FROM leak_events
        ORDER BY id DESC
        LIMIT ?
    """, (limit,)).fetchall()

    connection.close()

    return {
        "count": len(events),
        "events": [dict(event) for event in events]
    }


@app.get("/api/analytics")
def get_analytics():
    today = datetime.now(timezone.utc).date()
    first_day = today - timedelta(days=6)

    connection = get_database_connection()

    rows = connection.execute("""
        SELECT
            substr(timestamp, 1, 10) AS reading_day,
            COUNT(*) AS sample_count,
            SUM(COALESCE(outlet_flow_lpm, 0) * ? / 60.0) AS litres
        FROM tank_readings
        WHERE substr(timestamp, 1, 10) >= ?
        GROUP BY reading_day
        ORDER BY reading_day
    """, (SAMPLE_INTERVAL_SECONDS, first_day.isoformat())).fetchall()

    latest = connection.execute("""
        SELECT water_level_percent
        FROM tank_readings
        ORDER BY id DESC
        LIMIT 1
    """).fetchone()

    connection.close()

    stored_by_day = {
        row["reading_day"]: {
            "consumption_litres": round(float(row["litres"] or 0), 2),
            "sample_count": int(row["sample_count"] or 0)
        }
        for row in rows
    }

    daily = []
    for offset in range(7):
        day = first_day + timedelta(days=offset)
        values = stored_by_day.get(
            day.isoformat(),
            {"consumption_litres": 0.0, "sample_count": 0}
        )
        daily.append({
            "date": day.isoformat(),
            **values
        })

    days_with_data = sum(1 for item in daily if item["sample_count"] > 0)
    total_litres = sum(item["consumption_litres"] for item in daily)
    average_daily_litres = (
        total_litres / days_with_data
        if days_with_data else 0.0
    )

    today_consumption = daily[-1]["consumption_litres"]
    current_level = float(latest["water_level_percent"] or 0) if latest else 0.0
    current_volume_litres = current_level * 10.0
    estimated_days = (
        current_volume_litres / average_daily_litres
        if average_daily_litres > 0 else None
    )

    return {
        "today_consumption_litres": round(today_consumption, 2),
        "seven_day_total_litres": round(total_litres, 2),
        "seven_day_average_litres": round(average_daily_litres, 2),
        "days_with_data": days_with_data,
        "estimated_days_remaining": (
            round(estimated_days, 1)
            if estimated_days is not None else None
        ),
        "daily": daily,
        "calculation_note": (
            "Consumption integrates outlet flow using the five-second "
            "telemetry sampling interval."
        )
    }


@app.get("/mqtt.min.js", include_in_schema=False)
def mqtt_javascript():
    return FileResponse("static/mqtt.min.js", media_type="application/javascript")
