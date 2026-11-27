#include "EthernetConnection.h"

#include <cstring>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_eth.h>
#include <esp_eth_netif_glue.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/def.h>
#include <nvs.h>

#include "EventLog.h"

namespace
{
constexpr auto resetPin = GPIO_NUM_7;
constexpr auto chipSelectPin = GPIO_NUM_9;
constexpr auto spiHost = SPI2_HOST;
constexpr int spiClockHz = 10000000;
constexpr char addressKey[] = "ipv4";
esp_netif_t* netif = nullptr;
WifiAddress configured{};
int64_t applyAfter = 0;
bool applyFailed = false;

bool readFactoryMac(uint8_t (&address)[6])
{
    spi_device_interface_config_t device{};
    device.command_bits = 16;
    device.address_bits = 8;
    device.clock_speed_hz = spiClockHz;
    device.spics_io_num = chipSelectPin;
    device.queue_size = 1;
    spi_device_handle_t spi = nullptr;
    if (spi_bus_add_device(spiHost, &device, &spi) != ESP_OK) return false;

    // SHAR empieza en 0x0009, en el bloque común del W5500.
    alignas(4) uint8_t buffer[8]{};
    spi_transaction_t read{};
    read.cmd = 0x0009;
    read.length = sizeof(address) * 8;
    read.rx_buffer = buffer;
    const auto result = spi_device_polling_transmit(spi, &read);
    spi_bus_remove_device(spi);
    constexpr uint8_t empty[6]{};
    if (result != ESP_OK || (buffer[0] & 1) || memcmp(buffer, empty, sizeof(empty)) == 0) return false;
    memcpy(address, buffer, sizeof(address));
    return true;
}

bool applyAddress(esp_netif_t* interface, const WifiAddress& address)
{
    const auto stopped = esp_netif_dhcpc_stop(interface);
    if (stopped != ESP_OK && stopped != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) return false;
    esp_netif_ip_info_t info{{htonl(address.ip)}, {htonl(address.mask)}, {htonl(address.gateway)}};
    if (esp_netif_set_ip_info(interface, &info) != ESP_OK) return false;
    if (address.manual()) return true;
    const auto started = esp_netif_dhcpc_start(interface);
    return started == ESP_OK || started == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED;
}
}

void EthernetConnection::preparePins()
{
    gpio_set_pull_mode(chipSelectPin, GPIO_PULLUP_ONLY);
    gpio_set_level(resetPin, 0);
    gpio_set_direction(resetPin, GPIO_MODE_OUTPUT);
}

void EthernetConnection::loadAddress()
{
    nvs_handle_t storage;
    if (nvs_open("motor-eth", NVS_READONLY, &storage) == ESP_OK)
    {
        WifiAddress saved{};
        size_t size = sizeof(saved);
        if (nvs_get_blob(storage, addressKey, &saved, &size) == ESP_OK &&
            size == sizeof(saved) && saved.valid(WifiMode::Station))
        {
            configured = saved;
        }
        nvs_close(storage);
    }
}

void EthernetConnection::begin()
{
    vTaskDelay(pdMS_TO_TICKS(10) + 1);
    gpio_set_level(resetPin, 1);
    // Da tiempo al microcontrolador del módulo para cargar la MAC. RDY no está cableado.
    vTaskDelay(pdMS_TO_TICKS(300) + 1);
    uint8_t factoryMac[6]{};
    if (!readFactoryMac(factoryMac))
    {
        EventLog::add("Ethernet: el WIZ550io no respondió con una MAC válida.");
        return;
    }

    spi_device_interface_config_t spi{};
    spi.clock_speed_hz = spiClockHz;
    spi.spics_io_num = chipSelectPin;
    spi.queue_size = 1;
    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(spiHost, &spi);
    w5500.int_gpio_num = -1;
    w5500.poll_period_ms = 10;
    eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
    phyConfig.reset_gpio_num = -1;
    phyConfig.phy_addr = 0;
    auto* mac = esp_eth_mac_new_w5500(&w5500, &macConfig);
    auto* phy = esp_eth_phy_new_w5500(&phyConfig);
    esp_eth_handle_t driver = nullptr;
    esp_eth_netif_glue_handle_t glue = nullptr;
    esp_netif_t* interface = nullptr;

    if (mac && phy)
    {
        esp_eth_config_t driverConfig = ETH_DEFAULT_CONFIG(mac, phy);
        esp_netif_config_t netifConfig = ESP_NETIF_DEFAULT_ETH();
        interface = esp_netif_new(&netifConfig);
        if (interface && esp_eth_driver_install(&driverConfig, &driver) == ESP_OK &&
            esp_eth_ioctl(driver, ETH_CMD_S_MAC_ADDR, factoryMac) == ESP_OK)
        {
            glue = esp_eth_new_netif_glue(driver);
            if (glue && esp_netif_attach(interface, glue) == ESP_OK &&
                (!configured.manual() || applyAddress(interface, configured)) &&
                esp_eth_start(driver) == ESP_OK)
            {
                netif = interface;
                EventLog::add("Ethernet: WIZ550io inicializado (%s).", configured.manual() ? "IPv4 fija" : "DHCP");
                return;
            }
        }
    }

    if (glue) esp_eth_del_netif_glue(glue);
    if (interface) esp_netif_destroy(interface);
    if (driver) esp_eth_driver_uninstall(driver);
    if (phy) phy->del(phy);
    if (mac) mac->del(mac);
    EventLog::add("Ethernet: no se pudo inicializar el WIZ550io.");
}

EthernetConnection::Status EthernetConnection::status()
{
    const bool link = netif && esp_netif_is_netif_up(netif);
    esp_netif_ip_info_t info{};
    if (link) esp_netif_get_ip_info(netif, &info);
    return {netif != nullptr, link, applyAfter != 0, applyFailed, configured,
            {ntohl(info.ip.addr), ntohl(info.netmask.addr), ntohl(info.gw.addr)}};
}

bool EthernetConnection::saveAddress(const WifiAddress& address)
{
    if (!address.valid(WifiMode::Station)) return false;
    nvs_handle_t storage;
    if (nvs_open("motor-eth", NVS_READWRITE, &storage) != ESP_OK) return false;
    const bool saved = nvs_set_blob(storage, addressKey, &address, sizeof(address)) == ESP_OK &&
                       nvs_commit(storage) == ESP_OK;
    nvs_close(storage);
    if (!saved) return false;
    configured = address;
    applyFailed = false;
    // Permite que la respuesta HTTP salga antes de cambiar la dirección de origen.
    if (netif) applyAfter = esp_timer_get_time() + 1000000;
    return true;
}

void EthernetConnection::update(bool motorIdle)
{
    if (!applyAfter || !motorIdle || esp_timer_get_time() < applyAfter) return;
    applyAfter = 0;
    applyFailed = !applyAddress(netif, configured);
    EventLog::add("Ethernet: %s", applyFailed ? "no se pudo aplicar la configuración IPv4."
                                            : "configuración IPv4 aplicada.");
}
