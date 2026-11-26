// Convierte el reloj monotónico de ESP-IDF a milisegundos desde el arranque.
#pragma once

#include <esp_timer.h>

inline unsigned long millis()
{
    return static_cast<unsigned long>(esp_timer_get_time() / 1000);
}
