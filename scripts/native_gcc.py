"""
native_gcc.py — готовит компилятор MinGW для нативных тестов.

Зачем окружению `native` нужен этот скрипт
------------------------------------------
1) На Windows компиляторов `gcc`/`g++` обычно нет в PATH, и `pio test -e native`
   падает с "'g++' is not recognized". PlatformIO уже положил MinGW
   (toolchain-gccmingw32) в ~/.platformio/packages — достаточно его подключить.

2) ГЛАВНОЕ. Если MinGW установлен под не-ASCII путём (типично: имя пользователя
   Windows на русском, плюс пробел), сборка падает на ЛИНКОВКЕ:

       ld.exe: cannot find C:/Users/<не-ASCII байты пути>: No such file or directory

   GCC экранирует каждый не-ASCII байт как последовательность вида "\\x" + hex
   (двухсимвольный литерал обратного слэша в этом комментарии — чтобы Python
   не съел его как escape).

   Причина в том, что префикс установки GCC зашит в его spec-файл при сборке
   самого компилятора. Ни PATH, ни `-B`, ни `--sysroot`, ни junction
   (mklink /J) этого не исправляют: драйвер подставляет собственные абсолютные
   пути к ld.exe, start-файлам и default-manifest.o, а линковщик получает
   экранированную строку, которую не может разобрать.

   Единственное надёжное средство — РЕАЛЬНАЯ КОПИЯ тулчейна в чисто ASCII-путь.
   Префикс копии тоже ASCII, поэтому spec-пути становятся валидными.

Скрипт ничего не ломает, если тулчейн уже в чисто ASCII-пути: тогда копия не
делается и используется исходный каталог.

Запуск:  pio test -e native
"""

import os
import shutil

Import("env")  # noqa: F821  (переменная добавляется SCons)

# Куда копировать. Обязан быть коротким, чисто ASCII и вне %USERPROFILE%,
# иначе копия снова окажется под кириллическим путём.
ASCII_TOOLCHAIN_DIR = os.path.join("C:\\", "pio-native-toolchain")

# Маркер копии: без него нельзя отличить «уже скопировано» от «каталог пуст».
_STAMP = "toolchain-stamp.txt"


def _is_ascii_path(path):
    try:
        path.encode("ascii")
        return True
    except UnicodeEncodeError:
        return False


def _find_mingw():
    """Каталог с g++/gcc: сначала PATH, затем toolchain PlatformIO."""
    gxx = shutil.which("g++")
    if gxx:
        bin_dir = os.path.dirname(os.path.abspath(gxx))
        if os.path.isfile(os.path.join(bin_dir, "g++.exe")):
            return bin_dir
    try:
        gxx = shutil.which("gcc")
    except Exception:
        gxx = None
    if gxx:
        bin_dir = os.path.dirname(os.path.abspath(gxx))
        if os.path.isfile(os.path.join(bin_dir, "g++.exe")):
            return bin_dir

    candidates = []
    try:
        core = env.GetProjectOption("platformio", "core_dir")
        if core:
            candidates.append(core)
    # aislop-ignore-next-line ai-slop/swallowed-exception -- в этой сборке SCons опция core_dir может отсутствовать; ниже фолбэк на ~/.platformio
    except Exception:
        # Нет опции core_dir — candidates дополнит путь по умолчанию ниже.
        pass
    candidates.append(os.path.join(os.path.expanduser("~"), ".platformio"))

    for base in candidates:
        path = os.path.join(base, "packages", "toolchain-gccmingw32", "bin")
        if os.path.isfile(os.path.join(path, "g++.exe")):
            return path
    return None


def _root_of(bin_dir):
    """.../mingw64 из .../mingw64/bin."""
    return os.path.dirname(os.path.normpath(bin_dir))


def _fingerprint(root):
    """Отпечаток исходного тулчейна: чтобы перекопировать при обновлении."""
    out = []
    for sub in ("bin/g++.exe", "bin/gcc.exe", "bin/ld.exe"):
        p = os.path.join(root, *sub.split("/"))
        try:
            st = os.stat(p)
            out.append("%s:%d" % (sub, st.st_size))
        except OSError:
            out.append("%s:-" % sub)
    return "|".join(out)


