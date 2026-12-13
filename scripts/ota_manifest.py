"""Write metadata alongside the ESP32 images consumed by /recovery."""

import hashlib
import json
import struct
from pathlib import Path

Import("env")  # noqa: F821 — PlatformIO


def write_manifest(image, board, kind):
    content = image.read_bytes()
    manifest = {
        "format": 1,
        "type": kind,
        "profile": board,
        "layout": 1,
        "size": len(content),
        "sha256": hashlib.sha256(content).hexdigest(),
    }
    if kind == "firmware":
        magic, profile, layout, api_min, api_max, reserved = struct.unpack_from("<8s24sHHHH", content, 288)
        if (magic != b"THOTA01\x00" or profile.split(b"\x00", 1)[0].decode("ascii") != board
                or layout != manifest["layout"] or reserved or not 1 <= api_min <= api_max):
            raise ValueError(f"Invalid OTA firmware descriptor in {image}")
        manifest.update(apiMin=api_min, apiMax=api_max)
    output = image.with_suffix(".json")
    payload = json.dumps(manifest, indent=2) + "\n"
    if not output.is_file() or output.read_text(encoding="utf-8") != payload:
        output.write_text(payload, encoding="utf-8", newline="\n")
    print(f"OTA manifest: {output}")


def firmware_manifest(target, source, env):
    build = Path(env.subst("$BUILD_DIR"))
    write_manifest(build / env.subst("${PROGNAME}.bin"), env.subst("$BOARD"), "firmware")


def filesystem_manifest(target, source, env):
    build = Path(env.subst("$BUILD_DIR"))
    write_manifest(build / "littlefs.bin", env.subst("$BOARD"), "filesystem")


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", firmware_manifest)
env.AddPostAction("buildfs", filesystem_manifest)
