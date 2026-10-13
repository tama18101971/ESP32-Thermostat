"""
platform_guard.py — запрет платформенной связности вне src/port/.

Зачем этот скрипт. Платформенная связность в этом проекте API-уровневая:
проверок вида #ifdef ARDUINO_ARCH_ESP32 в коде нет вообще, поэтому компилятор
не помогает её найти. Через полгода после переноса один вызов ESP8266WiFi.h
в web.cpp даст зелёную сборку ESP8266, красную только на ESP32 — и это будет
выглядеть как «платформа сломалась», а не как «связность вернулась».

Поэтому правило проверяется механически: вне src/port/ не должно быть ни
условных директив по платформе, ни имён ESP8266-символов, ни фиксированных
флеш-адресов. Скрипт падает с перечислением нарушений.

Что НЕ проверяется и почему.
- Слово «ESP8266» в комментарии: комментарии не влияют на сборку, а
  запрещать их было бы запретом объяснять правку. Проверяются только имена,
  стоящие в коде.
- platformio.ini и partitions.csv: они по определению называют платформы.

Запуск (автоматически, как extra_scripts = pre:):
    pio run -e esp8266
    pio run -e esp32
"""

import os
import re

Import("env")  # noqa: F821  (переменная добавляется SCons)  # pyright: ignore[reportUndefinedVariable]

# Имена, которые есть только в ядре ESP8266. Появление любого из них вне
# src/port/ означает, что платформа снова попала в прикладной код.
ESP8266_SYMBOLS = [
    "ESP8266WiFi",
    "ESP8266WebServer",
    "ESP8266mDNS",
    "Updater.h",
    "flash_hal.h",
    "sntp_get_current_timestamp",
    "ENC_TYPE_NONE",
    "setClockStretchLimit",
    "FS_end",
    "FS_start",
    "EEPROM_start",
]

# Условные директивы, означающие выбор платформы.
PLATFORM_IF_RE = re.compile(
    r"^\s*#\s*(if|ifdef|ifndef|elif)\b.*"
    r"(ESP8266|ESP32|ARDUINO_ARCH|ESP_PLATFORM|TH_PLATFORM)",
    re.IGNORECASE,
)

# Фиксированные адреса флеша ESP8266. На ESP32 таких адресов нет, и появление
# такого литерала в прикладном коде означает возврат к адресной модели ESP8266.
FLASH_ADDR_RE = re.compile(r"0x40[0-9A-Fa-f]{5}")


def _project_root():
    """Каталог проекта обычной строкой.

    Здесь НЕЛЬЗЯ брать env.subst("$PROJECT_DIR"): он возвращает SCons-узел
    (Dir), и передача такого узла в os.walk() портит кэш файловой системы
    SCons — после этого даже несвязанный вызов env.GetExtraScripts("post")
    падает с «Tried to lookup Dir '.' as a File». Поэтому берётся либо
    значение из переменных окружения PlatformIO, либо текущий каталог, в
    котором SCons запускается, — и всё это обычные строки.
    """
    root = os.environ.get("PROJECT_DIR")
    if root and os.path.isdir(root):
        return root
    cwd = os.getcwd()
    if os.path.isfile(os.path.join(cwd, "platformio.ini")):
        return cwd
    return None


def _is_nested_project(path):
    """Каталог — самостоятельный репозиторий/вложенный worktree или чужой проект.

    Внутри корня могут лежать git-worktree (merge-main и т.п.) с полной
    копией исходников. Это не код этого проекта: PlatformIO его не
    компилирует, и проверять его бессмысленно — их src/port/ не совпадёт с
    exempt-префиксом, и guard упадёт на чужом дереве.
    """
    return (os.path.exists(os.path.join(path, ".git"))
            or os.path.isfile(os.path.join(path, "platformio.ini")))


