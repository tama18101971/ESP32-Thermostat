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

СБОРКА pages.js [L-03, UI 3.4.0]. data/ (ESP8266) — это UI 3.x, чьи
страницы-модули живут ТОЛЬКО в data32/ (единственный экземпляр: BUG-065
пришлось править в ТРЁХ местах — data32/graph.js, data/graph.js и
data/pages.js — и дубль в data/ убран). ESP8266 не может грузить шесть
модулей по одному (одно соединение за раз + SYN-бэклог 5 — седьмой запрос
в порт не доходит), поэтому для data/ здесь собирается бандл pages.js =
склейка data32/{climate,graph,history,schedule,sensors,system}.js.
Перезаписывается только при изменении, чтобы не дёргать gzip по mtime.
Отдельный запуск без PlatformIO:  python scripts/gzip_data.py
"""

import gzip
import json
import os
import re

# Только файлы, которые serveFile() отдаёт наружу (белый список маршрутов
# в web::begin()). Модули страниц грузятся лениво, но сжимаются так же.
#
# [L-03] pages.js — все страницы-модули одним файлом. В data/ (ESP8266,
# UI 3.4.x) отдельных модулей НЕТ: их единственный экземпляр — data32/,
# а бандл собирается build_pages_bundle() ниже. В data32/ (ESP32/C3)
# бандл не нужен (стек параллелен) и не собирается; там жмутся сами
# модули. Отсутствующего в каталоге файла os.path.exists() тихо пропустит.
GZIP_TARGETS = ("index.html", "style.css", "app.js", "pages.js",
                "climate.js", "graph.js", "history.js",
                "schedule.js", "sensors.js", "system.js")

# Порядок модулей в бандле — порядок разделов; значения не имеет, каждый
# модуль — IIFE с собственной областью, регистрирующий себя через
# window.TH.register('<name>', ...).
PAGE_MODULES = ("climate.js", "graph.js", "history.js",
                "schedule.js", "sensors.js", "system.js")

PAGES_HEADER = """'use strict';
// [L-03] Все страницы-модули одним файлом. СОБИРАЕТСЯ АВТОМАТИЧЕСКИ из
// data32/{climate,graph,history,schedule,sensors,system}.js скриптом
// scripts/gzip_data.py при каждой сборке образа FS (и вручную:
// python scripts/gzip_data.py). НЕ РЕДАКТИРОВАТЬ — правится источник
// в data32/, этот файл перезаписывается.
//
// ЗАЧЕМ ОДИН ФАЙЛ. ESP8266 принимает ОДНО соединение за раз, и очередь
// lwIP вмещает 5 SYN'ов. Шесть отдельных модулей + index.html + style.css
// + app.js — это девять одновременных запросов: седьмой и следующие в порт
// не доходят вовсе, и раздел интерфейса остаётся нерабочим. Одним файлом
// страницы запрашиваются одним соединением, а не шестью.
//
// ПОВЕДЕНИЕ НЕ МЕНЯЕТСЯ. Каждый модуль — IIFE, который вызывает
// TH.register(): ни один не оставляет имён в общей области, поэтому
// склейка безопасна.
"""

# Файл-источник версии UI и файл, куда подставляются ?v=.
UI_SOURCE = "app.js"
UI_CONSUMER = "index.html"

# const UI_VERSION = '1.1.8'
UI_VERSION_RE = re.compile(r"const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'")


def load_strip_rules(project_dir):
    """Правила сборки ESP8266-бандла (scripts/ui8266_strip.json).

    Единый источник правил: их же читает tools/check_ui.js при проверке
    свежести бандла, чтобы два источника истины не разъезжались.
    """
    path = os.path.join(project_dir, "scripts", "ui8266_strip.json")
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def apply_strip_rules(text, rules, name, fired):
    """Вырезать из текста модуля фичи, неподдерживаемые на ESP8266.

    Правила — диапазоны (от from до to) и замены. Якорь живёт в ОДНОМ модуле,
    поэтому правило, не нашедшее себя в этом модуле, пропускается; сборка
    в конце требует, чтобы КАЖДОЕ правило сработало ровно один раз на весь
    бандл (счётчик fired). Так правило не «отваливается» молча при правке
    data32: молча отдать бандл с интерфейсом несуществующей функции хуже,
    чем упасть сборкой.
    """
    for i, r in enumerate(rules.get("ranges", [])):
        start = text.find(r["from"])
        if start < 0:
            continue
        end = text.find(r["to"], start + len(r["from"]))
        if end < 0:
            raise SystemExit(
                "ui8266_strip: якорь to не найден в %s (%s): %r"
                % (name, r.get("why", ""), r["to"][:60]))
        if r.get("toInclusive"):
            nl = text.find("\n", end)
            end = (nl + 1) if nl >= 0 else len(text)
        text = text[:start] + text[end:]
        fired["range:%d" % i] = fired.get("range:%d" % i, 0) + 1
    for i, r in enumerate(rules.get("replaces", [])):
        if r["from"] not in text:
            continue
        text = text.replace(r["from"], r["to"])
        fired["replace:%d" % i] = fired.get("replace:%d" % i, 0) + 1
    return text


def check_strip_rules(rules, fired):
    """Каждое правило обязано сработать ровно один раз на весь бандл."""
    keys = ["range:%d" % i for i in range(len(rules.get("ranges", [])))] + \
           ["replace:%d" % i for i in range(len(rules.get("replaces", [])))]
    for key in keys:
        n = fired.get(key, 0)
        if n != 1:
            raise SystemExit(
                "ui8266_strip: правило %s сработало %d раз (нужен ровно 1) — "
                "якорь пропал или стал неоднозначным; см. scripts/ui8266_strip.json"
                % (key, n))


def build_pages_bundle(project_dir):
    """Собрать data/pages.js из модулей data32/ (единственный экземпляр).

    Вызывается только для каталога data/ (ESP8266): там страниц у UI 3.x
    нет по одной — платформа не выдерживает шесть параллельных запросов.
    Запись — только при изменении содержимого, чтобы не ломать
    mtime-логику gzip ниже и воспроизводимость образа.
    """
    src_dir = os.path.join(project_dir, "data32")
    out = os.path.join(project_dir, "data", "pages.js")
    if not os.path.isdir(src_dir):
        # Явная ошибка лучше образа со старым бандлом: без data32 у ESP8266
        # уехали бы страницы месячной давности.
        raise SystemExit(
            "gzip_data: каталог data32 не найден — не из чего собрать data/pages.js")
    rules = load_strip_rules(project_dir)
    fired = {}
    parts = [PAGES_HEADER]
    for name in PAGE_MODULES:
        with open(os.path.join(src_dir, name), "r", encoding="utf-8") as f:
            content = apply_strip_rules(f.read().rstrip() + "\n", rules, name, fired)
        parts.append("\n// ---- %s ----\n" % name)
        parts.append(content)
    check_strip_rules(rules, fired)
    bundle = "".join(parts)
    for bad in rules.get("forbidden", []):
        if bad in bundle:
            raise SystemExit(
                "ui8266_strip: в ESP8266-бандле остался запрещённый фрагмент %r "
                "(см. scripts/ui8266_strip.json)" % bad)
    if os.path.exists(out):
        with open(out, "r", encoding="utf-8") as f:
            if f.read() == bundle:
                return
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(bundle)
    print("gzip_data: data/pages.js <- data32 (%d байт)" % len(bundle.encode("utf-8")))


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
    if os.path.basename(os.path.normpath(src_dir)) == "data":
        # [L-03] Бандл страниц ESP8266 — из единственного экземпляра
        # модулей в data32/; собирается ДО gzip, чтобы сжалась свежая копия.
        build_pages_bundle(env.subst("$PROJECT_DIR"))  # noqa: F821
    sync_ui_version(src_dir)
    # [STALE-GZ] .gz без исходника — мёртвый груз. До [L-03] в data/ жили
    # отдельные модули climate.js и т.п.; после перехода на бандл pages.js их
    # исходники удалены, а .gz остались в старых чекаутах: они уезжают в образ
    # LittleFS, но не отдаются никогда — app.js запрашивает только pages.js.
    # Считаем инвариантом «.gz существует, только если есть исходник» (верно
    # и для data32/ — там исходники на все файлы) и выметаем нарушителей.
    for entry in os.listdir(src_dir):
        if entry.endswith(".gz") and not os.path.exists(os.path.join(src_dir, entry[:-3])):
            os.remove(os.path.join(src_dir, entry))
            print("gzip_data: %s: исходника нет, устаревший .gz удалён" % entry)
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
    gzip_data()
else:
    # Автономный режим: обновить data/pages.js из data32/ и ?v= в ОБОИХ
    # каталогах без сборки (проверки tools/check_ui*.js ждут синхронизацию).
    project_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    build_pages_bundle(project_dir)
    sync_ui_version(os.path.join(project_dir, "data"))
    sync_ui_version(os.path.join(project_dir, "data32"))
