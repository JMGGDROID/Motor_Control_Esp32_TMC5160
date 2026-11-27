#include "NetworkSelection.h"

#include <esp_system.h>
#include <esp_timer.h>
#include <nvs.h>

#include "Tmc5160.h"

namespace
{
using NetworkSelection::Interface;
constexpr char storageName[] = "motor-net";
constexpr char interfaceKey[] = "interface";
Interface selected = Interface::wifi;
int64_t restartAfter = 0;
}

void NetworkSelection::begin()
{
    nvs_handle_t storage;
    if (nvs_open(storageName, NVS_READONLY, &storage) != ESP_OK) return;
    uint8_t value = 0;
    if (nvs_get_u8(storage, interfaceKey, &value) == ESP_OK && value == 1)
        selected = Interface::ethernet;
    nvs_close(storage);
}

Interface NetworkSelection::active() { return selected; }
bool NetworkSelection::pending() { return restartAfter != 0; }

bool NetworkSelection::schedule(Interface target)
{
    if (pending() || target == selected || Tmc5160::isEnabled() || Tmc5160::isMoving()) return false;
    nvs_handle_t storage;
    if (nvs_open(storageName, NVS_READWRITE, &storage) != ESP_OK) return false;
    const bool saved = nvs_set_u8(storage, interfaceKey, target == Interface::ethernet ? 1 : 0) == ESP_OK &&
                       nvs_commit(storage) == ESP_OK;
    nvs_close(storage);
    if (!saved) return false;
    // La conexión actual sigue disponible mientras sale la respuesta HTTP.
    restartAfter = esp_timer_get_time() + 1500000;
    return true;
}

void NetworkSelection::update()
{
    if (!pending() || esp_timer_get_time() < restartAfter) return;
    Tmc5160::disable("cambio de interfaz de red");
    esp_restart();
}
