#!/usr/bin/python3 -I
"""Compares the C icon painter (src/draw.h) with the 1.x QPainter one.

    python3 -I tests/t_render.py RENDER_DUMP [sheet.png]

RENDER_DUMP is tests/render_dump.c built against src/draw.h. Every style is
drawn at a few levels and with every animation, both ways, at 44 px; the
average difference per pixel channel has to stay small. A contact sheet with
QPainter on the left and C on the right is written when a path is given.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtGui import QColor, QGuiApplication, QImage, QPainter  # noqa: E402

from micwatch import icons  # noqa: E402

app = QGuiApplication(sys.argv[:1])
DUMP = sys.argv[1]
SHEET = sys.argv[2] if len(sys.argv) > 2 else ""
PX = 44


def qt_pixels(style, color, level, anim, phase, size, muted, alpha=None):
    st = icons.anim_state(anim, phase, level) if anim != "none" else icons.AnimState()
    if alpha is not None:
        st = icons.AnimState(alpha=alpha)
    pm = icons.render_pixmap(style, QColor(color), level=level, state=st, size=size, muted=muted, px=PX)
    return pm.toImage().convertToFormat(QImage.Format_ARGB32_Premultiplied)


def c_pixels(style, color, level, anim, phase, size, muted, alpha=None):
    a = anim if alpha is None else "a%g" % alpha
    out = subprocess.run([DUMP, style, color, str(level), a, str(phase), str(size), str(int(muted))],
                         capture_output=True, check=True).stdout
    img = QImage(PX, PX, QImage.Format_ARGB32)
    for i in range(PX * PX):
        A, R, G, B = out[4 * i: 4 * i + 4]
        img.setPixel(i % PX, i // PX, (A << 24) | (R << 16) | (G << 8) | B)
    return img.convertToFormat(QImage.Format_ARGB32_Premultiplied)


def diff(a, b):
    total = worst = 0
    for y in range(PX):
        for x in range(PX):
            p, q = a.pixel(x, y), b.pixel(x, y)
            for sh in (0, 8, 16, 24):
                d = abs(((p >> sh) & 255) - ((q >> sh) & 255))
                total += d
                worst = max(worst, d)
    return total / (PX * PX * 4), worst


cases = []
for style, _ in icons.ICON_STYLES:
    for level in (0.0, 0.08, 0.3):
        cases.append((style, "#3fb950", level, "none", 0.0, 1.0, False, None))
    cases.append((style, "#e5534b", 0.1, "none", 0.0, 1.0, True, None))
    cases.append((style, "#e3b341", 0.0, "none", 0.0, 0.8, False, 0.85))
for anim, _ in icons.ANIMATIONS:
    if anim == "none":
        continue
    for phase in (0.13, 0.62):
        cases.append(("mic_filled", "#3fb950", 0.05, anim, phase, 1.0, False, None))
cases.append(("mic_filled", "#6e7681", 0.05, "crazy_rainbow", 0.4, 1.0, False, None))

fails = 0
rows = []
for case in cases:
    qa, ca = qt_pixels(*case), c_pixels(*case)
    mean, worst = diff(qa, ca)
    # glitch tearing cuts bands at whole pixels: a band edge one pixel off
    # moves a whole row, so those get a looser bound
    limit = 6.0 if case[3] in ("glitch", "hard_glitch", "vhs") else 3.0
    ok = mean <= limit
    fails += not ok
    print(("ok   " if ok else "FAIL ") + "%-12s %-8s lvl %.2f %-14s ph %.2f  mean %.2f max %d" % (
        case[0], case[1], case[2], case[3] if case[7] is None else "alpha %.2f" % case[7], case[4], mean, worst))
    rows.append((qa, ca))

if SHEET:
    cols = 8
    lines = (len(rows) + cols - 1) // cols
    sheet = QImage(cols * (2 * PX + 12), lines * (PX + 6), QImage.Format_ARGB32_Premultiplied)
    sheet.fill(QColor("#2b2d31"))
    p = QPainter(sheet)
    for i, (qa, ca) in enumerate(rows):
        x, y = (i % cols) * (2 * PX + 12), (i // cols) * (PX + 6)
        p.drawImage(x, y, qa)
        p.drawImage(x + PX + 2, y, ca)
    p.end()
    sheet.save(SHEET)
print("%d of %d differ too much" % (fails, len(cases)) if fails else "all %d match" % len(cases))
sys.exit(1 if fails else 0)
