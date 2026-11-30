#!/usr/bin/env python3
"""
Convert a folder of PNG/JPG/BMP portrait images into native 320x240 RGB565 LVGL v9
`.bin` sprites ready for `/sd/avatars_full/` on StackChan (Full Face mode).

Usage:
    python firmware/scripts/convert_avatars_full.py <input_dir> <output_dir>

Accepted input filenames (case-insensitive, .png/.jpg/.jpeg/.bmp):
    calm, happy, thinking, sleepy, shy, smug, pouty
    (with or without `avatar_` prefix, e.g. `happy.png` or `avatar_happy.png`)

Works with Pillow if installed, or automatically falls back to Windows built-in
.NET System.Drawing (zero pip dependencies on Windows).
"""
from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TARGET_W = 320
TARGET_H = 240
LV_IMAGE_HEADER_MAGIC = 0x19
LV_COLOR_FORMAT_RGB565 = 0x12

VALID_NAMES = ("calm", "happy", "thinking", "sleepy", "shy", "smug", "pouty")


def normalize_output_name(stem: str) -> str | None:
    low = stem.lower().strip()
    if low.startswith("avatar_"):
        low = low[len("avatar_") :]
    if low in VALID_NAMES:
        return f"avatar_{low}.bin"
    return None


def rgb_bytes_to_lvgl_rgb565_bin(rgb24: bytes, w: int, h: int, out_path: Path) -> None:
    stride = w * 2
    header = struct.pack("<BBHHHHH", LV_IMAGE_HEADER_MAGIC, LV_COLOR_FORMAT_RGB565, 0, w, h, stride, 0)
    out = bytearray(len(header) + w * h * 2)
    out[: len(header)] = header

    pos = len(header)
    for i in range(0, w * h * 3, 3):
        r = rgb24[i]
        g = rgb24[i + 1]
        b = rgb24[i + 2]
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        out[pos] = v & 0xFF
        out[pos + 1] = (v >> 8) & 0xFF
        pos += 2

    out_path.write_bytes(out)


def load_cover_rgb24_pillow(src: Path) -> bytes:
    from PIL import Image, ImageOps  # type: ignore

    with Image.open(src) as im:
        im = im.convert("RGB")
        fitted = ImageOps.fit(im, (TARGET_W, TARGET_H), method=Image.Resampling.LANCZOS, centering=(0.5, 0.45))
        return fitted.tobytes()


def load_cover_rgb24_windows_dotnet(src: Path) -> bytes:
    with tempfile.NamedTemporaryFile(suffix=".rgb", delete=False) as tf:
        tmp_path = Path(tf.name)

    ps = rf"""
Add-Type -AssemblyName System.Drawing
$src = [System.Drawing.Image]::FromFile('{str(src).replace("'", "''")}')
$tw = {TARGET_W}; $th = {TARGET_H}
$scale = [Math]::Max($tw / $src.Width, $th / $src.Height)
$cw = [int][Math]::Round($tw / $scale)
$ch = [int][Math]::Round($th / $scale)
$cx = [int][Math]::Max(0, ($src.Width - $cw) / 2)
$cy = [int][Math]::Max(0, ($src.Height - $ch) * 0.45)
$bmp = New-Object System.Drawing.Bitmap($tw, $th, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
$g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
$g.DrawImage($src, (New-Object System.Drawing.Rectangle(0, 0, $tw, $th)), (New-Object System.Drawing.Rectangle($cx, $cy, $cw, $ch)), [System.Drawing.GraphicsUnit]::Pixel)
$g.Dispose(); $src.Dispose()
$rect = New-Object System.Drawing.Rectangle(0, 0, $tw, $th)
$bd = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
$buf = New-Object byte[] ($tw * $th * 3)
$rowBytes = New-Object byte[] ($tw * 3)
for ($y = 0; $y -lt $th; $y++) {{
    $ptr = [IntPtr]::Add($bd.Scan0, $y * $bd.Stride)
    [System.Runtime.InteropServices.Marshal]::Copy($ptr, $rowBytes, 0, $tw * 3)
    $dstOff = $y * $tw * 3
    for ($x = 0; $x -lt $tw * 3; $x += 3) {{
        $buf[$dstOff + $x]     = $rowBytes[$x + 2]
        $buf[$dstOff + $x + 1] = $rowBytes[$x + 1]
        $buf[$dstOff + $x + 2] = $rowBytes[$x]
    }}
}}
$bmp.UnlockBits($bd); $bmp.Dispose()
[System.IO.File]::WriteAllBytes('{str(tmp_path).replace("'", "''")}', $buf)
"""
    try:
        res = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(res.stderr.strip() or res.stdout.strip())
        return tmp_path.read_bytes()
    finally:
        if tmp_path.exists():
            tmp_path.unlink(missing_ok=True)


def convert_image(src: Path, dst: Path) -> None:
    try:
        rgb24 = load_cover_rgb24_pillow(src)
    except ImportError:
        if os.name != "nt":
            raise SystemExit("Pillow is required on non-Windows platforms: pip install pillow")
        rgb24 = load_cover_rgb24_windows_dotnet(src)

    rgb_bytes_to_lvgl_rgb565_bin(rgb24, TARGET_W, TARGET_H, dst)


def main() -> int:
    if len(sys.argv) < 3:
        print("Usage: python convert_avatars_full.py <input_dir> <output_dir>")
        return 2

    in_dir = Path(sys.argv[1])
    out_dir = Path(sys.argv[2])
    if not in_dir.is_dir():
        print(f"Input directory not found: {in_dir}")
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    exts = {".png", ".jpg", ".jpeg", ".bmp"}
    converted = 0

    for entry in sorted(in_dir.iterdir()):
        if not entry.is_file() or entry.suffix.lower() not in exts:
            continue
        out_name = normalize_output_name(entry.stem)
        if not out_name:
            continue
        dst = out_dir / out_name
        convert_image(entry, dst)
        print(f"OK  {entry.name} -> {dst} ({dst.stat().st_size} bytes)")
        converted += 1

    if converted == 0:
        print(f"No matching images found in {in_dir}. Expected names: {', '.join(VALID_NAMES)}")
        return 1

    print(f"\nDone! Copy '{out_dir}' to '/sd/avatars_full/' on your MicroSD card and select 'Full Face' in SETUP -> Avatar Style.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
