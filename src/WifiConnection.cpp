// Gestiona los intentos de conexión, la reconexión automática y el guardado de redes válidas.
#include "WifiConnection.h"

#include "Uptime.h"
#include "WifiRadio.h"

#include <cstdio>
#include <cstring>

#include "EventLog.h"
#include "WifiStorage.h"

namespace
{
// Distingue entre inactividad, conexión pendiente y conexión activa.
enum class State { Idle, Connecting, Online };

constexpr unsigned long connectionTimeout = 25000;
constexpr unsigned long webResponseDelayMs = 750;
State state = State::Idle;
unsigned long connectionStarted = 0;
unsigned long lastRetry = 0;
bool saveAfterConnecting = false;
WifiCredentials credentials{};
WifiCredentials pendingCredentials{};
WifiCredentials previousCredentials{};
unsigned long changeRequestedAt = 0;
bool changeScheduled = false;
bool restoreOnFailure = false;

WifiAddress& addressFor(WifiCredentials& config, WifiMode mode)
{
    return mode == WifiMode::AccessPoint ? config.accessPointAddress : config.stationAddress;
}

// Aplaza el cambio para que la respuesta HTTP pueda salir por la red actual.
void schedule(const WifiCredentials& config)
{
    pendingCredentials = config;
    changeRequestedAt = millis();
    changeScheduled = true;
}

// Inicia el intento sin esperar en un bucle y guarda el instante de inicio para controlar el plazo.
bool startConnection(int32_t channel = 0, const uint8_t* bssid = nullptr)
{
    const auto& address = credentials.stationAddress;
    state = State::Idle;
    if (!WifiRadio::setMode(WIFI_MODE_STA) ||
        !WifiRadio::configureAddress(false, address.ip, address.gateway, address.mask))
    {
        return false;
    }
    printf("Conectando a %s\n", credentials.ssid);
    if (!WifiRadio::connect(credentials.ssid, credentials.password, channel, bssid)) return false;
    lastRetry = connectionStarted = millis();
    state = State::Connecting;
    return true;
}

// Confirma el estado en línea y guarda los cambios pendientes tras activar la nueva red.
void connectionReady()
{
    if (saveAfterConnecting)
    {
        const bool saved = WifiStorage::save(credentials);
        puts(saved ? "Configuracion Wi-Fi guardada."
                             : "Wi-Fi activa, pero no se pudo guardar la configuracion.");
        if (restoreOnFailure)
        {
            EventLog::add(saved ? "Nueva configuración Wi-Fi activa y guardada."
                                : "Nueva configuración Wi-Fi activa. Falló el guardado.");
        }
        saveAfterConnecting = false;
    }
    restoreOnFailure = false;
    previousCredentials = {};
    state = State::Online;
}

bool startConfiguredNetwork()
{
    if (credentials.mode == WifiMode::Station)
    {
        return startConnection();
    }

    const auto& config = credentials.accessPointAddress;
    if (!WifiRadio::setMode(WIFI_MODE_AP) ||
        !WifiRadio::startAccessPoint(credentials.ssid, credentials.password) ||
        !WifiRadio::configureAddress(true, config.ip, config.gateway, config.mask))
    {
        state = State::Idle;
        return false;
    }
    connectionReady();
    return true;
}

// Recupera la configuración anterior cuando el cambio iniciado desde el panel falla.
bool recoverPreviousNetwork()
{
    EventLog::add("Falló la nueva configuración Wi-Fi. Intentando recuperar la anterior.");
    restoreOnFailure = false;
    saveAfterConnecting = false;
    credentials = previousCredentials;
    previousCredentials = {};
    WifiRadio::disconnect();
    return startConfiguredNetwork();
}
}

// Configura el modo estación y carga de NVS la red guardada.
bool WifiConnection::begin()
{
    WifiRadio::begin();

    if (!WifiStorage::begin())
    {
        puts("No se pudo abrir la memoria para guardar la red.");
        return false;
    }
    if (!WifiStorage::load(credentials))
    {
        return false;
    }

    puts("Usando la red guardada. Envia R para cambiarla.");
    return startConfiguredNetwork();
}

