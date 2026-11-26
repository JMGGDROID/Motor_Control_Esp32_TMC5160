// Interfaz del historial circular que el panel descarga como texto.
#pragma once

#include <string>

// Historial circular de diagnóstico en RAM. Se usa desde el bucle principal.
namespace EventLog
{
void add(const char* format, ...) __attribute__((format(printf, 1, 2)));
bool snapshot(std::string& output);
}
