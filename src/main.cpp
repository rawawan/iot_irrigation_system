#include <Arduino.h>
#include <ArduinoJson.h>

#if __has_include("secrets.h")
#include "secrets.h"
#define AWS_CONFIGURED 1
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <espMqttClient.h>
#else
#define AWS_CONFIGURED 0
#endif

// ADC1 pins stay available while Wi-Fi is enabled.
constexpr uint8_t PIN_SOIL = 34;
constexpr uint8_t PIN_RAIN = 35; // AO du module de pluie / potentiometre Wokwi
constexpr uint8_t PIN_LIGHT = 32; // AO du module photoresistance
constexpr uint8_t PIN_PUMP = 25;
constexpr uint8_t PIN_GROW_LIGHT = 26;

constexpr int SOIL_DRY_ADC = 3200;
constexpr int SOIL_WET_ADC = 1200;
constexpr int RAIN_DRY_ADC = 3200;
constexpr int RAIN_WET_ADC = 1000;
constexpr int RAIN_DETECTED_PERCENT = 20;
constexpr uint32_t SAMPLE_INTERVAL_MS = 5000;
constexpr uint32_t MQTT_INTERVAL_MS = 30000;
// The local controller answers once per telemetry cycle. If its commands stop,
// fail safe by switching the pump off instead of falling back to local auto.
constexpr uint32_t CLOUD_COMMAND_TIMEOUT_MS = 90000;

enum class OverrideMode : uint8_t { Auto, On, Off };
enum class WateringTarget : uint8_t { None, Low, Good };
OverrideMode pumpMode = OverrideMode::Auto;
OverrideMode lightMode = OverrideMode::Off;
WateringTarget wateringTarget = WateringTarget::None;

int soilPercent = 0;
int rainPercent = 0;
float lightLux = 0;
bool rainSensorOk = false;
bool lightSensorOk = false;
bool pumpOn = false;
bool growLightOn = false;
bool cloudPumpTargetValid = false;
bool cloudPumpTarget = false;
bool cloudCommandReceived = false;
uint32_t lastCloudCommand = 0;
uint32_t lastSample = 0;
uint32_t lastPublish = 0;
uint32_t lastMqttAttempt = 0;
String commandBuffer;

#if AWS_CONFIGURED
espMqttClientSecure mqtt;
char incomingCommand[384];
#endif

int clampPercent(int value) { return constrain(value, 0, 100); }

int soilMoisturePercent(int raw) {
  // A typical capacitive probe reads higher when dry; calibrate on the real probe.
  return clampPercent(map(raw, SOIL_DRY_ADC, SOIL_WET_ADC, 0, 100));
}

float photoresistorLux(int raw) {
  // Approximation for the Wokwi LDR module (RL10=50 kOhm, gamma=0.7).
  const float voltage = static_cast<float>(raw) * 3.3f / 4095.0f;
  if (voltage <= 0.01f) return 100000.0f;
  if (voltage >= 3.29f) return 0.1f;
  const float resistance = 10000.0f * voltage / (3.3f - voltage);
  const float lux = powf((50000.0f * powf(10.0f, 0.7f)) / resistance, 1.0f / 0.7f);
  return isfinite(lux) ? constrain(lux, 0.1f, 100000.0f) : 100000.0f;
}

void printHelp() {
  Serial.println(F("Commandes: STATUS, HELP. Pompe et LED pilotees par le controleur MQTT."));
  Serial.println(F("La pompe reste arretee sans commande cloud recente; la pluie la coupe localement."));
}

void setMode(OverrideMode &mode, const String &value) {
  String normalized = value;
  normalized.trim();
  normalized.toUpperCase();
  if (normalized == "ON") mode = OverrideMode::On;
  else if (normalized == "OFF") mode = OverrideMode::Off;
  else if (normalized == "AUTO") mode = OverrideMode::Auto;
}

void handleCommand(String command) {
  command.trim();
  command.toUpperCase();
  if (command.startsWith("PUMP ")) {
    Serial.println(F("Commande pompe via le terminal du controleur local."));
  }
  else if (command.startsWith("LED ")) Serial.println(F("Commande LED via le terminal du controleur local."));
  else if (command == "STATUS") {
    Serial.printf("Sol=%d%% pluie=%d%% lumiere=%.1f lux | pompe=%s | lampe=%s\n",
                  soilPercent, rainPercent, lightLux, pumpOn ? "ON" : "OFF",
                  growLightOn ? "ON" : "OFF");
  } else if (command == "HELP") printHelp();
  else Serial.println(F("Commande inconnue. Tape HELP."));
}

void pollSerial() {
  while (Serial.available()) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\n' || c == '\r') {
      if (!commandBuffer.isEmpty()) {
        handleCommand(commandBuffer);
        commandBuffer = "";
      }
    } else if (commandBuffer.length() < 48) commandBuffer += c;
  }
}