def _collect_sources(root):
    """Все .cpp/.h/.hpp проекта, кроме .pio и сторонних библиотек.

    Обход ограничен каталогами верхнего уровня, а не всем деревом: так
    проверка не зависит от того, что случилось в .pio, и отрабатывает быстро.
    """
    skip_dirs = {".pio", ".git", ".vscode", ".claude", ".kilo", "node_modules"}
    out = []
    for entry in sorted(os.listdir(root)):
        full = os.path.join(root, entry)
        if not os.path.isdir(full) or entry in skip_dirs:
            continue
        if _is_nested_project(full):
            continue
        for dirpath, dirnames, filenames in os.walk(full):
            dirnames[:] = [d for d in dirnames
                           if d not in skip_dirs
                           and not _is_nested_project(os.path.join(dirpath, d))]
            for name in filenames:
                if name.endswith((".cpp", ".h", ".hpp", ".c")):
                    out.append(os.path.join(dirpath, name))
    return out


def _strip_comments_and_strings(text):
    """Убрать комментарии и строковые литералы.

    Без этого проверка ловила бы слова в объяснениях, а проверять надо код.
    Литерал '\"\"' и escape \\ обработаны, чтобы слеши в путях не путали
    закрывающую кавычку.
    """
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
    text = re.sub(r"'(?:\\.|[^'\\])*'", "''", text)
    return text


def _is_exempt(rel):
    """Каталоги, в которых платформенная связность допустима.

    src/port/  — единственное законное место платформенного кода;
    test/      — заглушки Arduino и эталонные исходники библиотек, которые
                 по определению принадлежат чужой платформе.
    include/   — там лежит config.h с макросами и #ifndef-фолбэками; это
                 объявления параметров, а не обращения к платформенным API.
    """
    rel = rel.replace("\\", "/")
    return (rel.startswith("src/port/")
            or rel.startswith("test/")
            or rel.startswith("include/"))


def main():
    root = _project_root()
    if root is None:
        print("platform_guard: cannot locate project root, check skipped")
        return

    violations = []

    for path in _collect_sources(root):
        rel = os.path.relpath(path, root)
        if _is_exempt(rel):
            continue
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                raw = f.read()
        except OSError:
            continue

        code = _strip_comments_and_strings(raw)
        # Модуль уровня файла: сколько бы раз символ ни встретился, в отчёте
        # нужна одна строка на файл, иначе список из 120 пунктов перестаёт
        # читаться и его перестают читать.
        file_findings = []

        for lineno, line in enumerate(code.splitlines(), 1):
            if PLATFORM_IF_RE.match(line):
                file_findings.append((lineno, "platform conditional directive",
                                      line.strip()))

            for sym in ESP8266_SYMBOLS:
                # Граница слова: ESP8266WiFi не должно срабатывать на ESP8266WiFiX.
                if re.search(r"\b%s\b" % re.escape(sym), line):
                    file_findings.append(
                        (lineno, "ESP8266-only symbol outside src/port/", sym))
                    break

            if FLASH_ADDR_RE.search(line):
                file_findings.append(
                    (lineno, "fixed ESP8266 flash address in application code",
                     line.strip()))

        if file_findings:
            first = file_findings[0]
            more = ""
            if len(file_findings) > 1:
                more = "  (+%d more in this file)" % (len(file_findings) - 1)
            violations.append("%s:%d  %s: %s%s"
                              % (rel, first[0], first[1], first[2], more))

    unique = sorted(set(violations))

    if unique:
        print("")
        print("platform_guard: FOUND %d VIOLATION(S)." % len(unique))
        print("Platform-specific code must live in src/port/ only.")
        print("See .kilo/plans/ (Step 9) for the rationale.")
        for v in unique[:40]:
            print("  " + v)
        if len(unique) > 40:
            print("  ... and %d more" % (len(unique) - 40))
        # Сборка падает: нарушение не должно молча доезжать до стенда.
        env.Exit(1)  # pyright: ignore[reportUndefinedVariable]

    print("platform_guard: OK (no platform coupling outside src/port/)")


main()
