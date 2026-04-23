// secrets.example.h — template, SAFE TO COMMIT.
// To build the sketch, copy this file to secrets.h and fill in real values:
//   cp secrets.example.h secrets.h
// secrets.h is listed in .gitignore and must never be committed.
#pragma once

// ================= WIFI =================
const char* ssid1 = "YOUR_WIFI_SSID";
const char* pass1 = "YOUR_WIFI_PASSWORD";
const char* ssid2 = "YOUR_BACKUP_WIFI_SSID";
const char* pass2 = "YOUR_BACKUP_WIFI_PASSWORD";

// ================= TWILIO =================
const char* TWILIO_ACCOUNT_SID = "ACxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
const char* TWILIO_AUTH_TOKEN  = "yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy";
const char* TWILIO_FROM        = "+10000000000";
const char* TWILIO_TO          = "+10000000000";

// ================= MQTT IDENTITY =================
// Topics on a public broker are effectively a shared secret: keep them here.
#define SECRET_MQTT_CLIENT_ID_PROD "YOUR-PROD-CLIENT-ID"
#define SECRET_MQTT_CLIENT_ID_TEST "YOUR-TEST-CLIENT-ID"
#define SECRET_TOPIC_BASE_PROD     "yourprefix/esp32"
#define SECRET_TOPIC_BASE_TEST     "yourprefix/esp32-test"
