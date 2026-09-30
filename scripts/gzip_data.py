# -*- coding: utf-8 -*-
"""
gzip_data.py — pre-build скрипт PlatformIO: сжимает статику Web UI.

Для каждого файла из GZIP_TARGETS в каталоге data/ создаётся соседний
<имя>.gz, который serveFile() в src/web/web.cpp отдаёт клиенту, объявившему
Accept-Encoding: gzip. app.js занимает ~97 КБ в обычном виде и ~26 КБ в
gzip — на канале 2.4 ГГц с окном отправки TCP ~1 КБ это разница между
«страница грузится раза с двадцатого» и «грузится всегда».

Пересжатие выполняется, только если исходник новее .gz. Заголовок gzip
пишется с mtime=0 и без имени файла, чтобы образ LittleFS оставался
воспроизводимым и не менялся от одной сборки к другой без причины.

Подключён в platformio.ini ([env:esp8266], extra_scripts = pre:...),
поэтому .gz всегда свежие и при сборке прошивки, и при uploadfs.
"""

import gzip
import os

Import("env")  # noqa: F821 — предоставляется PlatformIO

# Только файлы, которые serveFile() отдаёт наружу (белый список маршрутов
# в web::begin()).
GZIP_TARGETS = ("index.html", "style.css", "app.js")


def gzip_data():
    src_dir = os.path.join(env.subst("$PROJECT_DIR"), "data")  # noqa: F821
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
