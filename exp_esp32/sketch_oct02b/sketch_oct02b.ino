#define RAIN_SENSOR_PIN 34

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("Test du capteur de pluie");
  Serial.println("------------------------");
}

void loop() {

  int rainValue = analogRead(RAIN_SENSOR_PIN);

  Serial.print("Valeur brute : ");
  Serial.println(rainValue);

  delay(1000);
}
