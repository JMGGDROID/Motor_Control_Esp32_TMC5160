// Interfaz de bajo nivel para seleccionar el modo, configurar IPv4 y escanear redes.
#pragma once

#include <cstdint>
#include <string>

#include <esp_wifi.h>

namespace WifiRadio
{
constexpr int scanRunning = -1;
constexpr int scanFailed = -2;

void begin();
bool setMode(wifi_mode_t mode);
bool connect(const char* ssid, const char* password, int channel, const uint8_t* bssid);
void disconnect();
void retry();
bool connected();
bool startAccessPoint(const char* ssid, const char* password);
bool configureAddress(bool accessPoint, uint32_t ip, uint32_t gateway, uint32_t mask);
uint32_t address(bool accessPoint);
uint32_t stationMask();
uint32_t stationGateway();
std::string formatAddress(uint32_t address);
std::string networkName(bool accessPoint);
int signalStrength();
bool stationEnabledWithAccessPoint();
int scan(bool async = false);
int scanStatus();
void clearScan();
const wifi_ap_record_t& network(int index);
}
