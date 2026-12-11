"""Local replacement for the GardenController Lambda.

Connects to AWS IoT Core using a dedicated X.509 certificate, evaluates each
garden telemetry message, and publishes the resulting actuator command. The
optional S3 archive uses the current AWS CLI credential chain (Learner Lab
credentials must be active in this machine's environment/profile).
"""

from __future__ import annotations

import argparse
import ipaddress
import json
import logging
import math
import os
import queue
import signal
import sys
import threading
import time
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import boto3
import paho.mqtt.client as mqtt
from paho.mqtt.enums import CallbackAPIVersion

LOG = logging.getLogger("garden-controller")
TELEMETRY_TOPIC = "maison/jardin/telemetry"
COMMAND_TOPIC = "maison/jardin/command"


def validate_telemetry(data: dict[str, Any]) -> str | None:
    """Reject console/test messages and malformed data before irrigation logic."""
    required = (
        "device_id", "soil_percent", "rain_percent", "rain_detected",
        "light_lux", "pump_on", "led_on", "pump_mode", "led_mode",
        "watering_target",
    )
    missing = [field for field in required if field not in data]
    if missing:
        return "champs manquants: " + ", ".join(missing)
    if data["device_id"] != "garden-esp32":
        return "device_id différent de garden-esp32"

    for field in ("soil_percent", "rain_percent", "light_lux"):
        value = data[field]
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
            return f"{field} doit être numérique et fini"
    if not 0 <= data["soil_percent"] <= 100:
        return "soil_percent hors plage 0..100"
    if not 0 <= data["rain_percent"] <= 100:
        return "rain_percent hors plage 0..100"
    if data["light_lux"] < 0:
        return "light_lux négatif"

    for field in ("rain_detected", "pump_on", "led_on"):
        if data[field] not in (0, 1, False, True):
            return f"{field} doit valoir 0 ou 1"
    if str(data["pump_mode"]).upper() not in {"AUTO", "ON", "OFF"}:
        return "pump_mode invalide"
    if str(data["led_mode"]).upper() not in {"AUTO", "ON", "OFF"}:
        return "led_mode invalide"
    if str(data["watering_target"]).upper() not in {"NONE", "LOW", "GOOD"}:
        return "watering_target invalide"
    return None


def decide_pump(data: dict[str, Any], *, very_low: int, low: int, good: int,
                dark_lux: float) -> tuple[bool, str, str]:
    """Mirror the project rules: rain interlock, manual mode, then auto mode."""
    soil = int(data.get("soil_percent", 0))
    rainy = bool(data.get("rain_detected", False)) or int(data.get("rain_percent", 0)) >= 20
    lux = float(data.get("light_lux", 999999))
    target = str(data.get("watering_target", "NONE")).upper()
    mode = str(data.get("pump_mode", "AUTO")).upper()

    if rainy:
        return False, "rain_detected", "NONE"
    if mode == "ON":
        return True, "manual_on", "NONE"
    if mode == "OFF":
        return False, "manual_off", "NONE"
    if soil >= good:
        return False, "soil_very_good", "NONE"
    if target == "LOW":
        return (False, "low_target_reached", "NONE") if soil >= low else (True, "very_dry_cycle", "LOW")
    if soil <= very_low:
        return True, "soil_very_dry", "LOW"
    if target == "GOOD":
        if lux >= dark_lux:
            return False, "light_sufficient", "NONE"
        return True, "watering_until_very_good", "GOOD"
    if soil < low and lux < dark_lux:
        return True, "soil_low_dark", "GOOD"
    return False, "no_irrigation_needed", "NONE"


