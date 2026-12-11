/*
  Jardin intelligent - ESP32 Dev Module (Arduino IDE)

  Capteurs reels:
    - Humidite capacitive: AO -> GPIO34 (ADC1, conserve pour Wi-Fi)
    - Pluie analogique: AO -> GPIO35 (ADC1, conserve pour Wi-Fi)
    - BH1750FVI: SDA -> GPIO21, SCL -> GPIO22

  Actionneurs:
    - Pompe via transistor NPN: GPIO16
    - Lampe LED via transistor NPN: GPIO17

  Le controleur MQTT local conserve la logique d'arrosage. Ce sketch publie
  exactement les champs attendus sur maison/jardin/telemetry et ecoute les
  commandes JSON sur maison/jardin/command.
*/

#include "secrets.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <BH1750FVI.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <espMqttClient.h>

// Garder les capteurs analogiques sur ADC1: ADC2 (GPIO2/GPIO4) est partage
// avec le Wi-Fi et n'est pas fiable pendant la connexion MQTT.
constexpr uint8_t PIN_SOIL = 34;
constexpr uint8_t PIN_RAIN = 35;
constexpr uint8_t PIN_I2C_SDA = 21;
constexpr uint8_t PIN_I2C_SCL = 22;
constexpr uint8_t PIN_PUMP = 16;
constexpr uint8_t PIN_GROW_LIGHT = 17;

// Calibration issue des tests reels. Ajuster si les valeurs brutes du capteur
// montent/baissent differemment sur votre module.
constexpr int SOIL_DRY_ADC = 2569;
constexpr int SOIL_WET_ADC = 1043;
constexpr int RAIN_DRY_ADC = 3200;
constexpr int RAIN_WET_ADC = 1000;
constexpr int RAIN_DETECTED_PERCENT = 20;

constexpr uint32_t SAMPLE_INTERVAL_MS = 5000;
constexpr uint32_t MQTT_INTERVAL_MS = 30000;
constexpr uint32_t CLOUD_COMMAND_TIMEOUT_MS = 90000;
constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 10000;
constexpr uint32_t MQTT_RETRY_INTERVAL_MS = 5000;

enum class OverrideMode : uint8_t { Auto, On, Off };
enum class WateringTarget : uint8_t { None, Low, Good };

OverrideMode pumpMode = OverrideMode::Auto;
OverrideMode lightMode = OverrideMode::Off;
WateringTarget wateringTarget = WateringTarget::None;

int soilRaw = 0;
int rainRaw = 0;
int soilPercent = 0;
int rainPercent = 0;
float lightLux = 0.0f;
bool lightSensorStarted = false;
bool rainSensorOk = false;
bool pumpOn = false;
bool growLightOn = false;
bool cloudPumpTargetValid = false;
bool cloudPumpTarget = false;
bool cloudCommandReceived = false;

uint32_t lastCloudCommand = 0;
uint32_t lastSample = 0;
uint32_t lastPublish = 0;
uint32_t lastWifiAttempt = 0;
uint32_t lastMqttAttempt = 0;
String commandBuffer;

BH1750FVI LightSensor(BH1750FVI::k_DevModeContLowRes);
espMqttClientSecure mqtt;
char incomingCommand[384];

int clampPercent(long value) {
  if (value < 0) return 0;
  if (value > 100) return 100;
  return static_cast<int>(value);
}

int readAveragedADC(uint8_t pin) {
  constexpr int READS = 8;
  uint32_t sum = 0;
  for (int i = 0; i < READS; ++i) {
    sum += analogRead(pin);
    delay(2);
  }
  return static_cast<int>(sum / READS);
}

int soilMoisturePercent(int raw) {
  // Le test capacitif reel: 2569 = sec, 1043 = humide.
  return clampPercent(map(raw, SOIL_DRY_ADC, SOIL_WET_ADC, 0, 100));
}

int rainMoisturePercent(int raw) {
  // La plaque de pluie de test fournit une sortie analogique: valeur basse
  // supposee humide. Modifier RAIN_DRY_ADC / RAIN_WET_ADC apres calibration.
  return clampPercent(map(raw, RAIN_DRY_ADC, RAIN_WET_ADC, 0, 100));
}

void printHelp() {
  Serial.println(F("Commandes: STATUS, HELP."));
  Serial.println(F("Pompe et LED pilotees par le controleur MQTT."));
  Serial.println(F("La pluie coupe toujours la pompe localement."));
}

void printStatus() {
  const char *target = wateringTarget == WateringTarget::Low ? "LOW" :
                       wateringTarget == WateringTarget::Good ? "GOOD" : "NONE";
  const char *pumpModeText = pumpMode == OverrideMode::Auto ? "AUTO" : "MANUEL";
  const char *ledModeText = lightMode == OverrideMode::Auto ? "AUTO" : "MANUEL";
  Serial.printf(
      "Sol:%d%% (ADC=%d) | pluie:%d%% (ADC=%d) | lumiere:%.1f lux | "
      "pompe:%s [%s, cible=%s] | LED:%s [%s]\n",
      soilPercent, soilRaw, rainPercent, rainRaw, lightLux,
      pumpOn ? "ON" : "OFF", pumpModeText, target,
      growLightOn ? "ON" : "OFF", ledModeText);
}

