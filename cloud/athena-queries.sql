-- Historique d'humidite du sol
SELECT from_unixtime(event_time / 1000) AS time, soil_percent AS value
FROM jardin_intelligent.telemetry
WHERE device_id = 'garden-esp32'
  AND from_unixtime(event_time / 1000) > current_timestamp - INTERVAL '6' HOUR
ORDER BY event_time;

-- Dernier etat de la pompe, de la lampe et du detecteur de pluie
SELECT from_unixtime(event_time / 1000) AS time,
       pump_on, led_on, rain_detected, soil_percent, rain_percent, light_lux
FROM jardin_intelligent.telemetry
WHERE device_id = 'garden-esp32'
ORDER BY event_time DESC
LIMIT 1;
