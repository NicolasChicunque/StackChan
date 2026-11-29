#!/usr/bin/env python3
"""
Pack ESP-SR MultiNet7 English (mn7_en) model into a standalone srmodels_mn7_en.bin
that AppVoice can load from /sd/models/srmodels_mn7_en.bin into PSRAM for custom
user-defined wake words (e.g. "Hola Naruto" via /sd/config/voice.txt).

Usage:
    python firmware/scripts/pack_mn7_en.py [output_path]
Default output:
    firmware/build/srmodels_mn7_en.bin
"""

import os
import struct
import sys


def struct_pack_string(text: str, max_len: int) -> bytes:
    raw = text.encode("ascii")
    if len(raw) > max_len:
        raise ValueError(f"Name '{text}' exceeds {max_len} bytes")
    return raw + b"\x00" * (max_len - len(raw))


def pack_single_model(model_dir: str, model_name: str, out_file: str) -> None:
    files = sorted(
        f for f in os.listdir(model_dir)
        if os.path.isfile(os.path.join(model_dir, f))
    )
    if not files:
        raise RuntimeError(f"No model files found in {model_dir}")

    file_blobs = []
    for fname in files:
        with open(os.path.join(model_dir, fname), "rb") as fp:
            file_blobs.append((fname, fp.read()))

    # Format expected by esp-sr srmodel_load():
    #   int32 model_num (1)
    #   char[32] model_name
    #   int32 file_number
    #   for each file:
    #       char[32] file_name
    #       int32 file_start (offset from start of blob)
    #       int32 file_len
    #   followed by concatenated raw file bytes
    header_size = 4 + 32 + 4 + len(file_blobs) * (32 + 4 + 4)
    out = bytearray()
    out += struct.pack("<I", 1)
    out += struct_pack_string(model_name, 32)
    out += struct.pack("<I", len(file_blobs))

    offset = header_size
    for fname, blob in file_blobs:
        out += struct_pack_string(fname, 32)
        out += struct.pack("<I", offset)
        out += struct.pack("<I", len(blob))
        offset += len(blob)

    for _, blob in file_blobs:
        out += blob

    os.makedirs(os.path.dirname(os.path.abspath(out_file)), exist_ok=True)
    with open(out_file, "wb") as fp:
        fp.write(out)

    print(f"Packed {model_name} ({len(file_blobs)} files, {len(out) / 1024:.1f} KB) -> {out_file}")


def main() -> int:
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    model_dir = os.path.join(
        repo_root,
        "firmware",
        "managed_components",
        "espressif__esp-sr",
        "model",
        "multinet_model",
        "mn7_en",
    )
    if not os.path.isdir(model_dir):
        print(f"ERROR: mn7_en model directory not found at {model_dir}", file=sys.stderr)
        print("Run `idf.py reconfigure` in firmware/ first so managed_components is populated.", file=sys.stderr)
        return 1

    out_file = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.join(repo_root, "firmware", "build", "srmodels_mn7_en.bin")
    )
    pack_single_model(model_dir, "mn7_en", out_file)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
