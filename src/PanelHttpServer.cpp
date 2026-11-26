// Adaptador entre el servidor nativo ESP-IDF y las órdenes que se ejecutan en el bucle principal.
#include "PanelHttpServer.h"

#include <cstring>
#include <string_view>

namespace
{
constexpr size_t maxBodySize = 1024;

int hexDigit(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

// Deshace la codificación de formularios y parámetros URL. Los escapes incompletos se conservan literalmente.
std::string decode(std::string_view input)
{
    std::string result;
    result.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i)
    {
        char value = input[i];
        if (value == '+') value = ' ';
        else if (value == '%' && i + 2 < input.size())
        {
            const int high = hexDigit(input[i + 1]);
            const int low = hexDigit(input[i + 2]);
            if (high >= 0 && low >= 0)
            {
                value = static_cast<char>(16 * high + low);
                i += 2;
            }
        }
        result += value;
    }
    return result;
}

// Separa los pares clave=valor por ampersand y decodifica ambos campos.
void parseArguments(std::string_view input, std::vector<std::pair<std::string, std::string>>& output)
{
    while (!input.empty())
    {
        const auto count = input.find('&');
        const auto field = input.substr(0, count);
        const auto equal = field.find('=');
        if (equal != field.npos) output.emplace_back(decode(field.substr(0, equal)), decode(field.substr(equal + 1)));
        if (count == input.npos) break;
        input.remove_prefix(count + 1);
    }
}

const char* statusText(int status)
{
    switch (status)
    {
    case 200: return "200 OK";
    case 202: return "202 Accepted";
    case 204: return "204 No Content";
    case 400: return "400 Bad Request";
    case 403: return "403 Forbidden";
    case 409: return "409 Conflict";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
    }
}
}

void PanelHttpServer::on(const char* uri, httpd_method_t method, void (*handler)())
{
    routes_.push_back({this, {uri, method, dispatch, nullptr}, handler});
}

// Registra las rutas antes de aceptar trabajo. La tarea HTTP se ejecuta en el núcleo 0.
bool PanelHttpServer::begin()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.core_id = 0; // El núcleo 1 atiende el temporizador STEP y el control del motor.
    config.max_uri_handlers = routes_.size();
    config.lru_purge_enable = true;
    config.recv_wait_timeout = config.send_wait_timeout = 1;
    if (httpd_start(&handle_, &config) != ESP_OK) return false;
    for (auto& route : routes_)
    {
        route.config.user_ctx = &route;
        if (httpd_register_uri_handler(handle_, &route.config) != ESP_OK)
        {
            stop();
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    accepting_ = true;
    return true;
}

// Bloquea la entrada de nuevas peticiones y despierta con un 503 a quien espere una orden pendiente.
void PanelHttpServer::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
        if (pending_)
        {
            pending_->status = 503;
            xSemaphoreGive(pending_->completion);
            pending_ = nullptr;
        }
    }
    if (handle_) httpd_stop(handle_);
    handle_ = nullptr;
}

// Lee el cuerpo y los argumentos en la tarea HTTP. El objeto de petición vive hasta que el bucle principal señala su finalización.
// La tarea HTTP convierte el resultado en la respuesta que recibe el cliente.
esp_err_t PanelHttpServer::dispatch(httpd_req_t* http)
{
    if (http->content_len > maxBodySize)
        return httpd_resp_send_err(http, HTTPD_400_BAD_REQUEST, "Cuerpo de petición demasiado grande.");

    const auto& route = *static_cast<Route*>(http->user_ctx);
    auto& server = *route.server;
    Request request;
    request.handler = route.handler;

    char command[8]{};
    if (httpd_req_get_hdr_value_str(http, "X-MotorPAP-Command", command, sizeof(command)) == ESP_OK)
        request.command = command;

    const size_t queryLength = httpd_req_get_url_query_len(http);
    if (queryLength)
    {
        std::string query(queryLength + 1, '\0');
        if (httpd_req_get_url_query_str(http, query.data(), query.size()) == ESP_OK)
            parseArguments(std::string_view(query.data(), queryLength), request.arguments);
    }

    if (http->content_len)
    {
        char type[64]{};
        httpd_req_get_hdr_value_str(http, "Content-Type", type, sizeof(type));
        request.body.resize(http->content_len);
        for (size_t offset = 0; offset < request.body.size();)
        {
            const int received = httpd_req_recv(http, request.body.data() + offset, request.body.size() - offset);
            if (received <= 0) return ESP_FAIL;
            offset += received;
        }
        if (std::string_view(type).find("application/x-www-form-urlencoded") == 0)
            parseArguments(request.body, request.arguments);
    }

    request.completion = xSemaphoreCreateBinaryStatic(&request.completionStorage);
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(server.mutex_);
        if (server.accepting_ && !server.pending_)
        {
            server.pending_ = &request;
            queued = true;
        }
    }
    if (queued) xSemaphoreTake(request.completion, portMAX_DELAY);
    else request.status = 503;

    httpd_resp_set_status(http, statusText(request.status));
    httpd_resp_set_type(http, request.type);
    for (const auto& header : request.headers) httpd_resp_set_hdr(http, header.first, header.second);
    if (request.staticResponse)
        return httpd_resp_send(http, request.staticResponse, request.staticResponseLength);
    return httpd_resp_send(http, request.response.data(), request.response.size());
}

// Extrae una petición de la cola de una posición, ejecuta su manejador y devuelve el control a la tarea HTTP.
void PanelHttpServer::handleClient()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = pending_;
        pending_ = nullptr;
    }
    if (!active_) return;
    active_->handler();
    const auto complete = active_->completion;
    active_ = nullptr;
    xSemaphoreGive(complete);
}

// Busca un argumento por nombre. La clave especial plain devuelve el cuerpo recibido sin decodificar.
std::string PanelHttpServer::arg(const char* name) const
{
    if (strcmp(name, "plain") == 0) return active_->body;
    for (const auto& field : active_->arguments)
        if (field.first == name) return field.second;
    return {};
}

bool PanelHttpServer::hasArg(const char* name) const
{
    for (const auto& field : active_->arguments)
        if (field.first == name) return true;
    return false;
}

// Expone la única cabecera de entrada que recoge el adaptador, X-MotorPAP-Command.
const std::string& PanelHttpServer::header(const char*) const { return active_->command; }

void PanelHttpServer::sendHeader(const char* name, const char* value)
{
    active_->headers.emplace_back(name, value);
}

void PanelHttpServer::send(int status, const char* type, const std::string& content)
{
    active_->status = status;
    active_->type = type;
    active_->response = content;
}

// Referencia datos estáticos que siguen vivos al enviar la respuesta, como el HTML o el PNG incrustados.
void PanelHttpServer::sendStatic(int status, const char* type, const char* content, int length)
{
    active_->status = status;
    active_->type = type;
    active_->staticResponse = content;
    active_->staticResponseLength = length;
}
