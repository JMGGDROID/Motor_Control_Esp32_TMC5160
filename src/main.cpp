// Punto de entrada del firmware. Coordina el motor, el menú serie y el servicio web.
#include <cstdio>
#include <driver/rmt_tx.h>
#include <esp_event.h>
#include <esp_flash.h>
#include <esp_psram.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "EthernetConnection.h"
#include "EventLog.h"
#include "GcodePlanner.h"
#include "MotorWebServer.h"
#include "NetworkSelection.h"
#include "Tmc5160.h"
#include "Uptime.h"
#include "WifiConnection.h"
#include "WifiMenu.h"

namespace
{
constexpr gpio_num_t statusLedPin = GPIO_NUM_48;
constexpr uint8_t statusLedBrightness = 24;
constexpr uint32_t blinkHalfPeriodMs = 250;

enum class LedColor { off, red, green, blue };

rmt_channel_handle_t ledChannel = nullptr;
rmt_encoder_handle_t ledEncoder = nullptr;

// Configura el periférico RMT a 10 MHz para emitir la trama del LED direccionable en GPIO 48.
void beginStatusLed()
{
    rmt_tx_channel_config_t channel{};
    channel.gpio_num = statusLedPin;
    channel.clk_src = RMT_CLK_SRC_DEFAULT;
    channel.resolution_hz = 10000000;
    channel.mem_block_symbols = 48;
    channel.trans_queue_depth = 1;
    ESP_ERROR_CHECK(rmt_new_tx_channel(&channel, &ledChannel));
    rmt_copy_encoder_config_t encoder{};
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&encoder, &ledEncoder));
    ESP_ERROR_CHECK(rmt_enable(ledChannel));
}

// Codifica los 24 bits GRB en pulsos RMT y añade el intervalo bajo que hace que el LED aplique el color.
bool writeStatusLed(LedColor color)
{
    // El WS2812 recibe los canales en orden verde, rojo y azul.
    const uint8_t channels[]{
        color == LedColor::green ? statusLedBrightness : uint8_t(0),
        color == LedColor::red ? statusLedBrightness : uint8_t(0),
        color == LedColor::blue ? statusLedBrightness : uint8_t(0),
    };
    static rmt_symbol_word_t symbols[25];
    size_t index = 0;
    for (const auto value : channels)
    {
        for (unsigned bit = 0x80; bit; bit >>= 1)
        {
            auto& symbol = symbols[index++];
            symbol.level0 = 1;
            symbol.duration0 = value & bit ? 8 : 4;
            symbol.level1 = 0;
            symbol.duration1 = value & bit ? 4 : 8;
        }
    }
    symbols[24].duration0 = symbols[24].duration1 = 400;
    rmt_transmit_config_t transmit{};
    return rmt_transmit(ledChannel, ledEncoder, symbols, sizeof(symbols), &transmit) == ESP_OK &&
           rmt_tx_wait_all_done(ledChannel, -1) == ESP_OK;
}

// Deriva el color del estado del driver. El parpadeo comienza al detectar movimiento y se transmite solo si cambia el color.
void updateStatusLed()
{
    static LedColor previousColor = LedColor::off;
    static bool wasMoving = false;
    static uint32_t movementStartedAt = 0;

    const bool enabled = Tmc5160::isEnabled();
    const bool moving = enabled && Tmc5160::isMoving();
    const uint32_t now = millis();
    if (moving && !wasMoving) movementStartedAt = now;
    wasMoving = moving;

    LedColor color = enabled ? LedColor::green : LedColor::red;
    if (moving)
    {
        color = ((now - movementStartedAt) / blinkHalfPeriodMs) % 2 == 0 ? LedColor::blue : LedColor::off;
    }

    if (color == previousColor) return;
    if (writeStatusLed(color)) previousColor = color;
}
}

// Inicializa el driver y el puerto serie. Si no hay una red guardada, abre el menú de selección.
extern "C" void app_main()
{
    uint32_t flashSize = 0;
    esp_flash_get_size(nullptr, &flashSize);
    puts("\nMotorPAP - ESP32-S3 iniciado");
    printf("Flash: %lu MiB | PSRAM: %lu MiB\n",
           static_cast<unsigned long>(flashSize / (1024 * 1024)),
           static_cast<unsigned long>(esp_psram_get_size() / (1024 * 1024)));
    EventLog::add("ESP32-S3 iniciado. Motivo de reinicio: %d", static_cast<int>(esp_reset_reason()));
    EthernetConnection::preparePins();
    Tmc5160::begin();
    Tmc5160::update();
    beginStatusLed();
    updateStatusLed();

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    NetworkSelection::begin();
    const bool wifiSelected = NetworkSelection::active() == NetworkSelection::Interface::wifi;
    WifiMenu::begin();
    MotorWebServer::begin();
    EthernetConnection::loadAddress();
    if (wifiSelected)
    {
        puts("Interfaz activa: Wi-Fi. Envia E por serie para activar Ethernet.");
        if (!WifiConnection::begin()) WifiMenu::showNetworks();
    }
    else
    {
        puts("Interfaz activa: Ethernet. Envia R por serie para recuperar el Wi-Fi.");
        EthernetConnection::begin();
    }
    // El bucle atiende las tareas en serie. El temporizador STEP funciona por interrupción y la tarea HTTP entrega aquí las órdenes.
    while (true)
    {
        Tmc5160::update();
        GcodePlanner::update();
        WifiMenu::update();
        if (wifiSelected && !NetworkSelection::pending() && WifiConnection::update())
        {
            WifiMenu::showNetworks();
        }
        EthernetConnection::update(!Tmc5160::isEnabled() && !Tmc5160::isMoving());
        MotorWebServer::update(WifiConnection::isOnline());
        NetworkSelection::update();
        updateStatusLed();
        vTaskDelay(1);
    }
}
