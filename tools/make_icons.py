#!/usr/bin/env python3
"""Draws the screen's icons and the logo into main/icons.c, 4 bits of coverage per pixel.

Usage: python tools/make_icons.py
Needs Pillow. The logo follows docs/logo/logo-dark.svg.
"""
import math
import pathlib

from PIL import Image, ImageDraw

SCALE = 16  # supersampling


class Pen:
    """Strokes and fills in the units of a square viewbox."""

    def __init__(self, size, view):
        self.size = size
        self.k = size * SCALE / view
        self.image = Image.new("L", (size * SCALE, size * SCALE))
        self.draw = ImageDraw.Draw(self.image)

    def dot(self, x, y, r, value=255):
        k = self.k
        self.draw.ellipse(((x - r) * k, (y - r) * k, (x + r) * k, (y + r) * k), fill=value)

    def line(self, points, width, value=255):
        """Round caps and joins."""
        for (ax, ay), (bx, by) in zip(points, points[1:]):
            self.draw.line((ax * self.k, ay * self.k, bx * self.k, by * self.k), fill=value,
                           width=round(width * self.k))
        for x, y in points:
            self.dot(x, y, width / 2, value)

    def arc(self, cx, cy, r, start, end, width, value=255):
        """Degrees, clockwise from the positive x axis (y points down)."""
        steps = 64
        angles = [math.radians(start + (end - start) * i / steps) for i in range(steps + 1)]
        self.line([(cx + r * math.cos(a), cy + r * math.sin(a)) for a in angles], width, value)

    def polygon(self, points, value=255):
        self.draw.polygon([(x * self.k, y * self.k) for x, y in points], fill=value)

    def rect(self, x0, y0, x1, y1, r=0, value=255):
        k = self.k
        self.draw.rounded_rectangle((x0 * k, y0 * k, x1 * k, y1 * k), r * k, fill=value)

    def alpha(self):
        small = self.image.resize((self.size, self.size), Image.BOX)
        return [(v * 15 + 127) // 255 for v in small.getdata()]


def wifi(p):
    p.arc(12, 19, 14, 225, 315, 2.6)
    p.arc(12, 19, 8, 225, 315, 2.6)
    p.dot(12, 18.5, 2.4)


def wifi_off(p):
    wifi(p)
    p.line([(4, 3), (20, 21)], 5.5, 0)
    p.line([(4, 3), (20, 21)], 2.4)


def usb(p):
    p.line([(12, 4), (12, 19)], 2.4)
    p.polygon([(12, 0), (8.5, 6), (15.5, 6)])
    p.dot(12, 21, 3)
    p.line([(12, 16), (5.5, 12), (5.5, 9)], 2.4)
    p.dot(5.5, 8, 2.5)
    p.line([(12, 14), (18.5, 10), (18.5, 8)], 2.4)
    p.rect(16, 5, 21, 10)


def sd_card(p):
    p.polygon([(9, 2), (20, 2), (20, 22), (4, 22), (4, 7)])
    for x in (10, 13.5, 17):
        p.rect(x - 0.9, 4, x + 0.9, 9, value=0)


def chip(p):
    p.rect(5, 5, 19, 19, 2)
    p.rect(9, 9, 15, 15, 1, value=0)
    for t in (8, 12, 16):
        p.line([(t, 2), (t, 4)], 2)
        p.line([(t, 20), (t, 22)], 2)
        p.line([(2, t), (4, t)], 2)
        p.line([(20, t), (22, t)], 2)


def lock(p):
    p.arc(12, 9, 5, 180, 360, 2.8)
    p.line([(7, 9), (7, 12)], 2.8)
    p.line([(17, 9), (17, 12)], 2.8)
    p.rect(4, 11, 20, 22, 3)


def check(p):
    p.line([(4, 13), (9.5, 18.5), (20, 6.5)], 3.6)


def cross(p):
    p.line([(6, 6), (18, 18)], 3.6)
    p.line([(18, 6), (6, 18)], 3.6)


def warning(p):
    p.line([(12, 3.5), (22, 20.5), (2, 20.5), (12, 3.5)], 2.6)
    p.line([(12, 9.5), (12, 14)], 2.6)
    p.dot(12, 17.5, 1.6)


def download(p):
    p.line([(12, 3), (12, 15)], 3)
    p.line([(6.5, 10), (12, 15.5), (17.5, 10)], 3)
    p.line([(4, 21), (20, 21)], 3)


def press(p):
    p.arc(12, 12, 10, 0, 360, 2.4)
    p.dot(12, 12, 4.5)


def needle(p):
    """A needle with its eye and a thread through it."""
    p.line([(20, 4), (5, 19)], 3.2)
    p.polygon([(6.8, 19.4), (4.6, 17.2), (2, 22)])
    p.line([(17.8, 6.2), (19.2, 4.8)], 1.2, 0)
    p.arc(15.5, 12, 6, -68, 75, 1.6)


def file_page(p):
    p.line([(5, 2.5), (14, 2.5), (19.5, 8), (19.5, 21.5), (5, 21.5), (5, 2.5)], 1.8)
    p.line([(14, 3), (14, 8), (19, 8)], 1.8)


ICONS = [("wifi", 12, wifi), ("usb", 12, usb), ("sd", 12, sd_card), ("chip", 12, chip), ("lock", 12, lock),
         ("download", 12, download), ("needle", 14, needle), ("check", 20, check), ("cross", 20, cross),
         ("warning", 20, warning), ("wifi_large", 20, wifi), ("wifi_off", 20, wifi_off), ("sd_large", 20, sd_card),
         ("save", 20, download), ("press", 20, press), ("file", 32, file_page)]


def rounded_rect_path(x, y, w, h, r, step=0.05):
    """Points along an SVG <rect rx=r>, in the order dashes are measured: from (x+r, y), clockwise."""
    points = []

    def straight(ax, ay, bx, by):
        n = max(1, round(math.hypot(bx - ax, by - ay) / step))
        points.extend((ax + (bx - ax) * i / n, ay + (by - ay) * i / n) for i in range(n))

    def corner(cx, cy, start):
        n = round(r * math.pi / 2 / step)
        for i in range(n):
            a = math.radians(start + 90 * i / n)
            points.append((cx + r * math.cos(a), cy + r * math.sin(a)))

    straight(x + r, y, x + w - r, y)
    corner(x + w - r, y + r, 270)
    straight(x + w, y + r, x + w, y + h - r)
    corner(x + w - r, y + h - r, 0)
    straight(x + w - r, y + h, x + r, y + h)
    corner(x + r, y + h - r, 90)
    straight(x, y + h - r, x, y + r)
    corner(x + r, y + r, 180)
    return points


def logo(p):
    # The dashed frame: stroke-width 3, dasharray "5 4".
    travelled, previous = 0.0, None
    for x, y in rounded_rect_path(5, 5, 54, 54, 12):
        if previous:
            travelled += math.hypot(x - previous[0], y - previous[1])
        previous = (x, y)
        if travelled % 9 <= 5:
            p.dot(x, y, 1.5)
    # The monogram: stroke-width 4.
    p.line([(29, 20), (18, 20), (18, 44), (29, 44)], 4)
    p.line([(18, 32), (27, 32)], 4)
    # "M47 23.5a9.5 9.5 0 1 0 0 17": the long way round from the top end to the bottom end.
    half = 8.5
    cx = 47 - math.sqrt(9.5 ** 2 - half ** 2)
    opening = math.degrees(math.asin(half / 9.5))
    p.arc(cx, 32, 9.5, opening, 360 - opening, 4)


def emit(out, name, size, paint, view):
    pen = Pen(size, view)
    paint(pen)
    values = pen.alpha()
    values += [0] * (len(values) % 2)
    data = [values[i] << 4 | values[i + 1] for i in range(0, len(values), 2)]
    out += ["", f"static const uint8_t bits_{name}[] = {{"]
    out += ["    " + " ".join(f"0x{b:02x}," for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    out += ["};", f"const gfx_icon_t icon_{name} = {{{size}, {size}, bits_{name}}};"]
    return len(data)


def main():
    out = ["/* Generated by tools/make_icons.py. Do not edit. */", '#include "icons.h"']
    total = sum(emit(out, name, size, paint, 24) for name, size, paint in ICONS)
    total += emit(out, "logo", 44, logo, 64)
    main_dir = pathlib.Path(__file__).resolve().parent.parent / "main"
    (main_dir / "icons.c").write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
    header = ["/* Generated by tools/make_icons.py. Do not edit. */", "#pragma once", "", '#include "gfx.h"', ""]
    header += [f"extern const gfx_icon_t icon_{name};" for name in [n for n, _, _ in ICONS] + ["logo"]]
    (main_dir / "icons.h").write_text("\n".join(header) + "\n", encoding="utf-8", newline="\n")
    print(f"wrote {main_dir / 'icons.c'}, {total} bytes")


if __name__ == "__main__":
    main()
