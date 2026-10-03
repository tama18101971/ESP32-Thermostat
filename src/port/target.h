/**
 * port/target.h — определение платформы и платы.
 *
 * ЗАЧЕМ ОТДЕЛЬНЫЙ ФАЙЛ. Выбор платформенной реализации делается ровно в одном
 * месте — здесь. Всё остальное в src/port обращается к port::kPlatform и
 * не содержит собственных условных директив.
 * Правило проекта: #if по платформе допустим ТОЛЬКО в src/port/.
 *
 * МАКРОСЫ ИЗ СБОРКИ. platformio.ini задаёт ровно один из TH_PLATFORM_ESP8266 /
 * TH_PLATFORM_ESP32. Всё остальное (пины, активные уровни, геометрия флеша,
 * границы OTA, порог кучи) приходит оттуда же через TH_* — см. config.h,
 * где у каждого такого макроса есть #ifndef-фолбэк со значением ESP8266.
 * Это позволяет собирать прошивку и вне PlatformIO, но менять плату следует
 * только в platformio.ini рядом с board = ...
 */
#ifndef TH_PORT_TARGET_H
#define TH_PORT_TARGET_H

// Определяем целевую платформу, если сборка не сказала явно.
// Сборка всегда говорит явно; этот блок нужен только для «голой» компиляции
// одного файла в IDE.
#if !defined(TH_PLATFORM_ESP8266) && !defined(TH_PLATFORM_ESP32)
#  if defined(ARDUINO_ARCH_ESP8266)
#    define TH_PLATFORM_ESP8266 1
#  elif defined(ARDUINO_ARCH_ESP32)
#    define TH_PLATFORM_ESP32 1
#  else
#    error "Target platform is unknown. Build through PlatformIO, or define TH_PLATFORM_ESP8266 / TH_PLATFORM_ESP32."
#  endif
#endif

#if defined(TH_PLATFORM_ESP8266) && defined(TH_PLATFORM_ESP32)
#  error "TH_PLATFORM_ESP8266 and TH_PLATFORM_ESP32 are both defined. Check build_flags in platformio.ini."
#endif

namespace port {

enum class Platform {
    kEsp8266,
    kEsp32
};

constexpr Platform kPlatform =
#if defined(TH_PLATFORM_ESP8266)
    Platform::kEsp8266;
#else
    Platform::kEsp32;
#endif

constexpr bool kIsEsp8266 = (kPlatform == Platform::kEsp8266);
constexpr bool kIsEsp32   = (kPlatform == Platform::kEsp32);

// Человекочитаемое имя платформы для журнала. Используется в бантнере,
// чтобы по логу было видно, на какой плате идёт прошивка: при отладке на двух
// стендах подряд это первое, на что смотрят.
constexpr const char* kPlatformName =
#if defined(TH_PLATFORM_ESP8266)
    "ESP8266";
#else
    "ESP32";
#endif

} // namespace port

#endif // TH_PORT_TARGET_H
