// Define el formato de la configuración Wi-Fi y la interfaz para guardarla en NVS.
#pragma once

#include <stddef.h>
#include <stdint.h>

enum class WifiMode : uint8_t { Station, AccessPoint };

// Direcciones IPv4 en orden de host. IP cero selecciona la configuración automática del modo.
struct WifiAddress
{
    uint32_t ip = 0;
    uint32_t mask = 0;
    uint32_t gateway = 0;

    bool manual() const { return ip != 0; }
    bool valid(WifiMode mode) const;
};

// Las cadenas se guardan en campos de longitud fija terminados en cero.
struct WifiCredentials
{
    static constexpr size_t maxPasswordLength = 64;
    char ssid[33];
    char password[maxPasswordLength + 1];
    WifiMode mode = WifiMode::Station;
    WifiAddress stationAddress{};
    WifiAddress accessPointAddress{};
};

namespace WifiStorage
{
// Abre el espacio de nombres de NVS.
bool begin();
// Lee y valida las credenciales guardadas.
bool load(WifiCredentials& credentials);
// Escribe las credenciales confirmadas para el siguiente arranque.
bool save(const WifiCredentials& credentials);
}
