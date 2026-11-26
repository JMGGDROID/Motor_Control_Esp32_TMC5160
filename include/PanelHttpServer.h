#pragma once

#include <mutex>
#include <string>
#include <vector>

#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// El servidor HTTP prepara las peticiones. Las órdenes se ejecutan en el bucle del motor.
class PanelHttpServer
{
public:
    void on(const char* uri, httpd_method_t method, void (*handler)());
    bool begin();
    void stop();
    void handleClient();
    std::string arg(const char* name) const;
    bool hasArg(const char* name) const;
    const std::string& header(const char* name) const;
    void sendHeader(const char* name, const char* value);
    void send(int status, const char* type = "text/plain", const std::string& content = {});
    void sendStatic(int status, const char* type, const char* content, int length = -1);

private:
    struct Route
    {
        PanelHttpServer* server;
        httpd_uri_t config;
        void (*handler)();
    };
    // Datos de entrada y respuesta. Un semáforo sincroniza la tarea HTTP con el bucle que ejecuta el manejador.
    struct Request
    {
        std::vector<std::pair<std::string, std::string>> arguments;
        std::vector<std::pair<const char*, const char*>> headers;
        std::string command;
        std::string body;
        std::string response;
        const char* staticResponse = nullptr;
        int staticResponseLength = -1;
        const char* type = "text/plain";
        int status = 500;
        void (*handler)() = nullptr;
        StaticSemaphore_t completionStorage;
        SemaphoreHandle_t completion = nullptr;
    };

    static esp_err_t dispatch(httpd_req_t* request);
    httpd_handle_t handle_ = nullptr;
    std::vector<Route> routes_;
    std::mutex mutex_;
    bool accepting_ = false;
    // El mutex protege la petición pendiente. Solo el bucle principal utiliza la petición activa.
    Request* pending_ = nullptr;
    Request* active_ = nullptr;
};
