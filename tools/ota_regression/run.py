"""Run the real UiStore against RAM-backed files on Windows. No device or PIO needed."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    here = Path(__file__).resolve().parent
    root = here.parents[1]
    env = os.environ.copy()
    for folder in (r"E:\DevTools\MinGW64\16.2.0\bin", r"C:\mingw_ascii\bin", r"C:\mingw64\bin"):
        if (Path(folder) / "g++.exe").is_file():
            env["PATH"] = folder + os.pathsep + env["PATH"]
            break
    cc = env.get("HOST_CC", env.get("CC", "gcc"))
    cxx = env.get("HOST_CXX", env.get("CXX", "g++"))
    for compiler in (cc, cxx):
        print(compiler, flush=True)
        for option in ("--version", "-dumpmachine"):
            subprocess.run([compiler, option], env=env, check=True, timeout=15)

    with tempfile.TemporaryDirectory(dir=root) as folder:
        env.update(TMPDIR=folder, TMP=folder, TEMP=folder)
        exe = Path(folder) / "store.exe"
        subprocess.run([
            cxx, "-std=gnu++17", "-Wall", "-Wextra", "-O1", "-static",
            "-Itools/ota_regression", "-Isrc", "-Itest/test_algorithm_equivalence/ref",
            "tools/ota_regression/store.cpp", "src/ota/ui_store.cpp",
            "-lbcrypt", "-o", exe,
        ], cwd=root, env=env, check=True, timeout=60)
        subprocess.run([exe], env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
