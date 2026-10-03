/**
 * port/http.h — HTTP-сервер как прослойка над различиями ESP8266 и ESP32.
 *
 * Три слоя, от мелкого к крупному:
 *
 *   1) Мелкие обёртки (ниже по файлу): сокет запроса, шифрование сети, строка
 *      ошибки OTA, mDNS. Каждая закрывает ОДНО расхождение.
 *
 *   2) Request / Response / Server: прослойка, через которую живёт web.cpp.
 *      Её цель — чтобы web.cpp НЕ знал библиотеки: ни ESP8266WebServer, ни
 *      ESPAsyncWebServer. Иначе получилось бы две почти одинаковые копии
 *      web.cpp на 3400 строк, и любая правка (пароль точки доступа, проверка
 *      токена, поле в JSON) пришлась бы делать дважды — а расхождение копий
 *      обнаружилось бы на стенде, то есть уже после установки у владельца.
 *
 *   3) Потоковая выдача — её здесь НЕТ, и это не упущение. Ручной движок
 *      g_stream (writeChunked, streamChunkRoom, streamRespondHead) держит сокет
 *      открытым через несколько проходов loop(). Это возможно только потому,
 *      что ESP8266WebServer сохраняет клиента после возврата из обработчика
 *      (HTTP_MAX_CLOSE_WAIT); ESP32 сбрасывает его в том же проходе, поэтому
 *      client().connected() уже ложно, и отдача обрывается на нуле байт.
 *      Проверено на железе 03.10.2026:
 *          HTTP: client gone mid-stream (index.html), delivered 0 of 0 items
 *      Значит для ESP32 поток отдаёт не этот движок, а сам сетевой стек
 *      (beginChunkedResponse / AsyncResponseStream), и это расхождение
 *      закрывается отдельным швом, а не подгонкой этого.
 *
 * ФОРМА ИМЁН СОГЛАСОВАНА С WEB.CPP: sendHeader принимает только const char*,
 * потому что ESPAsyncWebServer::sendHeader(const char*, const char*) не имеет
 * перегрузки со String, и подпись выбрана так, чтобы обе платформы совпали без
 * перегрузок.
 */
#ifndef TH_PORT_HTTP_H
#define TH_PORT_HTTP_H

#include "net_headers.h"

namespace port {

// ---------------------------------------------------------------------------
//  1) Мелкие обёртки: по одной на расхождение
// ---------------------------------------------------------------------------

/** Устойчивая ссылка на сокет текущего запроса.
 *
 *  ВНИМАНИЕ, ОГРАНИЧЕНИЕ ПРЕДПОЛАГАЕТ ESP8266. Используется только движком
 *  g_stream, который на ESP32 не работает (см. заголовок файла). На ESP32
 *  функция остаётся, чтобы web.cpp собирался, но поток через неё не идёт. */
WiFiClient& httpRawClient(HttpServer& server);

/** Открытая (незащищённая) сеть. Внутреннее перечисление, чтобы в коде
 *  сканирования сетей не встречалось ни ENC_TYPE_NONE, ни WIFI_AUTH_OPEN. */
enum class WifiSecurity : uint8_t {
    kOpen,
    kSecured
};

/** Тип шифрования i-й найденной сети. */
WifiSecurity wifiScanSecurity(int index);

/** Описание последней ошибки OTA. Указатель действителен до следующего вызова. */
const char* otaErrorString();

/** Поддержать mDNS в сети. На ESP32 — ничего: mDNS обслуживает ESP-NETIF. */
void mdnsPoll();

// ---------------------------------------------------------------------------
//  2) Request / Response / Server
// ---------------------------------------------------------------------------

/** HTTP-метод маршрута.
 *
 *  Своё перечисление, а не HTTPMethod библиотеки: в ESPAsyncWebServer это
 *  перечисление WebRequestMethod с другими значениями, и без собственного типа
 *  в web.cpp пришлось бы включать заголовок платформы. */
enum class Method : uint8_t { kGet, kPut, kPost };

/** Запрос в терминах маршрута. Только чтение, только на время обработчика. */
class Request {
public:
    bool   hasHeader(const char* name) const;
    String header(const char* name) const;

    bool   hasArg(const char* name) const;
    String arg(const char* name) const;

