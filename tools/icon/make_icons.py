#!/usr/bin/env python3
"""The app icon's files, from emusyne-gui/res/icon/emusyne.svg (on a Mac: it uses the system's SVG support and
iconutil). Run it after changing the SVG; its outputs are committed, so a build needs none of these tools.

  emusyne.icns       the macOS app's, on Apple's grid (the tile 824 of 1024 across, centered)
  emusyne.ico        the Windows executable's, 16 to 256
  window.png         the window's at run time (Linux), 256
  window-macos.png   the Dock's for a bare executable (no app bundle), on Apple's grid, 512
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
icon_dir = os.path.join(repo, "emusyne-gui", "res", "icon")
rasterize = os.path.join(repo, "tools", "icon", "rasterize.swift")

master = open(os.path.join(icon_dir, "emusyne.svg")).read()
body = re.search(r"<svg[^>]*>(.*)</svg>", master, re.S).group(1)
apple = ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024">'
         f'<g transform="translate(100,100) scale(8.24)">{body}</g></svg>')

with tempfile.TemporaryDirectory() as tmp:
    apple_svg = os.path.join(tmp, "apple.svg")
    open(apple_svg, "w").write(apple)
    jobs = []
    iconset = os.path.join(tmp, "emusyne.iconset")
    os.mkdir(iconset)
    for points in (16, 32, 128, 256, 512):
        for scale in (1, 2):
            name = f"icon_{points}x{points}{'@2x' if scale == 2 else ''}.png"
            jobs += [apple_svg, os.path.join(iconset, name), str(points * scale)]
    ico_sizes = (16, 24, 32, 48, 64, 128, 256)
    for size in ico_sizes:
        jobs += [os.path.join(icon_dir, "emusyne.svg"), os.path.join(tmp, f"ico_{size}.png"), str(size)]
    jobs += [os.path.join(icon_dir, "emusyne.svg"), os.path.join(icon_dir, "window.png"), "256"]
    jobs += [apple_svg, os.path.join(icon_dir, "window-macos.png"), "512"]
    subprocess.run(["swift", rasterize, *jobs], check=True)
    subprocess.run(["iconutil", "-c", "icns", iconset, "-o", os.path.join(icon_dir, "emusyne.icns")], check=True)

    # An .ico of PNG images (Windows Vista and later read them at every size).
    images = [open(os.path.join(tmp, f"ico_{size}.png"), "rb").read() for size in ico_sizes]
    out = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    for size, data in zip(ico_sizes, images):
        out += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    open(os.path.join(icon_dir, "emusyne.ico"), "wb").write(out + b"".join(images))

for name in ("emusyne.icns", "emusyne.ico", "window.png", "window-macos.png"):
    print(f"{name}: {os.path.getsize(os.path.join(icon_dir, name))} bytes", file=sys.stderr)