// Cancela el intento y evita guardar credenciales de una conexión abandonada.
void WifiConnection::disconnect()
{
    WifiRadio::disconnect();
    WifiRadio::setMode(WIFI_MODE_STA);
    saveAfterConnecting = false;
    changeScheduled = false;
    restoreOnFailure = false;
    pendingCredentials = {};
    previousCredentials = {};
    state = State::Idle;
}

// Copia las credenciales al estado del módulo y aplaza su guardado hasta que la conexión funcione.
void WifiConnection::connect(const char* ssid, const char* password, int32_t channel,
                             const uint8_t* bssid)
{
    credentials.mode = WifiMode::Station;
    credentials.stationAddress = {};
    strlcpy(credentials.ssid, ssid, sizeof(credentials.ssid));
    strlcpy(credentials.password, password, sizeof(credentials.password));
    saveAfterConnecting = true;
    startConnection(channel, bssid);
}

bool WifiConnection::scheduleChange(WifiMode mode, const char* ssid, const char* password)
{
    if (!isOnline() || isChanging())
    {
        return false;
    }
    WifiCredentials next = credentials;
    strlcpy(next.ssid, ssid, sizeof(next.ssid));
    strlcpy(next.password, password, sizeof(next.password));
    next.mode = mode;
    schedule(next);
    return true;
}

WifiAddress WifiConnection::address(WifiMode mode)
{
    return addressFor(credentials, mode);
}

// Aplica en diferido los cambios de la interfaz activa. Los de la otra interfaz solo se guardan.
bool WifiConnection::setAddress(WifiMode mode, const WifiAddress& address)
{
    if (!isOnline() || isChanging() || !address.valid(mode)) return false;
    WifiCredentials next = credentials;
    addressFor(next, mode) = address;
    if (mode == credentials.mode)
    {
        schedule(next);
    }
    else
    {
        if (!WifiStorage::save(next)) return false;
        credentials = next;
    }
    return true;
}

bool WifiConnection::isChanging()
{
    return changeScheduled || restoreOnFailure;
}

bool WifiConnection::isAccessPoint()
{
    return state == State::Online && credentials.mode == WifiMode::AccessPoint;
}

// Supervisa la reconexión, confirma la red nueva y avisa al bucle principal si vence el plazo.
bool WifiConnection::update()
{
    if (changeScheduled && millis() - changeRequestedAt >= webResponseDelayMs)
    {
        changeScheduled = false;
        restoreOnFailure = true;
        previousCredentials = credentials;
        credentials = pendingCredentials;
        pendingCredentials = {};
        saveAfterConnecting = true;
        EventLog::add("Cambio Wi-Fi desde el panel: %s.",
                      credentials.mode == WifiMode::AccessPoint ? "punto de acceso" : "conexión a una red");
        WifiRadio::disconnect();
        return !startConfiguredNetwork() && !recoverPreviousNetwork();
    }
    if (state == State::Online && !isAccessPoint() && !WifiRadio::connected())
    {
        state = State::Connecting;
        connectionStarted = millis();
        puts("Wi-Fi desconectada. Esperando la reconexion...");
    }
    if (state != State::Connecting)
    {
        return false;
    }

    if (WifiRadio::connected())
    {
        connectionReady();
    }
    else if (millis() - connectionStarted >= connectionTimeout)
    {
        puts("No se pudo conectar. Revisa la clave y la cobertura.");
        if (restoreOnFailure)
        {
            return !recoverPreviousNetwork();
        }
        return true;
    }
    else if (millis() - lastRetry >= 2000)
    {
        lastRetry = millis();
        WifiRadio::retry();
    }

    return false;
}

// Expone el estado que el servidor usa para arrancar o detenerse.
bool WifiConnection::isOnline()
{
    return state == State::Online;
}