void readSensors() {
  soilPercent = soilMoisturePercent(analogRead(PIN_SOIL));
  // The drawing shows the rain module's AO pin; a Wokwi potentiometer stands
  // in for its wet/dry output so the thresholds can be exercised interactively.
  rainPercent = clampPercent(map(analogRead(PIN_RAIN), RAIN_DRY_ADC, RAIN_WET_ADC, 0, 100));
  rainSensorOk = true;
  lightLux = photoresistorLux(analogRead(PIN_LIGHT));
  lightSensorOk = true;
}

void applyActuators() {
  const bool rainDetected = rainSensorOk && rainPercent >= RAIN_DETECTED_PERCENT;
  if (rainDetected) {
    wateringTarget = WateringTarget::None;
    cloudPumpTargetValid = false;
    // Rain is a local safety interlock even if the controller asks for ON.
    if (pumpMode == OverrideMode::On) pumpMode = OverrideMode::Off;
  }
  const bool cloudCommandFresh = cloudCommandReceived &&
                                 millis() - lastCloudCommand < CLOUD_COMMAND_TIMEOUT_MS;
  // No local watering algorithm: the controller chooses ON/OFF. The ESP32
  // only applies that command, with rain protection and a timeout fail-safe.
  pumpOn = !rainDetected && cloudCommandFresh &&
           (pumpMode == OverrideMode::On ||
            (pumpMode == OverrideMode::Auto && cloudPumpTargetValid && cloudPumpTarget));
  growLightOn = lightMode == OverrideMode::On;
  digitalWrite(PIN_PUMP, pumpOn ? HIGH : LOW);
  digitalWrite(PIN_GROW_LIGHT, growLightOn ? HIGH : LOW);
}

void printStatus() {
  const char *target = wateringTarget == WateringTarget::Low ? "LOW" :
                       wateringTarget == WateringTarget::Good ? "VERY_GOOD" : "NONE";
  Serial.printf("Sol:%d%% | pluie:%d%% | lumiere:%.1f lux | pompe:%s [%s, cible=%s] | LED:%s [%s]\n",
                soilPercent, rainPercent, lightLux,
                pumpOn ? "ON" : "OFF", pumpMode == OverrideMode::Auto ? "AUTO" : "MANUEL",
                target, growLightOn ? "ON" : "OFF", lightMode == OverrideMode::Auto ? "AUTO" : "MANUEL");
}

#if AWS_CONFIGURED
void applyMqttCommand(const uint8_t *payload, size_t length) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, length)) return;
  const char *pump = doc["pump_mode"] | "";
  const char *led = doc["led_mode"] | "";
  if (pump[0]) setMode(pumpMode, String(pump));
  if (led[0]) setMode(lightMode, String(led));
  if (pumpMode != OverrideMode::Auto) {
    wateringTarget = WateringTarget::None;
    cloudPumpTargetValid = false;
  }
  cloudCommandReceived = true;
  lastCloudCommand = millis();
  if (pumpMode == OverrideMode::Auto && doc["watering_target"].is<const char *>()) {
    const String target = doc["watering_target"].as<String>();
    if (target == "LOW") wateringTarget = WateringTarget::Low;
    else if (target == "GOOD") wateringTarget = WateringTarget::Good;
    else wateringTarget = WateringTarget::None;
  }
  if (pumpMode == OverrideMode::Auto && doc["pump"].is<const char *>()) {
    String target = doc["pump"].as<String>();
    target.toUpperCase();
    cloudPumpTargetValid = target == "ON" || target == "OFF";
    cloudPumpTarget = target == "ON";
  } else if (pumpMode == OverrideMode::Auto) {
    cloudPumpTargetValid = false;
  }
  applyActuators();
  Serial.println(F("Commande MQTT appliquee."));
}

void onMqttMessage(const espMqttClientTypes::MessageProperties &properties,
                   const char *topic, const uint8_t *payload,
                   size_t length, size_t index, size_t total) {
  (void)properties;
  if (strcmp(topic, AWS_IOT_COMMAND_TOPIC) != 0 || total >= sizeof(incomingCommand)) return;
  if (index == 0) memset(incomingCommand, 0, sizeof(incomingCommand));
  if (index + length > sizeof(incomingCommand) - 1) return;
  memcpy(incomingCommand + index, payload, length);
  if (index + length == total) applyMqttCommand(reinterpret_cast<const uint8_t *>(incomingCommand), total);
}

void onMqttConnect(bool sessionPresent) {
  (void)sessionPresent;
  Serial.println(F("MQTT: connexion AWS IoT Core reussie."));
  const uint16_t packetId = mqtt.subscribe(AWS_IOT_COMMAND_TOPIC, 1);
  if (packetId != 0) {
    Serial.printf("MQTT: abonnement QoS 1 demande (packet=%u); attente SUBACK.\n", packetId);
  } else {
    Serial.println(F("MQTT: echec de mise en file de l'abonnement."));
  }
}

