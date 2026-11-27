# Declara el código del firmware, las cabeceras públicas y los componentes de ESP-IDF.
idf_component_register(
    SRCS
        "main.cpp"
        "EthernetConnection.cpp"
        "EventLog.cpp"
        "GcodePlanner.cpp"
        "MotorWebServer.cpp"
        "NetworkSelection.cpp"
        "PanelHttpServer.cpp"
        "Tmc5160.cpp"
        "WifiConnection.cpp"
        "WifiMenu.cpp"
        "WifiRadio.cpp"
        "WifiStorage.cpp"
    # Enlaza el PNG en el binario para que el servidor pueda entregarlo sin sistema de archivos.
    EMBED_FILES "../imagenes/motor_bipolar_web_simplificado.png"
    INCLUDE_DIRS "../include"
    REQUIRES driver esp_eth esp_event esp_http_server esp_netif esp_psram esp_timer esp_wifi nvs_flash spi_flash
)
