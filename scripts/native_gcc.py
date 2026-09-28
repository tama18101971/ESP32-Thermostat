"""
native_gcc.py — подключает компилятор MinGW из состава PlatformIO
                для нативных тестов эквивалентности.

Зачем: окружение `native` по умолчанию вызывает `gcc`/`g++` из PATH.
На Windows эти компиляторы обычно отсутствуют, и `pio test -e native`
падает с ошибкой "'g++' is not recognized". При этом PlatformIO уже
установил MinGW (toolchain-gccmingw32) — достаточно добавить его в PATH.

Скрипт ничего не ломает, если g++ уже есть в системе: тогда он
просто ничего не делает.

Запуск:  pio test -e native
"""

import os
import shutil

Import("env")  # noqa: F821  (переменная добавляется SCons)


def _find_mingw():
    # 1) Каталог ядра PlatformIO (учитывает platformio.ini: core_dir)
    candidates = []
    try:
        core = env.GetProjectOption("platformio", "core_dir")
        if core:
            candidates.append(core)
    except Exception:
        pass
    candidates.append(os.path.join(os.path.expanduser("~"), ".platformio"))

    for base in candidates:
        path = os.path.join(base, "packages", "toolchain-gccmingw32", "bin")
        if os.path.isfile(os.path.join(path, "g++.exe")):
            return path
    return None


def main():
    if shutil.which("g++") and shutil.which("gcc"):
        print("native_gcc: using system gcc/g++")
        return

    mingw = _find_mingw()
    if not mingw:
        print("native_gcc: MinGW not found, relying on system gcc/g++ in PATH")
        return

    print("native_gcc: using PlatformIO MinGW from %s" % mingw)
    env["ENV"]["PATH"] = mingw + os.pathsep + env["ENV"].get("PATH", "")

    gxx = os.path.join(mingw, "g++.exe" if os.name == "nt" else "g++")
    cc = os.path.join(mingw, "gcc.exe" if os.name == "nt" else "gcc")
    if os.path.isfile(gxx):
        env.Replace(CXX=gxx)
    if os.path.isfile(cc):
        env.Replace(CC=cc)

    # Статическая линковка: program.exe не должен зависеть от DLL MinGW
    # (libwinpthread-1.dll, libstdc++-6.dll, ...). Иначе тест падает с
    # 0xC0000135 (STATUS_DLL_NOT_FOUND), потому что эти DLL не обязаны
    # лежать рядом с program.exe. Флаг задаётся именно в LINKFLAGS:
    # build_flags не всегда доходят до команды линковки.
    linkflags = list(env.get("LINKFLAGS", []))
    if "-static" not in linkflags:
        linkflags.append("-static")
    env.Replace(LINKFLAGS=linkflags)


main()