    String uri() const;
    Method method() const;
};

/** Стадия multipart-загрузки текущего запроса (только OTA). */
enum class UploadStage : uint8_t { kNone, kStart, kWrite, kEnd };

/** Ответ маршруту.
 *
 *  Ограничение сразу, потому что потом его легко нарушить: setHeader()
 *  принимает ТОЛЬКО const char*. Значения, которые живут в String, раньше
 *  приходилось бы конвертировать, и на ESP8266 это означало бы ещё и копию в
 *  куче. Все вызывающие места и так передают литералы или строки из буфера,
 *  живущего дольше ответа. */
class Response {
public:
    void setHeader(const char* name, const char* value);
    void send(int code, const char* contentType, const String& body);
    void send(int code, const char* contentType, const char* body);

    /** Дописать тело без завершения ответа (перенаправление подтверждения OTA).
     *
     *  Соответствует sendContent(). После последнего вызова обязан следовать
     *  endChunked() — на ESP8266 это завершающий пустой кадр chunked-потока,
     *  который иначе не отправляется и клиент ждёт конца документа. */
    void sendContent(const char* body);
    void endChunked();

    /** Ограничить длину ответа для потоковой отдачи.
     *
     *  CONTENT_LENGTH_UNKNOWN передаётся как есть: на ESP8266 это признак
     *  «длина неизвестна, тело придёт порциями». На ESP32 вызов принимается и
     *  не делает ничего, потому что там длиной потока управляет сам сетевой
     *  стек, и подмена этого поведения была бы молчаливой ложью. */
    void setContentLengthUnknown();

    /** Часть multipart-аплоада текущего запроса (только OTA).
     *
     *  Заменяет прямой доступ к HTTPUpload: тот тип принадлежит библиотеке, и
     *  без обёртки его имя утекло бы в прикладной код — то есть в web.cpp,
     *  который по определению не должен знать библиотеку. */
    UploadStage uploadStage() const;
    size_t      uploadTotalSize() const;
    size_t      uploadCurrentSize() const;
    /** Указатель не константный: Update.write() принимает uint8_t*, и снятие
     *  константности здесь честнее, чем каст в прикладном коде. */
    uint8_t*    uploadBuffer() const;
    String      uploadName() const;
};

/** Сервер: регистрация маршрутов и жизненный цикл.
 *
 *  Форма обработчика совпадает с ESP8266WebServer (void(), без аргументов,
 *  состояние берётся через req()/res()). Это сделано намеренно: при смене
 *  библиотеки менять вид обработчика нельзя, иначе пришлось бы переписывать
 *  все 27 маршрутов, а не только место их регистрации. */
class Server {
public:
    using Handler = void (*)();

    void on(const char* path, Method method, Handler handler);
    void on(const char* path, Method method, Handler uploadHandler, Handler postHandler);
    void onNotFound(Handler handler);

    void begin(uint16_t port);
    void stop();
    void poll();

    Request&  req()  { return request_; }
    Response& res()  { return response_; }

    /** Устойчивая ссылка на сокет запроса — ТОЛЬКО для движка g_stream.
     *
     *  Держать её в общем интерфейсе нельзя: на ESP32 движок не работает вовсе
     *  (см. заголовок файла), и метод, который там ничего не делает, выглядел
     *  бы как работающий. Он живёт здесь, чтобы web.cpp собирался на обеих
     *  платформах одинаково, и весь реальный смысл его — только ESP8266. */
    WiFiClient& rawClient();

    /** Доступ к серверу платформы напрямую.
     *
     *  Существует для тех мест web.cpp, которые по существу пишут в сокет
     *  сами: ручная отдача chunked-ответов. Это самый узкий выход из
     *  прослойки, и его нельзя расширять: всё, что можно выразить через
     *  Request/Response, обязано быть выражено ими. */
    HttpServer& raw() { return server_; }

    /** Заранее попросить ядро разобрать перечисленные заголовки.
     *
     *  Обход ESP8266: без него hasHeader() всегда false, то есть
     *  X-Auth-Token и Origin не доходят — при том что секрет отвергается
     *  ВСЕГДА, а CSRF молча возвращает true. На ESP32 ядро разбирает все
     *  заголовки само, и вызов не нужен, поэтому он пустой. */
    void collectRequestHeaders(const char* const* keys, size_t count);

private:
    HttpServer server_;
    Request    request_;
    Response   response_;
};

/** Зарегистрированный сервер. Обработчики обращаются к нему вместо того,
 *  чтобы принимать его аргументом: менять подписи всех маршрутов ради этого
 *  нельзя. До первой регистрации возвращает nullptr. */
Server* currentServer();

} // namespace port

#endif // TH_PORT_HTTP_H