void setMode(OverrideMode &mode, const char *value) {
  if (value == nullptr || value[0] == '\0') return;
  String normalized(value);
  normalized.trim();
  normalized.toUpperCase();
  if (normalized == "ON") mode = OverrideMode::On;
  else if (normalized == "OFF") mode = OverrideMode::Off;
  else if (normalized == "AUTO") mode = OverrideMode::Auto;
}

void applyActuators() {
  const bool rainDetected = rainSensorOk && rainPercent >= RAIN_DETECTED_PERCENT;
  if (rainDetected) {
    wateringTarget = WateringTarget::None;
    cloudPumpTargetValid = false;
    if (pumpMode == OverrideMode::On) pumpMode = OverrideMode::Off;
  }

  const bool commandFresh = cloudCommandReceived &&
      (millis() - lastCloudCommand < CLOUD_COMMAND_TIMEOUT_MS);

  // L'algorithme de seuils reste dans local_controller.py. Sans commande MQTT
  // recente, la pompe est arretee; la pluie constitue un interverrouillage local.
  pumpOn = !rainDetected && commandFresh &&
      (pumpMode == OverrideMode::On ||
       (pumpMode == OverrideMode::Auto && cloudPumpTargetValid && cloudPumpTarget));
  growLightOn = lightMode == OverrideMode::On;

  digitalWrite(PIN_PUMP, pumpOn ? HIGH : LOW);
  digitalWrite(PIN_GROW_LIGHT, growLightOn ? HIGH : LOW);
}

void readSensors() {
  soilRaw = readAveragedADC(PIN_SOIL);
  rainRaw = readAveragedADC(PIN_RAIN);
  soilPercent = soilMoisturePercent(soilRaw);
  rainPercent = rainMoisturePercent(rainRaw);
  rainSensorOk = true;

  if (lightSensorStarted) {
    lightLux = static_cast<float>(LightSensor.GetLightIntensity());
  } else {
    lightLux = 0.0f;
  }
}

void handleSerialCommand(String command) {
  command.trim();
  command.toUpperCase();
  if (command == "STATUS") {
    printStatus();
  } else if (command == "HELP") {
    printHelp();
  } else if (command.startsWith("PUMP ") || command.startsWith("LED ")) {
    Serial.println(F("Les commandes d'actionneurs passent par le controleur MQTT."));
  } else if (command.length() > 0) {
    Serial.println(F("Commande inconnue. Tape HELP."));
  }
}

void pollSerial() {
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\n' || c == '\r') {
      if (commandBuffer.length() > 0) {
        handleSerialCommand(commandBuffer);
        commandBuffer = "";
      }
    } else if (commandBuffer.length() < 64) {
      commandBuffer += c;
    }
  }
}

void applyMqttCommand(const uint8_t *payload, size_t length) {
  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, payload, length);
  if (error) {
    Serial.printf("MQTT: commande JSON invalide: %s\n", error.c_str());
    return;
  }

  const char *receivedPumpMode = doc["pump_mode"] | "";
  const char *receivedLedMode = doc["led_mode"] | "";
  setMode(pumpMode, receivedPumpMode);
  setMode(lightMode, receivedLedMode);

  if (pumpMode == OverrideMode::Auto) {
    const char *target = doc["watering_target"] | "NONE";
    if (strcmp(target, "LOW") == 0) wateringTarget = WateringTarget::Low;
    else if (strcmp(target, "GOOD") == 0) wateringTarget = WateringTarget::Good;
    else wateringTarget = WateringTarget::None;

    const char *pump = doc["pump"] | "";
    cloudPumpTargetValid = (strcmp(pump, "ON") == 0 || strcmp(pump, "OFF") == 0);
    cloudPumpTarget = strcmp(pump, "ON") == 0;
  } else {
    wateringTarget = WateringTarget::None;
    cloudPumpTargetValid = false;
  }

  cloudCommandReceived = true;
  lastCloudCommand = millis();
  applyActuators();

  Serial.printf("MQTT: commande appliquee (pompe=%s, mode=%s, LED=%s).\n",
                pumpOn ? "ON" : "OFF",
                pumpMode == OverrideMode::Auto ? "AUTO" : "MANUEL",
                growLightOn ? "ON" : "OFF");
}

