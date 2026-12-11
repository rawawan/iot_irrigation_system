#define SENSOR_PIN 34  // Define the pin to which the sensor is connected

void setup() {
  Serial.begin(115200);
}

void loop() {
  int sensorValue = analogRead(SENSOR_PIN); // Read the analog value from the sensor
  int moistureLevel = map(sensorValue, 2569, 1043, 0, 100); // Map the analog value to a moisture level percentage

  Serial.print("Moisture Level: ");
  Serial.print(moistureLevel);
  Serial.println("%");
  Serial.println(sensorValue);

  delay(1000); // Wait for a second before taking the next reading
}
