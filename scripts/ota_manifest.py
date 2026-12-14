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


def bundle(build, board, kind, names):
    meta = {"type": kind, "profile": board, "layout": 1}
    payload = bytearray()
    for name in names:
        image = (build / (name + ".bin")).read_bytes()
        meta[name] = {"size": len(image), "sha256": hashlib.sha256(image).hexdigest()}
        payload.extend(image)
    header = json.dumps(meta, separators=(",", ":")).encode("ascii")
    output = build / (kind + ".aura")
    output.write_bytes(struct.pack("<8sI", b"AURAOTA1", len(header)) + header + payload)
    print(f"OTA package: {output}")


def firmware_manifest(target, source, env):
    build = Path(env.subst("$BUILD_DIR"))
    write_manifest(build / env.subst("${PROGNAME}.bin"), env.subst("$BOARD"), "firmware")
    bundle(build, env.subst("$BOARD"), "update", [env.subst("$PROGNAME"), "thermostat-ui"])


def filesystem_manifest(target, source, env):
    build = Path(env.subst("$BUILD_DIR"))
    write_manifest(build / "littlefs.bin", env.subst("$BOARD"), "filesystem")
    bundle(build, env.subst("$BOARD"), "recovery", ["littlefs"])


env.AddPostAction("buildprog", firmware_manifest)
env.AddPostAction("buildfs", filesystem_manifest)