void onMqttMessage(const espMqttClientTypes::MessageProperties &properties,
                   const char *topic, const uint8_t *payload,
                   size_t length, size_t index, size_t total) {
  (void)properties;
  if (strcmp(topic, AWS_IOT_COMMAND_TOPIC) != 0 || total >= sizeof(incomingCommand)) return;
  if (index == 0) memset(incomingCommand, 0, sizeof(incomingCommand));
  if (index + length > sizeof(incomingCommand) - 1) return;
  memcpy(incomingCommand + index, payload, length);
  if (index + length == total) {
    applyMqttCommand(reinterpret_cast<const uint8_t *>(incomingCommand), total);
  }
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
    Serial.printf("MQTT: abonnement confirme (SUBACK packet=%u, QoS=%u).\n",
                  packetId, static_cast<unsigned>(returncodes[0]));
  } else {
    Serial.printf("MQTT: AWS a refuse l'abonnement (SUBACK packet=%u).\n", packetId);
  }
}

void onMqttPublish(uint16_t packetId) {
  Serial.printf("MQTT: PUBACK recu d'AWS IoT Core (packet=%u).\n", packetId);
}

void onMqttDisconnect(espMqttClientTypes::DisconnectReason reason) {
  Serial.printf("MQTT: deconnexion (raison=%u); reconnexion planifiee.\n",
                static_cast<unsigned>(reason));
}

void configureMqtt() {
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
}

void maintainWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWifiAttempt < WIFI_RETRY_INTERVAL_MS) return;
  lastWifiAttempt = millis();
  Serial.printf("Wi-Fi: connexion a %s...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  if (millis() - lastMqttAttempt < MQTT_RETRY_INTERVAL_MS) return;
  lastMqttAttempt = millis();
  Serial.printf("MQTT: connexion a %s:%d...\n", AWS_IOT_ENDPOINT, AWS_IOT_PORT);
  if (!mqtt.connect()) Serial.println(F("MQTT: demande de connexion non demarree."));
}

void publishTelemetry() {
  if (!mqtt.connected()) return;

  JsonDocument doc;
  doc["device_id"] = AWS_IOT_CLIENT_ID;
  doc["soil_percent"] = soilPercent;
  doc["rain_percent"] = rainPercent;
  doc["rain_detected"] = (rainSensorOk && rainPercent >= RAIN_DETECTED_PERCENT) ? 1 : 0;
  doc["light_lux"] = lightLux;
  doc["pump_on"] = pumpOn ? 1 : 0;
  doc["led_on"] = growLightOn ? 1 : 0;
  doc["pump_mode"] = pumpMode == OverrideMode::Auto ? "AUTO" :
                      pumpMode == OverrideMode::On ? "ON" : "OFF";
  doc["led_mode"] = lightMode == OverrideMode::Auto ? "AUTO" :
                     lightMode == OverrideMode::On ? "ON" : "OFF";
  doc["watering_target"] = wateringTarget == WateringTarget::Low ? "LOW" :
                            wateringTarget == WateringTarget::Good ? "GOOD" : "NONE";

  char jsonPayload[320];
  const size_t payloadLength = serializeJson(doc, jsonPayload, sizeof(jsonPayload));
  if (payloadLength == 0 || payloadLength >= sizeof(jsonPayload)) {
    Serial.println(F("MQTT: telemetrie JSON trop longue ou vide."));
    return;
  }

  const uint16_t packetId = mqtt.publish(
      AWS_IOT_TELEMETRY_TOPIC, 1, false,
      reinterpret_cast<const uint8_t *>(jsonPayload), payloadLength);
  if (packetId != 0) {
    Serial.printf("MQTT: telemetrie publiee QoS 1 (packet=%u): %s\n",
                  packetId, jsonPayload);
  } else {
    Serial.println(F("MQTT: publication refusee par le client (pas de packet ID)."));
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_SOIL, ADC_11db);
  analogSetPinAttenuation(PIN_RAIN, ADC_11db);

  pinMode(PIN_PUMP, OUTPUT);
  pinMode(PIN_GROW_LIGHT, OUTPUT);
  digitalWrite(PIN_PUMP, LOW);
  digitalWrite(PIN_GROW_LIGHT, LOW);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  LightSensor.begin();
  lightSensorStarted = true;

  Serial.println(F("Jardin intelligent ESP32 - Arduino IDE"));
  printHelp();
  Serial.println(F("Topics MQTT: maison/jardin/telemetry et maison/jardin/command"));
  Serial.println(F("Calibration pluie: verifier les valeurs ADC sec/humide au moniteur serie."));

  WiFi.setAutoReconnect(true);
  configureMqtt();
  lastWifiAttempt = millis() - WIFI_RETRY_INTERVAL_MS;
  lastMqttAttempt = millis() - MQTT_RETRY_INTERVAL_MS;
  lastSample = millis() - SAMPLE_INTERVAL_MS;
  lastPublish = millis();
  maintainWifi();
}

void loop() {
  pollSerial();
  maintainWifi();
  maintainMqtt();

  const uint32_t now = millis();
  if (now - lastSample >= SAMPLE_INTERVAL_MS) {
    lastSample = now;
    readSensors();
    applyActuators();
    printStatus();
  }

  // Appliquer aussi le timeout de securite entre deux mesures.
  applyActuators();

  if (now - lastPublish >= MQTT_INTERVAL_MS) {
    lastPublish = now;
    publishTelemetry();
  }

  delay(10);
}
