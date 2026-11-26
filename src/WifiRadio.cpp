// Adaptador de ESP-IDF para interfaces Wi-Fi, IPv4 y escaneos.
#include "WifiRadio.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include <esp_event.h>
#include <esp_netif.h>
#include <lwip/def.h>

namespace
{
esp_netif_t* station = nullptr;
esp_netif_t* accessPoint = nullptr;
std::atomic<bool> scanDone{false};
bool scanPending = false;
int scanCount = WifiRadio::scanFailed;
std::unique_ptr<wifi_ap_record_t[]> networks;

// La tarea de eventos solo marca el fin del escaneo. El bucle principal recoge los resultados.
void onScanDone(void*, esp_event_base_t, int32_t, void*)
{
    scanDone = true;
}

esp_netif_ip_info_t ipInfo(esp_netif_t* netif)
{
    esp_netif_ip_info_t info{};
    esp_netif_get_ip_info(netif, &info);
    return info;
}

// Reserva memoria para los registros del escaneo y libera la lista interna de ESP-IDF si falla la reserva.
int collectScan()
{
    uint16_t count = 0;
    if (esp_wifi_scan_get_ap_num(&count) != ESP_OK) return WifiRadio::scanFailed;
    if (count == 0)
    {
        esp_wifi_clear_ap_list();
        return 0;
    }
    networks.reset(new (std::nothrow) wifi_ap_record_t[count]);
    if (!networks)
    {
        esp_wifi_clear_ap_list();
        return WifiRadio::scanFailed;
    }
    return esp_wifi_scan_get_ap_records(&count, networks.get()) == ESP_OK ? count : WifiRadio::scanFailed;
}
}

// Crea las interfaces STA y AP. El controlador Wi-Fi usa RAM y WifiStorage se encarga de NVS.
void WifiRadio::begin()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    station = esp_netif_create_default_wifi_sta();
    accessPoint = esp_netif_create_default_wifi_ap();
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, onScanDone, nullptr));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}

bool WifiRadio::setMode(wifi_mode_t mode)
{
    return esp_wifi_set_mode(mode) == ESP_OK;
}

// Canal y BSSID permiten seleccionar un punto de acceso concreto de la lista.
bool WifiRadio::connect(const char* ssid, const char* password, int channel, const uint8_t* bssid)
{
    wifi_config_t config{};
    memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
    memcpy(config.sta.password, password, strnlen(password, sizeof(config.sta.password)));
    config.sta.channel = channel;
    config.sta.bssid_set = bssid != nullptr;
    if (bssid) memcpy(config.sta.bssid, bssid, sizeof(config.sta.bssid));
    return esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK && esp_wifi_connect() == ESP_OK;
}

void WifiRadio::disconnect()
{
    esp_wifi_disconnect();
}

void WifiRadio::retry()
{
    wifi_ap_record_t record{};
    if (esp_wifi_sta_get_ap_info(&record) != ESP_OK) esp_wifi_connect();
}

// La estación se considera disponible al asociarse y disponer de una dirección IPv4.
bool WifiRadio::connected()
{
    wifi_ap_record_t record{};
    return esp_wifi_sta_get_ap_info(&record) == ESP_OK && address(false) != 0;
}

// Configura el AP en el canal 1 con WPA2 y hasta cuatro clientes.
bool WifiRadio::startAccessPoint(const char* ssid, const char* password)
{
    wifi_config_t config{};
    config.ap.ssid_len = strnlen(ssid, sizeof(config.ap.ssid));
    memcpy(config.ap.ssid, ssid, config.ap.ssid_len);
    memcpy(config.ap.password, password, strnlen(password, sizeof(config.ap.password)));
    config.ap.channel = 1;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.max_connection = 4;
    return esp_wifi_set_config(WIFI_IF_AP, &config) == ESP_OK;
}

// En estación automática arranca el cliente DHCP. En AP automático se ofrece DHCP en 192.168.4.1/24.
// En AP manual se mantiene apagado el servidor DHCP y el cliente necesita una dirección configurada en la subred.
bool WifiRadio::configureAddress(bool ap, uint32_t ip, uint32_t gateway, uint32_t mask)
{
    esp_netif_t* netif = ap ? accessPoint : station;
    const auto stopped = ap ? esp_netif_dhcps_stop(netif) : esp_netif_dhcpc_stop(netif);
    if (stopped != ESP_OK && stopped != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) return false;
    if (ap && !ip)
    {
        ip = gateway = 0xc0a80401;
        mask = 0xffffff00;
        esp_netif_ip_info_t info{{htonl(ip)}, {htonl(mask)}, {htonl(gateway)}};
        return esp_netif_set_ip_info(netif, &info) == ESP_OK && esp_netif_dhcps_start(netif) == ESP_OK;
    }
    esp_netif_ip_info_t info{{htonl(ip)}, {htonl(mask)}, {htonl(gateway)}};
    if (esp_netif_set_ip_info(netif, &info) != ESP_OK) return false;
    if (!ap && !ip)
    {
        const auto started = esp_netif_dhcpc_start(netif);
        return started == ESP_OK || started == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED;
    }
    return true;
}

uint32_t WifiRadio::address(bool ap) { return ntohl(ipInfo(ap ? accessPoint : station).ip.addr); }
uint32_t WifiRadio::stationMask() { return ntohl(ipInfo(station).netmask.addr); }
uint32_t WifiRadio::stationGateway() { return ntohl(ipInfo(station).gw.addr); }

std::string WifiRadio::formatAddress(uint32_t address)
{
    char text[16];
    snprintf(text, sizeof(text), "%u.%u.%u.%u", unsigned(address >> 24),
             unsigned((address >> 16) & 255), unsigned((address >> 8) & 255), unsigned(address & 255));
    return text;
}

std::string WifiRadio::networkName(bool ap)
{
    wifi_config_t config{};
    if (esp_wifi_get_config(ap ? WIFI_IF_AP : WIFI_IF_STA, &config) != ESP_OK) return {};
    const auto* ssid = reinterpret_cast<const char*>(ap ? config.ap.ssid : config.sta.ssid);
    return std::string(ssid, strnlen(ssid, sizeof(config.sta.ssid)));
}

int WifiRadio::signalStrength()
{
    wifi_ap_record_t record{};
    return esp_wifi_sta_get_ap_info(&record) == ESP_OK ? record.rssi : 0;
}

bool WifiRadio::stationEnabledWithAccessPoint()
{
    wifi_mode_t mode{};
    return esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA;
}

// Activa AP+STA para escanear desde un AP. La llamada serie espera y la web consulta el estado más tarde.
int WifiRadio::scan(bool async)
{
    if (scanStatus() == scanRunning) return scanRunning;
    clearScan();
    scanDone = false;
    wifi_mode_t mode{};
    if (esp_wifi_get_mode(&mode) != ESP_OK ||
        (mode == WIFI_MODE_AP && !setMode(WIFI_MODE_APSTA)) ||
        esp_wifi_scan_start(nullptr, !async) != ESP_OK) return scanFailed;
    scanPending = async;
    return async ? scanRunning : (scanCount = collectScan());
}

int WifiRadio::scanStatus()
{
    if (scanPending)
    {
        if (!scanDone) return scanRunning;
        scanPending = false;
        scanCount = collectScan();
    }
    return scanCount;
}

void WifiRadio::clearScan()
{
    networks.reset();
    scanCount = scanFailed;
}

const wifi_ap_record_t& WifiRadio::network(int index) { return networks[index]; }
