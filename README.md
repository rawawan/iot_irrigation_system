# Jardin intelligent — ESP32, Wokwi, AWS et Grafana

Ce dossier contient le firmware ESP32, le diagramme Wokwi, le fichier Packet Tracer et les bases locales AWS/Grafana.

## Schéma simulé dans Wokwi

Le diagramme reprend la disposition du schéma fourni : ESP32 au centre, entrée humidité du sol en haut, entrée pluie à gauche, capteur de lumière à droite et deux LED de sortie.

| Fonction | Pièce visible dans Wokwi | ESP32 |
|---|---|---|
| Humidité du sol | Potentiomètre de simulation | GPIO34 (ADC) |
| Capteur de pluie | Potentiomètre de simulation du signal AO | GPIO35 (ADC) |
| Lumière | Module photo-résistance Wokwi, broche AO | GPIO32 (ADC) |
| Pompe, indicateur | LED rouge + résistance 220 Ω | GPIO25 |
| Lampe de croissance | LED rouge + résistance 220 Ω | GPIO26 |
| Alimentation capteurs simulés | 3V3 et GND | ESP32 |

Wokwi n’ayant pas de capteur de sol capacitif ni de plaque de pluie correspondant exactement aux modules du schéma, les potentiomètres servent à régler ces deux entrées analogiques pendant la simulation. Le module photo-résistance permet de régler la lumière. Les deux LED représentent les sorties pompe et lampe; elles ne simulent ni le moteur ni les transistors.

## Démarrer et utiliser

1. Ouvrir ce dossier dans VS Code.
2. Lancer **PlatformIO: Build**.
3. Lancer **Wokwi: Start Simulator**.
4. Ouvrir le moniteur série à **115200 bauds**. Le programme affiche les mesures toutes les cinq secondes.
5. Lancer `cloud/local_controller.py` dans un terminal séparé pour que l'algorithme prenne les décisions et commande les sorties via AWS IoT Core. Le moniteur série ESP32 accepte `STATUS` et `HELP`.

## Rôles des deux programmes

- L’ESP32 lit les capteurs toutes les cinq secondes et envoie la télémétrie à AWS IoT Core toutes les 30 secondes.
- Le contrôleur local est le seul à appliquer les seuils d’arrosage et à publier les commandes. Les commandes manuelles `PUMP ON|OFF|AUTO` et `LED ON|OFF|AUTO` se saisissent dans son terminal.
- L’ESP32 exécute les commandes reçues. Il garde une sécurité locale qui arrête la pompe en cas de pluie; si les commandes cloud cessent pendant 90 secondes, la pompe s’arrête au lieu d'exécuter un algorithme local de secours.
- La LED est pilotée par commande; le seuil de lumière sert à la décision d’arrosage et n’allume pas automatiquement la LED.

Les seuils de décision sont définis dans `cloud/local_controller.py`. Les valeurs ADC sec/humide du capteur de sol restent définies dans `src/main.cpp` et devront être calibrées sur le module réel.

## Montage réel

Le schéma Wokwi représente les sorties par des LED. Pour le prototype, commander la pompe et la lampe par les 2N2222A, pas directement par les GPIO : résistance de base adaptée, masse commune, pompe sur son alimentation dimensionnée et diode de roue libre en parallèle de la pompe DC. Ajouter une résistance série à la LED réelle.

Ne pas supposer qu’une alimentation unique de 3,5 V convient à la carte ESP32 et à la pompe. Vérifier les tensions et le courant de démarrage inscrits sur les composants; ne pas alimenter la pompe depuis le 3V3 ou une broche ESP32.

## AWS, Grafana et Packet Tracer

Le contrôleur MQTT local qui remplace Lambda, sa stratégie IoT dédiée et les consignes S3/Athena/Grafana sont documentés dans [cloud/README.md](cloud/README.md). Aucun certificat ni identifiant AWS privé n’est inclus.

`Cisco_Maison_Intelligente_IoT.pkt` représente le réseau local dans Packet Tracer. Il n’est pas relié en direct à AWS; la source MQTT prévue est l’ESP32 réel ou la simulation Wokwi si son accès réseau AWS est validé.

## Sketch pour Arduino IDE

Pour le montage réel, ouvrir `exp_esp32/complet/complet.ino` dans Arduino IDE. Avant la compilation, copier `exp_esp32/complet/secrets.example.h` sous le nom `secrets.h` dans le même dossier, puis y renseigner le Wi-Fi et les certificats du Thing AWS IoT. Le fichier réel `secrets.h` est ignoré par Git et ne doit jamais être publié.