def _copy_to_ascii(root):
    """Скопировать префикс MinGW в ASCII_TOOLCHAIN_DIR. Вернуть bin/ или None."""
    src_bin = os.path.join(root, "bin")
    if not os.path.isfile(os.path.join(src_bin, "g++.exe")):
        return None

    want = _fingerprint(root)
    stamp = os.path.join(ASCII_TOOLCHAIN_DIR, _STAMP)
    dst_bin = os.path.join(ASCII_TOOLCHAIN_DIR, "bin")

    # Уже скопировано и исходник не менялся — просто используем копию.
    if os.path.isfile(os.path.join(dst_bin, "g++.exe")) and os.path.isfile(stamp):
        try:
            with open(stamp, "r") as f:
                if f.read().strip() == want:
                    return dst_bin
        # aislop-ignore-next-line ai-slop/swallowed-exception -- stamp отсутствует или не читается: ниже тулчейн перекопируется
        except OSError:
            # Маркер не прочитался — перекопируем тулчейн ниже, а не падаем.
            pass

    try:
        if os.path.isdir(ASCII_TOOLCHAIN_DIR):
            shutil.rmtree(ASCII_TOOLCHAIN_DIR, ignore_errors=True)
        os.makedirs(ASCII_TOOLCHAIN_DIR, exist_ok=True)
        shutil.copytree(root, ASCII_TOOLCHAIN_DIR, symlinks=True, dirs_exist_ok=True)
        with open(stamp, "w") as f:
            f.write(want)
    except (OSError, shutil.Error) as e:
        print("native_gcc: cannot copy toolchain to %s (%s)" % (ASCII_TOOLCHAIN_DIR, e))
        return None

    if os.path.isfile(os.path.join(dst_bin, "g++.exe")):
        print("native_gcc: copied MinGW -> %s" % ASCII_TOOLCHAIN_DIR)
        return dst_bin
    return None


def _resolve_toolchain():
    """Вернуть (bin_dir, needs_ascii_copy).

    Порядок именно такой: сначала используем как есть, если путь чисто
    ASCII (ничего не копируем); иначе копируем префикс в ASCII-путь. Обратный
    порядок здесь означал бы «если путь НЕ ASCII — сдаться», то есть ровно
    тот случай, ради которого всё и написано, проходил бы мимо копии.
    """
    bin_dir = _find_mingw()
    if not bin_dir:
        return None, False
    if _is_ascii_path(bin_dir):
        return bin_dir, False

    root = _root_of(bin_dir)
    copied = _copy_to_ascii(root)
    if copied:
        return copied, True

    # Копирование не удалось (нет прав, занят файл, ...). Возвращаем исходный
    # каталог: main() напечатает предупреждение, и сборка упадёт с понятным
    # сообщением линковщика, а не молча соберёт неправильный бинарник.
    return bin_dir, False


def main():
    mingw, _ = _resolve_toolchain()
    if not mingw:
        print("native_gcc: MinGW not found, relying on system gcc/g++ in PATH")
        return

    if not _is_ascii_path(mingw):
        print("native_gcc: WARNING - toolchain path is not ASCII: %s" % mingw)
        print("native_gcc:          linking will fail on non-ASCII usernames")
    else:
        print("native_gcc: using MinGW from %s" % mingw)

    # ВАЖНО, почему именно PATH, а не env.Replace(CXX=...):
    # платформа `native` в PlatformIO берёт компилятор как строку "g++"/"gcc"
    # и подставляет её в команду сам. env["CXX"]=... в pre-хуке она либо
    # игнорирует, либо перезаписывает позже, и в итоговое описание сборки
    # попадает голое "g++". Порядок PATH — единственный рычаг, который до
    # этой строки доходит гарантированно.
    env.PrependENVPath("PATH", mingw)

    # Подстраховка для случая, когда команда всё же окажется абсолютной.
    exe = ".exe" if os.name == "nt" else ""
    gxx = os.path.join(mingw, "g++" + exe)
    cc = os.path.join(mingw, "gcc" + exe)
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
