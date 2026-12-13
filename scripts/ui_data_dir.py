# -*- coding: utf-8 -*-
"""
ui_data_dir.py — pre-build скрипт PlatformIO: выбирает каталог Web UI
для образа LittleFS по целевой платформе.

Исходники Aura Orbit лежат в data32/ и используются напрямую на ESP32/C3.
Для ESP8266 scripts/gzip_data.py генерирует адаптированный набор в data/.

Механизм: PlatformIO собирает образ FS из $PROJECT_DATA_DIR (проверено по
builder/main.py платформ espressif8266/espressif32 — в обеих образ littlefs
строится из "$PROJECT_DATA_DIR"). Pre-скрипт выполняется до построения
таргета buildfs, поэтому замена переменной окружения SCons здесь законна
и минимально инвазивна: ни одной правки .cpp, выбор — ровно по имени env.

Подключён в platformio.ini ТОЛЬКО в env:esp32 и env:esp32-c3:
    extra_scripts =
        pre:scripts/ui_data_dir.py     <- первым, до gzip_data.py
        pre:scripts/platform_guard.py
        pre:scripts/gzip_data.py
env:esp8266 скрипт не получает намеренно: там каталог по умолчанию (data/),
и лишняя точка отказа эталону не нужна.
"""

import os

Import("env")  # noqa: F821 — предоставляется PlatformIO

UI_DIR_ESP32 = "data32"

env_name = env.subst("$PIOENV")
if env_name in ("esp32", "esp32-c3"):
    target_dir = os.path.join(env.subst("$PROJECT_DIR"), UI_DIR_ESP32)
    if not os.path.isdir(target_dir):
        # Явная ошибка лучше, чем молча собранный образ со СТАРЫМ UI:
        # без каталога data32 у ESP32 уехал бы чужой интерфейс.
        raise SystemExit(
            "ui_data_dir: каталог %s с ресурсами Aura Orbit не найден" % UI_DIR_ESP32)
    env.Replace(PROJECT_DATA_DIR=target_dir, THERMOSTAT_UI_PLATFORM={"esp32": 1, "esp32-c3": 2}[env_name])
    print("ui_data_dir: %s -> LittleFS из %s" % (env_name, UI_DIR_ESP32))
else:
    print("ui_data_dir: %s -> LittleFS из data (по умолчанию)" % env_name)
