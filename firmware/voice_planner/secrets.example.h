#pragma once

const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
const char* serverUrl = "http://192.168.1.100:8000/voice";

// Для облачного сервера укажи HTTPS-адрес в serverUrl и добавь в secrets.h:
// #define PLANNER_HTTPS_ENABLED
// const char* plannerDeviceToken = "YOUR_PLANNER_DEVICE_TOKEN";
// const char* plannerCaCertificate = R"PEM(-----BEGIN CERTIFICATE-----
// ...сертификат корневого центра сертификации в формате PEM...
// -----END CERTIFICATE-----
// )PEM";
