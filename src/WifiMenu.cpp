// Gestiona la configuración Wi-Fi desde el monitor serie.
#include "WifiMenu.h"

#include "WifiRadio.h"

#include <cstdio>
#include <cstdlib>
#include <driver/uart.h>

#include "EventLog.h"
#include "NetworkSelection.h"
#include "Tmc5160.h"
#include "WifiConnection.h"
#include "WifiStorage.h"

namespace
{
// Distingue si se espera un número de red, una clave o ningún dato del menú.
enum class State { Inactive, SelectNetwork, EnterPassword };

State state = State::Inactive;
int networkCount = 0;
int selectedNetwork = 0;
std::string serialInput;
bool inputTooLong = false;
bool previousWasCr = false;

// Entrega a la conexión la red elegida y libera la lista del escaneo.
void connectToNetwork(const char* password)
{
    const auto& network = WifiRadio::network(selectedNetwork);
    WifiConnection::connect(reinterpret_cast<const char*>(network.ssid), password, network.primary, network.bssid);
    WifiRadio::clearScan();
    state = State::Inactive;
}

// Interpreta la línea según el estado del menú y valida el número de red antes de usarlo.
void handleSerialLine()
{
    if (inputTooLong)
    {
        puts("Entrada demasiado larga. Vuelve a intentarlo.");
        return;
    }

    if (state == State::EnterPassword)
    {
        if (serialInput.empty())
        {
            state = State::SelectNetwork;
            puts("Seleccion cancelada. Envia un numero de la lista, o R para volver a buscar.");
            return;
        }
        connectToNetwork(serialInput.c_str());
        return;
    }

    const auto first = serialInput.find_first_not_of(" \t");
    if (first == std::string::npos) serialInput.clear();
    else serialInput = serialInput.substr(first, serialInput.find_last_not_of(" \t") - first + 1);
    using NetworkSelection::Interface;
    if (NetworkSelection::pending()) return;
    if ((serialInput == "E" || serialInput == "e") && NetworkSelection::active() == Interface::wifi)
    {
        puts(NetworkSelection::schedule(Interface::ethernet) ? "Reiniciando en Ethernet."
             : "No se pudo activar Ethernet. Comprueba que el driver este en OFF.");
        return;
    }
    if (serialInput == "R" || serialInput == "r")
    {
        if (NetworkSelection::active() == Interface::ethernet)
        {
            puts(NetworkSelection::schedule(Interface::wifi) ? "Reiniciando en Wi-Fi."
                 : "No se pudo activar Wi-Fi. Comprueba que el driver este en OFF.");
            return;
        }
        WifiMenu::showNetworks();
        return;
    }
    if (state != State::SelectNetwork || serialInput.empty())
    {
        return;
    }

    char* end = nullptr;
    const long choice = strtol(serialInput.c_str(), &end, 10);
    if (*end != '\0' || choice < 1 || choice > networkCount)
    {
        puts("Envia un numero de la lista, o R para volver a buscar.");
        return;
    }

    selectedNetwork = static_cast<int>(choice - 1);
    if (WifiRadio::network(selectedNetwork).authmode == WIFI_AUTH_OPEN)
    {
        connectToNetwork("");
        return;
    }

    state = State::EnterPassword;
    printf("Introduce la clave de %s y pulsa Enter. Pulsa solo Enter para volver a la lista.\n",
           reinterpret_cast<const char*>(WifiRadio::network(selectedNetwork).ssid));
}
}

// Preasigna memoria para la contraseña.
void WifiMenu::begin()
{
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0));
    serialInput.reserve(WifiCredentials::maxPasswordLength);
}

// Deja el motor deshabilitado durante el escaneo y muestra señal, canal y tipo de red.
void WifiMenu::showNetworks()
{
    if (WifiRadio::scanStatus() == WifiRadio::scanRunning)
    {
        puts("Hay una busqueda Wi-Fi en curso. Envia R cuando termine.");
        return;
    }
    Tmc5160::disable("menú Wi-Fi por puerto serie");
    WifiConnection::disconnect();
    EventLog::add("Buscando redes Wi-Fi desde el menú serie.");
    state = State::SelectNetwork;
    puts("\nBuscando redes Wi-Fi de 2,4 GHz...");
    networkCount = WifiRadio::scan();

    if (networkCount <= 0)
    {
        puts("No se encontraron redes. Envia R para volver a buscar.");
        return;
    }

    for (int index = 0; index < networkCount; ++index)
    {
        const auto& network = WifiRadio::network(index);
        printf("%2d. %s | %d dBm | canal %u | %s\n", index + 1,
               reinterpret_cast<const char*>(network.ssid), int(network.rssi), unsigned(network.primary),
               network.authmode == WIFI_AUTH_OPEN ? "Abierta" : "Protegida");
    }
    puts("Envia el numero de la red y pulsa Enter, o R para volver a buscar.");
}

// Limita la longitud y trata CRLF como un único final de línea.
void WifiMenu::update()
{
    // Lee UART sin esperar y limita el número de bytes por vuelta del bucle.
    char character;
    for (int remaining = 128; remaining > 0 && uart_read_bytes(UART_NUM_0, &character, 1, 0) == 1; --remaining)
    {
        if (character == '\r' || character == '\n')
        {
            if (character == '\r' || !previousWasCr)
            {
                handleSerialLine();
                serialInput = "";
                inputTooLong = false;
            }
            previousWasCr = character == '\r';
            continue;
        }

        previousWasCr = false;
        if (serialInput.length() < WifiCredentials::maxPasswordLength)
        {
            serialInput += character;
        }
        else
        {
            inputTooLong = true;
        }
    }
}
