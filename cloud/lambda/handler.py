"""Evaluate garden telemetry and publish actuator targets to AWS IoT Core."""
import json
import os

import boto3


IOT_DATA = boto3.client(
    "iot-data",
    endpoint_url=os.environ["IOT_DATA_ENDPOINT"],
)
COMMAND_TOPIC = os.environ.get("COMMAND_TOPIC", "maison/jardin/command")
VERY_LOW = int(os.environ.get("SOIL_VERY_LOW", "20"))
LOW = int(os.environ.get("SOIL_LOW", "40"))
GOOD = int(os.environ.get("SOIL_GOOD", "70"))
DARK_LUX = float(os.environ.get("DARK_LUX", "200"))


def decide_pump(data):
    soil = int(data.get("soil_percent", 0))
    rainy = bool(data.get("rain_detected", False))
    lux = float(data.get("light_lux", 999999))
    target = str(data.get("watering_target", "NONE")).upper()
    mode = str(data.get("pump_mode", "AUTO")).upper()

    # Rain is a hard interlock and takes precedence over every pump mode.
    if rainy:
        return False, "rain_detected", "NONE"
    if mode == "ON":
        return True, "manual_on", "NONE"
    if mode == "OFF":
        return False, "manual_off", "NONE"
    if soil >= GOOD:
        return False, "soil_very_good", "NONE"
    if target == "LOW":
        if soil >= LOW:
            return False, "low_target_reached", "NONE"
        return True, "very_dry_cycle", "LOW"
    if soil <= VERY_LOW:
        return True, "soil_very_dry", "LOW"
    if target == "GOOD":
        if lux >= DARK_LUX:
            return False, "light_sufficient", "NONE"
        return True, "watering_until_very_good", "GOOD"
    if soil < LOW and lux < DARK_LUX:
        return True, "soil_low_dark", "GOOD"
    return False, "no_irrigation_needed", "NONE"


def lambda_handler(event, context):
    if isinstance(event, str):
        event = json.loads(event)
    pump_on, reason, target = decide_pump(event)
    requested_pump_mode = str(event.get("pump_mode", "AUTO")).upper()
    effective_pump_mode = "OFF" if reason == "rain_detected" and requested_pump_mode == "ON" else requested_pump_mode
    led_mode = str(event.get("led_mode", "OFF")).upper()
    led_on = bool(event.get("led_on", False)) if led_mode == "AUTO" else led_mode == "ON"
    command = {
        "pump": "ON" if pump_on else "OFF",
        "pump_mode": effective_pump_mode,
        "watering_target": target,
        "led_mode": led_mode,
        "reason": reason,
    }
    IOT_DATA.publish(
        topic=COMMAND_TOPIC,
        qos=1,
        payload=json.dumps(command, separators=(",", ":")).encode("utf-8"),
    )
    return {"statusCode": 200, "command": command}


def command_handler(event, context):
    """Manual command entry point; expose only behind an authenticated API."""
    body = event.get("body", event)
    if isinstance(body, str):
        body = json.loads(body)
    pump = str(body.get("pump_mode", "AUTO")).upper()
    led = str(body.get("led_mode", "OFF")).upper()
    if pump not in {"AUTO", "ON", "OFF"} or led not in {"AUTO", "ON", "OFF"}:
        return {"statusCode": 400, "error": "pump_mode/led_mode must be AUTO, ON or OFF"}
    command = {"pump_mode": pump, "led_mode": led, "watering_target": "NONE", "reason": "manual_command"}
    if pump != "AUTO":
        command["pump"] = pump
    IOT_DATA.publish(
        topic=COMMAND_TOPIC,
        qos=1,
        payload=json.dumps(command, separators=(",", ":")).encode("utf-8"),
    )
    return {"statusCode": 200, "command": command}
