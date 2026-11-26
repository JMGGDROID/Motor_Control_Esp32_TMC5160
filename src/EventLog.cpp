// Historial circular en RAM para diagnósticos, cambios de red y órdenes del motor.
#include "EventLog.h"

#include <esp_timer.h>
#include <stdarg.h>
#include <cstdio>

namespace
{
constexpr size_t capacity = 48;
struct Entry
{
    uint64_t atMs;
    char message[112];
};

Entry entries[capacity];
size_t nextEntry = 0;
size_t entryCount = 0;
}

// Añade un mensaje y su tiempo desde el arranque. Al llenar el anillo, cada entrada nueva sustituye a la más antigua.
void EventLog::add(const char* format, ...)
{
    Entry& entry = entries[nextEntry];
    entry.atMs = esp_timer_get_time() / 1000;
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(entry.message, sizeof(entry.message), format, arguments);
    va_end(arguments);
    nextEntry = (nextEntry + 1) % capacity;
    if (entryCount < capacity)
    {
        ++entryCount;
    }
}

// Devuelve las entradas de más antigua a más reciente, con antigüedad en ms y mensaje separados por tabulador.
bool EventLog::snapshot(std::string& output)
{
    output.reserve(64 + entryCount * (sizeof(entries[0].message) + 20));
    output = "";
    const uint64_t nowMs = esp_timer_get_time() / 1000;
    const size_t oldestEntry = (nextEntry + capacity - entryCount) % capacity;
    for (size_t offset = 0; offset < entryCount; ++offset)
    {
        const Entry& entry = entries[(oldestEntry + offset) % capacity];
        // El navegador resta la antigüedad a su reloj y aplica su zona horaria.
        char age[20];
        snprintf(age, sizeof(age), "%llu\t", static_cast<unsigned long long>(nowMs - entry.atMs));
        output += age;
        output += entry.message;
        output += '\n';
    }
    return true;
}
