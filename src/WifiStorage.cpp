// Guarda y recupera la configuración Wi-Fi en NVS.
#include "WifiStorage.h"

#include <nvs.h>
#include <nvs_flash.h>

namespace
{
constexpr char storageNamespace[] = "motor-wifi";
constexpr char credentialsKey[] = "wifi-v3";
nvs_handle_t storage;
bool storageReady = false;
}

// Valida que la máscara manual sea contigua y que IP y puerta de enlace sean hosts de la misma subred.
// En el AP ambas direcciones pueden coincidir. En configuración automática se guardan todos los campos a cero.
bool WifiAddress::valid(WifiMode mode) const
{
    if (!manual()) return mask == 0 && gateway == 0;
    const uint32_t hostMask = ~mask;
    const auto usable = [hostMask](uint32_t value) {
        const uint8_t first = value >> 24;
        const uint32_t host = value & hostMask;
        return first && first != 127 && first < 224 && host && host != hostMask;
    };
    return mask && hostMask >= 3 && (hostMask & (hostMask + 1)) == 0 &&
           usable(ip) && usable(gateway) && (ip & mask) == (gateway & mask) &&
           (mode == WifiMode::AccessPoint || ip != gateway);
}

bool WifiStorage::begin()
{
    if (!storageReady)
    {
        storageReady = nvs_open(storageNamespace, NVS_READWRITE, &storage) == ESP_OK;
    }
    return storageReady;
}

// Comprueba el tamaño de la estructura, la lectura y la terminación de las cadenas.
bool WifiStorage::load(WifiCredentials& credentials)
{
    credentials = {};
    WifiCredentials saved{};
    size_t size = sizeof(saved);
    if (!storageReady || nvs_get_blob(storage, credentialsKey, &saved, &size) != ESP_OK ||
        size != sizeof(saved) ||
        (saved.mode != WifiMode::Station && saved.mode != WifiMode::AccessPoint) ||
        !saved.stationAddress.valid(WifiMode::Station) ||
        !saved.accessPointAddress.valid(WifiMode::AccessPoint) ||
        saved.ssid[0] == '\0' || saved.ssid[sizeof(saved.ssid) - 1] != '\0' ||
        saved.password[sizeof(saved.password) - 1] != '\0')
    {
        return false;
    }
    credentials = saved;
    return true;
}

// Guarda las credenciales, el modo y ambas direcciones IP como un único valor.
bool WifiStorage::save(const WifiCredentials& credentials)
{
    return storageReady &&
           nvs_set_blob(storage, credentialsKey, &credentials, sizeof(credentials)) == ESP_OK &&
           nvs_commit(storage) == ESP_OK;
}