void onMqttSubscribe(uint16_t packetId,
                     const espMqttClientTypes::SubscribeReturncode *returncodes,
                     size_t length) {
  if (length > 0 && returncodes[0] != espMqttClientTypes::SubscribeReturncode::FAIL) {
    Serial.printf("MQTT: abonnement confirme par AWS (SUBACK, packet=%u, QoS=%u).\n",
                  packetId, static_cast<unsigned>(returncodes[0]));
  } else {
    Serial.printf("MQTT: AWS a refuse l'abonnement (SUBACK, packet=%u).\n", packetId);
  }
}

void onMqttPublish(uint16_t packetId) {
  Serial.printf("MQTT: PUBACK recu d'AWS IoT Core (packet=%u); telemetrie livree au broker.\n", packetId);
}

void onMqttDisconnect(espMqttClientTypes::DisconnectReason reason) {
  Serial.printf("MQTT: deconnexion (raison=%u); reconnexion planifiee.\n",
                static_cast<unsigned>(reason));
}

void connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected() || millis() - lastMqttAttempt < 5000) return;
  lastMqttAttempt = millis();
  Serial.printf("MQTT: connexion a %s:%d...\n", AWS_IOT_ENDPOINT, AWS_IOT_PORT);
  if (!mqtt.connect()) Serial.println(F("MQTT: demande de connexion non demarree."));
}

void connectCloud() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 15000) delay(250);
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("Wi-Fi indisponible; la pompe reste arretee par securite."));
    return;
  }
  Serial.printf("Wi-Fi connecte; adresse IP=%s\n", WiFi.localIP().toString().c_str());
  mqtt.setServer(AWS_IOT_ENDPOINT, AWS_IOT_PORT);
  mqtt.setClientId(AWS_IOT_CLIENT_ID);
  mqtt.setKeepAlive(30);
  mqtt.setTimeout(15);
  mqtt.setCACert(AWS_ROOT_CA);
  mqtt.setCertificate(AWS_DEVICE_CERT);
  mqtt.setPrivateKey(AWS_DEVICE_PRIVATE_KEY);
  mqtt.onConnect(onMqttConnect);
  mqtt.onDisconnect(onMqttDisconnect);
  mqtt.onMessage(onMqttMessage);
  mqtt.onSubscribe(onMqttSubscribe);
  mqtt.onPublish(onMqttPublish);
  connectMqtt();
}

void publishTelemetry() {
  if (!mqtt.connected()) return;
  JsonDocument doc;
  doc["device_id"] = AWS_IOT_CLIENT_ID;
  doc["soil_percent"] = soilPercent;
  doc["rain_percent"] = rainPercent;
  doc["rain_detected"] = rainSensorOk && rainPercent >= 20 ? 1 : 0;
  doc["light_lux"] = lightLux;
  doc["pump_on"] = pumpOn ? 1 : 0;
  doc["led_on"] = growLightOn ? 1 : 0;
  doc["pump_mode"] = pumpMode == OverrideMode::Auto ? "AUTO" : pumpMode == OverrideMode::On ? "ON" : "OFF";
  doc["led_mode"] = lightMode == OverrideMode::Auto ? "AUTO" : lightMode == OverrideMode::On ? "ON" : "OFF";
  doc["watering_target"] = wateringTarget == WateringTarget::Low ? "LOW" :
                            wateringTarget == WateringTarget::Good ? "GOOD" : "NONE";
  char payload[320];
  const size_t size = serializeJson(doc, payload, sizeof(payload));
  const uint16_t packetId = mqtt.publish(AWS_IOT_TELEMETRY_TOPIC, 1, false,
                                         reinterpret_cast<const uint8_t *>(payload), size);
  if (packetId != 0) {
    Serial.printf("MQTT: telemetrie mise en file QoS 1 (packet=%u); attente PUBACK AWS.\n", packetId);
  } else {
    Serial.println(F("MQTT: publication QoS 1 refusee par le client (pas de packet ID)."));
  }
}
#endif

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  pinMode(PIN_PUMP, OUTPUT);
  pinMode(PIN_GROW_LIGHT, OUTPUT);
  digitalWrite(PIN_PUMP, LOW);
  digitalWrite(PIN_GROW_LIGHT, LOW);
  Serial.println(F("Jardin intelligent ESP32 demarre."));
  printHelp();
#if AWS_CONFIGURED
  connectCloud();
#else
  Serial.println(F("AWS non configure: ajouter include/secrets.h depuis le modele."));
#endif
}

void loop() {
  pollSerial();
#if AWS_CONFIGURED
  if (!mqtt.connected()) connectMqtt();
#endif
  const uint32_t now = millis();
  if (now - lastSample >= SAMPLE_INTERVAL_MS) {
    lastSample = now;
    readSensors();
    applyActuators();
    printStatus();
  }
  applyActuators(); // also enforces the cloud-command timeout between samples
#if AWS_CONFIGURED
  if (now - lastPublish >= MQTT_INTERVAL_MS) {
    lastPublish = now;
    publishTelemetry();
  }
#endif
  delay(10);
}
