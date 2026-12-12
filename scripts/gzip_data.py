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

Перед пропуском пересжатия распакованный .gz сравнивается с исходником:
время файлов может совпасть или быть выставлено неверно, поэтому mtime не
считает содержимое актуальным. Заголовок gzip пишется с mtime=0 и без имени
файла, чтобы образ LittleFS оставался воспроизводимым.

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

ESP8266 получает тот же интерфейс, что ESP32/C3. Источники лежат в
data32/. Для ESP8266 шесть модулей объединяются в pages.js, чтобы не
переполнить очередь соединений lwIP при загрузке страницы.
Ручная генерация обоих наборов: python scripts/gzip_data.py
"""

import gzip
import os
import re
import zlib

# Список соответствует маршрутам статических файлов в web::begin().
PAGE_MODULES = ("climate.js", "graph.js", "history.js",
                "schedule.js", "sensors.js", "system.js")
GZIP_TARGETS = ("index.html", "style.css", "app.js", "pages.js") + PAGE_MODULES


# Файл-источник версии UI и файл, куда подставляются ?v=.
UI_SOURCE = "app.js"
UI_CONSUMER = "index.html"

# const UI_VERSION = '1.1.8'
UI_VERSION_RE = re.compile(r"const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'")


def write_ui_asset(path, content):
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as existing:
            if existing.read() == content:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as output:
        output.write(content)


def build_esp8266_ui(source, target):
    def read_asset(name):
        with open(os.path.join(source, name), "r", encoding="utf-8") as asset:
            content = asset.read()
        # Исключаем оформление ESP32/C3 из исходников и gzip ещё до упаковки LittleFS.
        content = re.sub(r"^[ \t]*/\* ESP32 only \*/.*?/\* end ESP32 only \*/\n",
                         "", content, flags=re.MULTILINE | re.DOTALL)
        if "ESP32 only" in content:
            raise SystemExit("gzip_data: непарный маркер ESP32 only в " + name)
        return content

    html = read_asset("index.html").replace('<html lang="ru">', '<html lang="ru" data-platform="esp8266">')
    html = html.replace("Obsidian X · ESP32", "Obsidian X · ESP8266")
    # ESP8266 serves the inline SVG and has no separate favicon route.
    html = re.sub(r'^<!-- Advertise the largest ICO frame[^\n]*\n<link rel="icon" href="/favicon.ico[^\n]+\n',
                  "", html, flags=re.MULTILINE)
    version = UI_VERSION_RE.search(read_asset("app.js")).group(1)
    for name in PAGE_MODULES:
        pattern = r'^<script defer src="/' + re.escape(name) + r'\?v=[^"]+"></script>\n'
        replacement = '<script defer src="/pages.js?v=%s"></script>\n' % version if name == PAGE_MODULES[0] else ""
        html, count = re.subn(pattern, replacement, html, flags=re.MULTILINE)
        if count != 1:
            raise SystemExit("gzip_data: ожидается одна ссылка на %s в index.html" % name)
    if 'data-platform="esp8266"' not in html:
        raise SystemExit("gzip_data: не удалось задать платформу ESP8266 в index.html")

    parts = ["// Генерируется из data32/ скриптом scripts/gzip_data.py.\n"]
    for name in PAGE_MODULES:
        parts.append("\n// ---- %s ----\n" % name)
        parts.append(read_asset(name).rstrip() + "\n")
    write_ui_asset(os.path.join(target, "pages.js"), "'use strict';\n" + "".join(parts))
    write_ui_asset(os.path.join(target, "index.html"), html)
    # Keep a readable profile marker in the filesystem for diagnostics. The
    # OTA receiver validates platform/layout from the LittleFS superblock:
    # ESP8266 root-directory metadata may be beyond the first 8 KiB, which is
    # too much image data to stage in the small heap before erasing live FS.
    write_ui_asset(os.path.join(target, "000_THFS_ESP8266_L2.marker"),
                   "THERMOSTAT_FS=esp8266;layout=2\n")
    for name in ("app.js", "style.css"):
        write_ui_asset(os.path.join(target, name), read_asset(name))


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
    assets = "|".join(re.escape(name) for name in GZIP_TARGETS if name != "index.html")
    pattern = r'((?:href|src)="/(?:' + assets + r')\?v=)[^"]*"'
    new_html, n = re.subn(pattern,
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


def gzip_data(src_dir, project_dir):
    if os.path.basename(os.path.normpath(src_dir)) == "data":
        build_esp8266_ui(os.path.join(project_dir, "data32"), src_dir)
    sync_ui_version(src_dir)
    for entry in os.listdir(src_dir):
        if entry.endswith(".gz") and not os.path.exists(os.path.join(src_dir, entry[:-3])):
            os.remove(os.path.join(src_dir, entry))
            print("gzip_data: %s: исходника нет, устаревший .gz удалён" % entry)
    for name in GZIP_TARGETS:
        src = os.path.join(src_dir, name)
        dst = src + ".gz"
        if not os.path.exists(src):
            continue
        with open(src, "rb") as fin:
            payload = fin.read()
        if os.path.exists(dst):
            try:
                with gzip.open(dst, "rb") as existing:
                    if existing.read() == payload:
                        continue
            except (OSError, EOFError, zlib.error):
                # Повреждённый или незавершённый gzip всегда пересобираем.
                pass
        with open(dst, "wb") as raw:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw,
                               compresslevel=9, mtime=0) as fout:
                fout.write(payload)
        print("gzip_data: %s: %d -> %d байт" % (
            name, len(payload), os.path.getsize(dst)))


def _in_scons():
    # PlatformIO исполняет extra_scripts через exec в пространстве SCons,
    # где определён Import. При автономном запуске (python scripts/...)
    # его нет — тогда доступна только пересборка бандла pages.js.
    try:
        Import  # noqa: F821
        return True
    except NameError:
        return False


if _in_scons():
    Import("env")  # noqa: F821 — предоставляется PlatformIO
    gzip_data(env.subst("$PROJECT_DATA_DIR"), env.subst("$PROJECT_DIR"))
else:
    project_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for directory in ("data32", "data"):
        gzip_data(os.path.join(project_dir, directory), project_dir)