class GardenController:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.outgoing: queue.Queue[dict[str, str]] = queue.Queue()
        self.manual: queue.Queue[dict[str, str] | None] = queue.Queue()
        self.stop = threading.Event()
        self.led_state_lock = threading.Lock()
        self.led_state = False
        self.s3 = boto3.client("s3", region_name=args.region) if args.s3_bucket else None
        if self.s3:
            LOG.info("Archivage S3 activé: s3://%s/jardin/", args.s3_bucket)
        else:
            LOG.warning("Archivage S3 désactivé: GARDEN_ARCHIVE_BUCKET est absent")
        self.client = mqtt.Client(CallbackAPIVersion.VERSION2, client_id=args.client_id)
        self.client.tls_set(ca_certs=args.ca, certfile=args.cert, keyfile=args.key)
        self.client.on_connect = self.on_connect
        self.client.on_message = self.on_message
        self.client.on_disconnect = self.on_disconnect

    def on_connect(self, client: mqtt.Client, _userdata: Any, _flags: Any,
                   reason_code: Any, _properties: Any) -> None:
        if reason_code.is_failure:
            LOG.error("Connexion AWS IoT refusée: %s", reason_code)
            return
        LOG.info("Connecté à AWS IoT Core; abonnement à %s", self.args.telemetry_topic)
        client.subscribe(self.args.telemetry_topic, qos=1)

    def on_disconnect(self, _client: mqtt.Client, _userdata: Any, _flags: Any,
                      reason_code: Any, _properties: Any) -> None:
        if not self.stop.is_set():
            LOG.warning("Connexion MQTT interrompue (%s); reconnexion automatique", reason_code)

    def on_message(self, client: mqtt.Client, _userdata: Any, msg: mqtt.MQTTMessage) -> None:
        try:
            data = json.loads(msg.payload.decode("utf-8"))
            if not isinstance(data, dict):
                raise ValueError("Le message JSON doit être un objet")
        except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as exc:
            LOG.warning("Message ignoré sur %s: %s", msg.topic, exc)
            return

        invalid_reason = validate_telemetry(data)
        if invalid_reason:
            LOG.warning("Télémétrie refusée sur %s (%s); commande de pompe OFF envoyée",
                        msg.topic, invalid_reason)
            # A test or malformed message must never look like 0% soil and
            # start watering. Fail safe while keeping the LED mode untouched.
            self.outgoing.put({
                "pump": "OFF",
                "pump_mode": "OFF",
                "watering_target": "NONE",
                "reason": "invalid_telemetry",
            })
            return

        with self.led_state_lock:
            self.led_state = bool(data["led_on"])

        now = datetime.now(timezone.utc)
        data["event_time"] = int(now.timestamp() * 1000)

        pump_on, reason, target = decide_pump(
            data, very_low=self.args.very_low, low=self.args.low,
            good=self.args.good, dark_lux=self.args.dark_lux,
        )
        requested_mode = str(data.get("pump_mode", "AUTO")).upper()
        effective_mode = "OFF" if reason == "rain_detected" and requested_mode == "ON" else requested_mode
        led_mode = str(data.get("led_mode", "OFF")).upper()
        command = {
            "pump": "ON" if pump_on else "OFF",
            "pump_mode": effective_mode,
            "watering_target": target,
            "led_mode": led_mode,
            "reason": reason,
        }
        self.outgoing.put(command)
        # Queue the actuator response before the optional network call to S3.
        self.archive(data, now)
        LOG.info("Sol=%s%% pluie=%s lumière=%s lux → pompe=%s (%s)",
                 data.get("soil_percent", "?"), data.get("rain_percent", "?"),
                 data.get("light_lux", "?"), command["pump"], reason)

    def archive(self, data: dict[str, Any], now: datetime) -> None:
        encoded = json.dumps(data, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        if self.args.jsonl:
            Path(self.args.jsonl).parent.mkdir(parents=True, exist_ok=True)
            with open(self.args.jsonl, "ab") as stream:
                stream.write(encoded + b"\n")
        if self.s3:
            key = f"jardin/{now:%Y/%m/%d}/{now:%H%M%S}-{time.time_ns()}.json"
            try:
                self.s3.put_object(Bucket=self.args.s3_bucket, Key=key, Body=encoded,
                                   ContentType="application/json")
                LOG.info("Mesure archivée dans s3://%s/%s", self.args.s3_bucket, key)
            except Exception as exc:  # Keep irrigation running if optional archive access is denied.
                LOG.error("Archivage S3 impossible (%s); copie locale conservée", exc)

    def publish_command(self, command: dict[str, str]) -> None:
        result = self.client.publish(self.args.command_topic,
                                     json.dumps(command, separators=(",", ":")), qos=1)
        if result.rc != mqtt.MQTT_ERR_SUCCESS:
            LOG.error("Échec de publication MQTT: code %s", result.rc)
        else:
            LOG.info("Commande publiée: %s", json.dumps(command, ensure_ascii=False))

    def start_control_api(self) -> ThreadingHTTPServer:
        controller = self

        def is_local_web_origin(origin: str) -> bool:
            """Allow browser requests only from HTTP origins on this computer."""
            try:
                parsed = urlsplit(origin)
                host = parsed.hostname
                if parsed.scheme != "http" or not host or parsed.username or parsed.password:
                    return False
                if host.lower() == "localhost" or host.lower().endswith(".localhost"):
                    return True
                return ipaddress.ip_address(host).is_loopback
            except ValueError:
                return False

        class Handler(BaseHTTPRequestHandler):
            def end_headers(self) -> None:
                origin = self.headers.get("Origin", "")
                if is_local_web_origin(origin):
                    self.send_header("Access-Control-Allow-Origin", origin)
                    self.send_header("Vary", "Origin")
                    self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
                    requested_headers = {
                        header.strip().lower()
                        for header in self.headers.get("Access-Control-Request-Headers", "").split(",")
                        if header.strip()
                    }
                    if requested_headers.issubset({"content-type", "accept"}):
                        self.send_header(
                            "Access-Control-Allow-Headers",
                            ", ".join(sorted(requested_headers)) or "Content-Type",
                        )
                    if self.headers.get("Access-Control-Request-Private-Network", "").lower() == "true":
                        self.send_header("Access-Control-Allow-Private-Network", "true")
                super().end_headers()

            def reply(self, status: int, body: dict[str, Any]) -> None:
                encoded = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(encoded)))
                self.end_headers()
                self.wfile.write(encoded)

            def do_OPTIONS(self) -> None:
                self.log_message(
                    "prérequête CORS origin=%r requested_headers=%r private_network=%r",
                    self.headers.get("Origin", ""),
                    self.headers.get("Access-Control-Request-Headers", ""),
                    self.headers.get("Access-Control-Request-Private-Network", ""),
                )
                self.send_response(204)
                self.end_headers()

            def do_GET(self) -> None:
                if urlsplit(self.path).path != "/api/led":
                    self.reply(404, {"error": "not_found"})
                    return
                with controller.led_state_lock:
                    state = controller.led_state
                self.reply(200, {"led_on": state})

            def do_POST(self) -> None:
                if urlsplit(self.path).path != "/api/led/toggle":
                    self.reply(404, {"error": "not_found"})
                    return
                if not controller.client.is_connected():
                    self.reply(503, {"error": "esp32_controller_offline"})
                    return
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                    if length > 2048:
                        self.reply(413, {"error": "payload_too_large"})
                        return
                    if length:
                        json.loads(self.rfile.read(length).decode("utf-8"))
                except (ValueError, UnicodeDecodeError, json.JSONDecodeError):
                    self.reply(400, {"error": "invalid_json"})
                    return

                with controller.led_state_lock:
                    controller.led_state = not controller.led_state
                    state = controller.led_state
                mode = "ON" if state else "OFF"
                controller.manual.put({"led_mode": mode, "reason": "grafana_led_toggle"})
                self.reply(202, {"accepted": True, "led_on": state, "led_mode": mode})

            def log_message(self, fmt: str, *args: Any) -> None:
                LOG.info("Grafana LED API: " + fmt, *args)

        server = ThreadingHTTPServer((self.args.control_host, self.args.control_port), Handler)
        threading.Thread(target=server.serve_forever, name="garden-control-api", daemon=True).start()
        LOG.info("API de commande Grafana active sur http://%s:%s",
                 self.args.control_host, self.args.control_port)
        return server

    def run(self) -> None:
        control_api = self.start_control_api()
        try:
            self.client.connect(self.args.endpoint, self.args.port, keepalive=60)
            self.client.loop_start()
            if sys.stdin.isatty():
                threading.Thread(target=self.read_manual_input, daemon=True).start()
            while not self.stop.is_set():
                try:
                    command = self.outgoing.get(timeout=0.25)
                    self.publish_command(command)
                except queue.Empty:
                    pass
                try:
                    manual = self.manual.get_nowait()
                    if manual is None:
                        self.stop.set()
                    else:
                        self.publish_command(manual)
                except queue.Empty:
                    pass
        finally:
            self.client.disconnect()
            self.client.loop_stop()
            control_api.shutdown()
            control_api.server_close()

    def read_manual_input(self) -> None:
        # A dedicated thread keeps this portable to Windows terminals.
        while not self.stop.is_set():
            try:
                words = input().strip().upper().split()
            except EOFError:
                return
            if not words:
                continue
            if words[0] == "PUMP" and len(words) == 2 and words[1] in {"ON", "OFF", "AUTO"}:
                self.manual.put({"pump_mode": words[1], "led_mode": "AUTO", "watering_target": "NONE", "reason": "local_manual"})
            elif words[0] == "LED" and len(words) == 2 and words[1] in {"ON", "OFF", "AUTO"}:
                self.manual.put({"pump_mode": "AUTO", "led_mode": words[1], "watering_target": "NONE", "reason": "local_manual"})
            elif words[0] in {"Q", "QUIT", "EXIT"}:
                self.manual.put(None)
                return
            else:
                print("Commandes : PUMP ON|OFF|AUTO, LED ON|OFF|AUTO, QUIT", flush=True)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Contrôleur local MQTT du jardin intelligent")
    parser.add_argument("--endpoint", default=os.getenv("AWS_IOT_ENDPOINT"), help="Endpoint ATS AWS IoT, sans https://")
    parser.add_argument("--region", default=os.getenv("AWS_REGION", "us-east-1"))
    parser.add_argument("--ca", default=os.getenv("AWS_IOT_CA", "cloud/certs/AmazonRootCA1.pem"))
    parser.add_argument("--cert", default=os.getenv("AWS_IOT_CERT", "cloud/certs/controller-certificate.pem.crt"))
    parser.add_argument("--key", default=os.getenv("AWS_IOT_KEY", "cloud/certs/controller-private.pem.key"))
    parser.add_argument("--client-id", default="garden-local-controller")
    parser.add_argument("--port", type=int, default=8883)
    parser.add_argument("--telemetry-topic", default=TELEMETRY_TOPIC)
    parser.add_argument("--command-topic", default=COMMAND_TOPIC)
    parser.add_argument("--s3-bucket", default=os.getenv("GARDEN_ARCHIVE_BUCKET"), help="Bucket d’archive; facultatif")
    parser.add_argument("--jsonl", default="data/garden-telemetry.jsonl", help="Archive locale si aucun bucket S3 n’est défini")
    parser.add_argument("--very-low", type=int, default=20)
    parser.add_argument("--low", type=int, default=40)
    parser.add_argument("--good", type=int, default=70)
    parser.add_argument("--dark-lux", type=float, default=200)
    parser.add_argument("--control-host", default=os.getenv("GARDEN_CONTROL_HOST", "127.0.0.1"))
    parser.add_argument("--control-port", type=int, default=int(os.getenv("GARDEN_CONTROL_PORT", "8765")))
    args = parser.parse_args()
    if not args.endpoint:
        parser.error("indiquer --endpoint ou définir AWS_IOT_ENDPOINT")
    for label, path in (("CA", args.ca), ("certificat", args.cert), ("clé privée", args.key)):
        if not Path(path).is_file():
            parser.error(f"fichier {label} introuvable: {path}")
    if not (0 <= args.very_low < args.low < args.good <= 100):
        parser.error("seuils invalides: 0 <= very-low < low < good <= 100")
    return args


def main() -> None:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    controller = GardenController(parse_args())
    signal.signal(signal.SIGINT, lambda *_: controller.stop.set())
    signal.signal(signal.SIGTERM, lambda *_: controller.stop.set())
    print("Contrôleur actif. Commandes : PUMP ON|OFF|AUTO, LED ON|OFF|AUTO, QUIT", flush=True)
    controller.run()


if __name__ == "__main__":
    main()
