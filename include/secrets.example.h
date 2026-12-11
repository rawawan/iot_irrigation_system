#pragma once

// Copy this file to include/secrets.h and fill values locally.
// Do not commit or share the completed secrets.h file.
#define WIFI_SSID "Wokwi-GUEST"
#define WIFI_PASSWORD ""
#define AWS_IOT_ENDPOINT "xxxxxxxxxxxxxx-ats.iot.REGION.amazonaws.com"
#define AWS_IOT_PORT 8883
#define AWS_IOT_CLIENT_ID "garden-esp32"
#define AWS_IOT_TELEMETRY_TOPIC "maison/jardin/telemetry"
#define AWS_IOT_COMMAND_TOPIC "maison/jardin/command"

// Paste the Amazon Root CA 1 certificate and this Thing's active certificate
// and private key as raw string literals. Never put these in a public repo.
static const char* AWS_ROOT_CA = R"CERT(-----BEGIN CERTIFICATE-----
PASTE_AMAZON_ROOT_CA_1_HERE
-----END CERTIFICATE-----)CERT"
static const char* AWS_DEVICE_CERT = R"CERT(-----BEGIN CERTIFICATE-----
PASTE_DEVICE_CERTIFICATE_HERE
-----END CERTIFICATE-----)CERT"
static const char* AWS_DEVICE_PRIVATE_KEY = R"KEY(-----BEGIN RSA PRIVATE KEY-----
PASTE_DEVICE_PRIVATE_KEY_HERE
-----END RSA PRIVATE KEY-----)KEY"
