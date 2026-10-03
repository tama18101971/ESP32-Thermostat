/**
 * http.cpp — реализация port/http.h.
 *
 * СЕЙЧАС РЕАЛИЗОВАНА ТОЛЬКО ВЕТКА ESP8266. Ветка ESP32 появится вместе с
 * ESPAsyncWebServer: до него на ESP32 потоковая выдача всё равно не работает,
 * а обёртка, которая на ESP32 молча делает не то же самое, что на ESP8266,
 * хуже отсутствующей — она превратила бы известный обрыв в тихую порчу.
 * Шов при этом уже готов: web.cpp обращается только к Request / Response /
 * Server, поэтому переход затронет этот файл, а не 3400 строк прикладного кода.
 */
#include "http.h"
#include "target.h"

namespace port {

// ---------------------------------------------------------------------------
//  1) Мелкие обёртки
// ---------------------------------------------------------------------------

// Статический экземпляр нужен потому, что вызывающий код держит ССЫЛКУ на
// сокет весь ответ (writeChunked пишет прямо в него порциями). Значит ссылка
// должна вести на объект с временем жизни больше вызова обработчика.
//
// Присваивание копирует сам сокет (дескриптор), а не его содержимое, поэтому
// писать через полученный объект можно столько же, сколько писал через
// исходный. Копия нужна на ESP32, где client() возвращает значение; на
// ESP8266 достаточно взять ссылку как есть.
static WiFiClient s_client;

WiFiClient& httpRawClient(HttpServer& server) {
#if defined(TH_PLATFORM_ESP8266)
    return server.client();
#else
    s_client = server.client();
    return s_client;
#endif
}

WifiSecurity wifiScanSecurity(int index) {
#if defined(TH_PLATFORM_ESP8266)
    return (WiFi.encryptionType(index) != ENC_TYPE_NONE)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#else
    return (WiFi.encryptionType(index) != WIFI_AUTH_OPEN)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#endif
}

const char* otaErrorString() {
#if defined(TH_PLATFORM_ESP8266)
    static String s;                 // на ESP8266 API возвращает String
    s = Update.getErrorString();
    return s.c_str();
#else
    // errorString() возвращает const char*, поэтому копия не нужна.
    return Update.errorString();
#endif
}

void mdnsPoll() {
#if defined(TH_PLATFORM_ESP8266)
    // На ESP8266 отправка ответов другим участникам сети выполняется вручную:
    // без этого mDNS-ответы не рассылаются после появления в сети.
    MDNS.update();
#else
    // На ESP32 mDNS обслуживает ESP-NETIF, отдельного вызова не требуется.
#endif
}

// ---------------------------------------------------------------------------
//  2) Request / Response / Server — реализация на ESP8266
// ---------------------------------------------------------------------------
//
// Сервер доступен обработчикам через функцию, а не как член класса: web.cpp
// пользуется глобальным g_server в 124 местах, и передавать его в каждый
// обработчик значило бы менять их подписи. Статический указатель ставится при
// регистрации первого маршрута и не меняется, поэтому и состояние, и
// устойчивая ссылка на сокет остаются в силе между проходами loop().
static Server* s_server = nullptr;

Server* currentServer() { return s_server; }

namespace {

// Сокет для движка g_stream: только ESP8266, см. заголовок http.h.
#if !defined(TH_PLATFORM_ESP8266)
static WiFiClient s_streamClient;
#endif

} // namespace

// --- Request ---

bool Request::hasHeader(const char* name) const {
    return s_server && s_server->raw().hasHeader(name);
}

String Request::header(const char* name) const {
    return s_server ? s_server->raw().header(name) : String();
}

bool Request::hasArg(const char* name) const {
    return s_server && s_server->raw().hasArg(name);
}

String Request::arg(const char* name) const {
    return s_server ? s_server->raw().arg(name) : String();
}

String Request::uri() const {
    return s_server ? s_server->raw().uri() : String();
}

Method Request::method() const {
    if (!s_server) return Method::kGet;
    switch (s_server->raw().method()) {
        case HTTP_PUT:  return Method::kPut;
        case HTTP_POST: return Method::kPost;
        default:        return Method::kGet;
    }
}

// --- Response ---

void Response::setHeader(const char* name, const char* value) {
    if (s_server) s_server->raw().sendHeader(name, value);
}

void Response::send(int code, const char* contentType, const String& body) {
    if (s_server) s_server->raw().send(code, contentType, body);
}

void Response::send(int code, const char* contentType, const char* body) {
    if (s_server) s_server->raw().send(code, contentType, body);
}

void Response::sendContent(const char* body) {
    if (s_server) s_server->raw().sendContent(body);
}

void Response::endChunked() {
    if (s_server) s_server->raw().sendContent_P("", 0);
}

void Response::setContentLengthUnknown() {
#if defined(TH_PLATFORM_ESP8266)
    if (s_server) s_server->raw().setContentLength(CONTENT_LENGTH_UNKNOWN);
#else
    // На ESP32 длиной ответа управляет сетевой стой. Значение переносить некуда:
    // подставить настоящую длину здесь нельзя, её ещё не знает вызывающий.
    (void)0;
#endif
}

UploadStage Response::uploadStage() const {
#if defined(TH_PLATFORM_ESP8266)
    if (!s_server) return UploadStage::kNone;
    switch (s_server->raw().upload().status) {
        case UPLOAD_FILE_START: return UploadStage::kStart;
        case UPLOAD_FILE_WRITE: return UploadStage::kWrite;
        case UPLOAD_FILE_END:   return UploadStage::kEnd;
        default:                return UploadStage::kNone;
    }
#else
    return UploadStage::kNone;
#endif
}

size_t Response::uploadTotalSize() const {
#if defined(TH_PLATFORM_ESP8266)
    if (!s_server) return 0;
    return s_server->raw().upload().totalSize;
#else
    return 0;
#endif
}

size_t Response::uploadCurrentSize() const {
#if defined(TH_PLATFORM_ESP8266)
    if (!s_server) return 0;
    return s_server->raw().upload().currentSize;
#else
    return 0;
#endif
}

uint8_t* Response::uploadBuffer() const {
#if defined(TH_PLATFORM_ESP8266)
    if (!s_server) return nullptr;
    return s_server->raw().upload().buf;
#else
    return nullptr;
#endif
}

String Response::uploadName() const {
#if defined(TH_PLATFORM_ESP8266)
    if (!s_server) return String();
    return s_server->raw().upload().filename;
#else
    return String();
#endif
}

// --- Server ---

void Server::on(const char* path, Method method, Handler handler) {
    s_server = this;
    // Обёртка нужна, потому что обработчик у ESP8266WebServer не имеет
    // аргументов, а принимает его библиотека с указателем на this. Сама она
    // ничем не занимается: состояние и так доступно через req()/res().
    switch (method) {
        case Method::kPut:
            raw().on(path, HTTP_PUT, [handler]() { handler(); });
            break;
        case Method::kPost:
            raw().on(path, HTTP_POST, [handler]() { handler(); });
            break;
        case Method::kGet:
        default:
            raw().on(path, HTTP_GET, [handler]() { handler(); });
            break;
    }
}

void Server::on(const char* path, Method method, Handler uploadHandler,
                Handler postHandler) {
    s_server = this;
    auto wrap = [](Handler h) { return [h]() { if (h) h(); }; };
    switch (method) {
        case Method::kPut:
            raw().on(path, HTTP_PUT, wrap(uploadHandler), wrap(postHandler));
            break;
        case Method::kPost:
            raw().on(path, HTTP_POST, wrap(uploadHandler), wrap(postHandler));
            break;
        case Method::kGet:
        default:
            raw().on(path, HTTP_GET, wrap(uploadHandler), wrap(postHandler));
            break;
    }
}

void Server::onNotFound(Handler handler) {
    s_server = this;
    raw().onNotFound([handler]() { handler(); });
}

void Server::begin(uint16_t port) {
    s_server = this;
    raw().begin(port);
}

void Server::stop() {
    raw().stop();
}

void Server::collectRequestHeaders(const char* const* keys, size_t count) {
#if defined(TH_PLATFORM_ESP8266)
    // ESP8266WebServer::collectHeaders(const char*[], size_t) копирует ключи
    // в свой массив, но принимает его как const char**, то есть массив
    // указателей БЕЗ внешнего const. Поэтому мост собирается здесь, а не
    // передаётся указателем вызывающего: типы не совпадут.
    //
    // Размер ограничен HTTP_MAX_HEADERS (16) — столько ядро всё равно
    // запомнит, а лишние ключи были бы молча потеряны, то есть заголовок
    // выглядел бы как «не пришёл», и это хуже явной ошибки.
    static const size_t kMaxKeys = 16;
    const char* bridge[kMaxKeys];

    // Ветки на count == 0 здесь нет намеренно: collectHeaders(nullptr, 0)
    // разрешается в вариативный шаблон, а не в перегрузку с массивом, и падает
    // при компиляции. Нулевой список заголовков и не передан быть не может —
    // тогда ядро не собирало бы ни Authorization, ни ETag.
    if (count > kMaxKeys) count = kMaxKeys;
    for (size_t i = 0; i < count; ++i) bridge[i] = keys[i];
    raw().collectHeaders(bridge, count);
#else
    // ESP32 разбирает все заголовки запроса сам, обход не нужен.
    (void)keys;
    (void)count;
#endif
}

void Server::poll() {
    raw().handleClient();
}

WiFiClient& Server::rawClient() {
#if defined(TH_PLATFORM_ESP8266)
    return raw().client();
#else
    s_streamClient = raw().client();
    return s_streamClient;
#endif
}

} // namespace port
