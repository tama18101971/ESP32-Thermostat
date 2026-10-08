# -*- coding: utf-8 -*-
"""
ui_data_dir.py — pre-build скрипт PlatformIO: выбирает каталог Web UI
для образа LittleFS по целевой платформе.

Почему существует: UI 2.x (data/) обкатан на эталонной ESP8266 и там не
меняется, а UI 3.x (data32/) — новый интерфейс для ESP32 / ESP32-C3.
Backend (src/web/web.cpp) раздаёт фиксированный белый список имён файлов,
поэтому наборы различаются КАТАЛОГОМ, а имена внутри совпадают — и ни один
обработчик прошивки об этом не узнает.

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
            "ui_data_dir: каталог %s не найден — UI 3.x для ESP32 не создан" % UI_DIR_ESP32)
    env.Replace(PROJECT_DATA_DIR=target_dir)
    print("ui_data_dir: %s -> LittleFS из %s" % (env_name, UI_DIR_ESP32))
else:
    print("ui_data_dir: %s -> LittleFS из data (по умолчанию)" % env_name)
