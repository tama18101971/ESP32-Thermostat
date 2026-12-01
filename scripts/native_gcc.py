"""Select the GCC pair for the PlatformIO native environment."""

import atexit
import os
from pathlib import Path
import shutil
import tempfile

Import("env")  # Provided by SCons.


def resolve(variable, name):
    override = os.environ.get(variable)
    if override is None:
        compiler = shutil.which(name)
    else:
        compiler = shutil.which(override) if Path(override).is_file() else None
    if not compiler:
        if override is not None:
            raise SystemExit(f"{variable} must name a GCC executable: {override!r}")
        raise SystemExit(f"{name} not found; set {variable} or add GCC to PATH")
    return Path(compiler).resolve()


cc = resolve("HOST_CC", "gcc")
cxx = resolve("HOST_CXX", "g++")
if cc.parent != cxx.parent:
    raise SystemExit("native_gcc: gcc and g++ must come from the same toolchain bin directory")

mingw = cc.parent
if os.name == "nt" and not str(mingw).isascii():
    # MinGW's linker can fail to read startup files from a non-ASCII prefix.
    # Use a temporary ASCII copy without replacing any installed toolchain.
    roots = [Path(tempfile.gettempdir()), Path(env.subst("$PROJECT_BUILD_DIR"))]
    root = next((path for path in roots if str(path).isascii()), None)
    if root is None:
        raise SystemExit("native_gcc: set TEMP to a writable ASCII path for the MinGW copy")
    root.mkdir(parents=True, exist_ok=True)
    scratch = tempfile.TemporaryDirectory(prefix="pio-native-", dir=root)
    # SCons executes compilation after this script returns.
    atexit.register(scratch.cleanup)
    copied = Path(scratch.name) / "toolchain"
    shutil.copytree(mingw.parent, copied, symlinks=True)
    mingw = copied / "bin"

cc, cxx = mingw / cc.name, mingw / cxx.name
print(f"native_gcc: CC={cc}, CXX={cxx}")
env.PrependENVPath("PATH", str(mingw))
build_program = env.BuildProgram


def build_with_host_gcc(build_env):
    # Native resets CC/CXX before calling BuildProgram. Set them here, before
    # PlatformIO clones the environment for individual compilation units.
    build_env.Replace(CC=str(cc), CXX=str(cxx))
    if os.name == "nt":
        build_env.AppendUnique(LINKFLAGS=["-static"])
    return build_program()


env.AddMethod(build_with_host_gcc, "BuildProgram")
