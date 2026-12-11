#pragma once

// Copy this file to secrets.h and fill it in locally.
// Never commit the real file: it contains Wi-Fi and AWS IoT credentials.
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"
#define AWS_IOT_ENDPOINT "xxxxxxxxxxxxxx-ats.iot.us-east-1.amazonaws.com"
#define AWS_IOT_PORT 8883
#define AWS_IOT_CLIENT_ID "garden-esp32"
#define AWS_IOT_TELEMETRY_TOPIC "maison/jardin/telemetry"
#define AWS_IOT_COMMAND_TOPIC "maison/jardin/command"

static const char* AWS_ROOT_CA = R"CERT(-----BEGIN CERTIFICATE-----
PASTE_AMAZON_ROOT_CA_1_HERE
-----END CERTIFICATE-----)CERT";

static const char* AWS_DEVICE_CERT = R"CERT(-----BEGIN CERTIFICATE-----
PASTE_DEVICE_CERTIFICATE_HERE
-----END CERTIFICATE-----)CERT";

static const char* AWS_DEVICE_PRIVATE_KEY = R"KEY(-----BEGIN RSA PRIVATE KEY-----
PASTE_DEVICE_PRIVATE_KEY_HERE
-----END RSA PRIVATE KEY-----)KEY";
