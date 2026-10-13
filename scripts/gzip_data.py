# -*- coding: utf-8 -*-
"""
gzip_data.py — pre-build скрипт PlatformIO: сжимает статику Web UI и
синхронизирует cache-buster версий.

Для каждого файла из GZIP_TARGETS в каталоге $PROJECT_DATA_DIR (data/ для
ESP8266, data32/ для ESP32/C3 — выбирает scripts/ui_data_dir.py) создаётся
соседний <имя>.gz, который serveFile() в src/web/web.cpp отдаёт клиенту,
объявившему Accept-Encoding: gzip. app.js занимает ~97 КБ в обычном виде
и ~26 КБ в gzip — на канале 2.4 ГГц с окном отправки TCP ~1 КБ это разница
между «страница грузится раза с двадцатого» и «грузится всегда».

Пересжатие выполняется, только если исходник новее .gz. Заголовок gzip
пишется с mtime=0 и без имени файла, чтобы образ LittleFS оставался
воспроизводимым и не менялся от одной сборки к другой без причины.

Подключён в platformio.ini ([env:esp8266], extra_scripts = pre:...),
поэтому .gz всегда свежие и при сборке прошивки, и при uploadfs.

СИНХРОНИЗАЦИЯ ?v= [BUG-059 followup]. Файлы с ?v= в ссылке кэшируются
браузером на год ("immutable"), поэтому единственный способ заставить
браузер забрать свежий app.js/style.css — поменять версию В САМОЙ ССЫЛКЕ
index.html. Прежде эти версии правились руками и немедленно разъехались
с UI_VERSION (app.js '1.1.8' против /app.js?v=1.0.30) — владелец тратил
Ctrl+F5, чтобы увидеть любой апдейт UI. Здесь UI_VERSION читается из
app.js и ?v= переписываются автоматически: рассинхрон невозможен по
построению. САМ bump UI_VERSION остаётся ручным решением — см. скилл
ui-release (.kilo/skills/ui-release/SKILL.md).
"""

import gzip
import os
import re

Import("env")  # noqa: F821 — предоставляется PlatformIO

# Только файлы, которые serveFile() отдаёт наружу (белый список маршрутов
# в web::begin()). Модули страниц грузятся лениво, но сжимаются так же.
#
# [L-03] pages.js — все страницы-модули одним файлом (см. data/pages.js и
# loadModule в app.js). Отдельные climate.js/graph.js/... остались в списке:
# во-первых, для ESP32-сборки (data32/ отдаёт свой набор, и serveFile() там
# Handling по своему), во-вторых для прямых запросов вручную. Если env не
# содержит файла — os.path.exists() его тихо пропустит.
GZIP_TARGETS = ("index.html", "style.css", "app.js", "pages.js",
                "climate.js", "graph.js", "history.js",
                "schedule.js", "sensors.js", "system.js")

# Файл-источник версии UI и файл, куда подставляются ?v=.
UI_SOURCE = "app.js"
UI_CONSUMER = "index.html"

# const UI_VERSION = '1.1.8'
UI_VERSION_RE = re.compile(r"const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'")


def sync_ui_version(src_dir):
    """Переписать ?v= в index.html по UI_VERSION из app.js.

    Правило простое: ?v= обязан равняться UI_VERSION, иначе браузер
    держит старый app.js год (immutable) и пользователь смотрит устаревший
    интерфейс, считая, что обновился. Версии style.css и app.js идут
    ОДНОЙ парой: UI_VERSION — версия всего UI.
    """
    src = os.path.join(src_dir, UI_SOURCE)
    dst = os.path.join(src_dir, UI_CONSUMER)
    if not (os.path.exists(src) and os.path.exists(dst)):
        return
    with open(src, "r", encoding="utf-8") as f:
        m = UI_VERSION_RE.search(f.read())
    if not m:
        print("gzip_data: ВНИМАНИЕ: UI_VERSION не найден в %s — ?v= не тронут" % UI_SOURCE)
        return
    version = m.group(1)
    with open(dst, "r", encoding="utf-8") as f:
        html = f.read()
    new_html, n = re.subn(r'((?:href|src)="/(?:style\.css|app\.js)\?v=)[^"]*"',
                          lambda m: m.group(1) + version + '"', html)
    if n == 0:
        print("gzip_data: ВНИМАНИЕ: ?v= ссылки не найдены в %s" % UI_CONSUMER)
        return
    if new_html != html:
        with open(dst, "w", encoding="utf-8", newline="\n") as f:
            f.write(new_html)
        print("gzip_data: %s: ?v= -> %s (%d ссылок)" % (UI_CONSUMER, version, n))
    elif n and "?v=" + version not in html:
        pass  # уже синхронизировано


def gzip_data():
    # Каталог UI выбирается сборкой: data/ для ESP8266, data32/ для
    # ESP32/C3 (переключает scripts/ui_data_dir.py через PROJECT_DATA_DIR).
    # Жмём именно тот набор, который уедет в образ LittleFS этого env.
    src_dir = env.subst("$PROJECT_DATA_DIR")  # noqa: F821
    sync_ui_version(src_dir)
    for name in GZIP_TARGETS:
        src = os.path.join(src_dir, name)
        dst = src + ".gz"
        if not os.path.exists(src):
            continue
        if os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
            continue
        with open(src, "rb") as fin:
            payload = fin.read()
        with open(dst, "wb") as raw:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw,
                               compresslevel=9, mtime=0) as fout:
                fout.write(payload)
        print("gzip_data: %s: %d -> %d байт" % (
            name, len(payload), os.path.getsize(dst)))


gzip_data()
