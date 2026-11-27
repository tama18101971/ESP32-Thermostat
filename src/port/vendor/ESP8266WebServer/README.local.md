# ESP8266WebServer local patch

This is the ESP8266WebServer source shipped with ESP8266 Arduino Core 3.1.2.
The upstream license and notices are retained in `LICENSE` and the source
headers.

The only local behavior change is in `src/Parsing-impl.h`: non-multipart
request bodies whose `Content-Length` exceeds `WEBSERVER_MAX_PLAIN_BODY` are
answered with HTTP 413 before `plainBuf` reads or allocates the body. The
PlatformIO value is 1024 bytes and must match `TH_HTTP_MAX_BODY` in
`include/config.h`. Multipart OTA uploads continue through the framework's
streaming upload callbacks.

The ESP8266 environment selects this directory through `lib_extra_dirs`.
When updating the Arduino core, rebase the parser guard and repeat the
oversized-body bench check before replacing this copy.
