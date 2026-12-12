#!/usr/bin/python3 -I
"""Checks the recording made by tests/t_sound.sh.

    python3 -I tests/t_sound.py REC.raw START MARKS

REC.raw is s16le mono 24 kHz from the null sink's monitor. The tones are
found by their energy, in order, and compared with what the script did:
mute (down) loud, unmute (up) loud, Test button unmute, nothing while the
sound is off, mute and unmute quiet at volume 25, push to talk blip up and
blip down, nothing once ptt_sound is off.
"""
import array
import sys

RATE = 24000
raw = array.array("h")
with open(sys.argv[1], "rb") as f:
    raw.frombytes(f.read())
if sys.byteorder != "little":
    raw.byteswap()

fails = 0


def ok(cond, what):
    global fails
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        fails += 1


# bursts: runs of samples above the floor, gaps under 40 ms merged
floor, gap = 25, RATE * 40 // 1000
bursts, start, last = [], None, None
for i, x in enumerate(raw):
    if abs(x) > floor:
        if start is None:
            start = i
        elif i - last > gap:
            bursts.append((start, last))
            start = i
        last = i
if start is not None:
    bursts.append((start, last))


def freq(a, b):
    """Zero crossings per second / 2 between samples a and b."""
    n = 0
    for i in range(a + 1, b):
        if (raw[i - 1] < 0) != (raw[i] < 0):
            n += 1
    return n / 2 / ((b - a) / RATE)


info = []
for a, b in bursts:
    ms = (b - a) * 1000 / RATE
    peak = max(abs(raw[i]) for i in range(a, b + 1))
    head = freq(a, a + RATE * 45 // 1000)
    tail = freq(b - RATE * 50 // 1000, b) if ms > 120 else head
    info.append((ms, peak, head, tail))
    print("     burst at %.2f s: %3.0f ms, peak %5d, %4.0f Hz -> %4.0f Hz" % (a / RATE, ms, peak, head, tail))

ok(len(info) == 7, "7 tones played, the 2 switched off stayed silent (%d heard)" % len(info))
if len(info) == 7:
    down, up, test, qdown, qup, pon, poff = info
    ok(down[2] > down[3] * 1.3 and down[0] > 120, "mute: two notes going down")
    ok(up[3] > up[2] * 1.3 and up[0] > 120, "unmute: two notes going up")
    ok(test[3] > test[2] * 1.3, "Test button file played the unmute tone")
    ok(qdown[2] > qdown[3] * 1.3 and qup[3] > qup[2] * 1.3, "quiet ones keep their shape")
    ratio = qdown[1] / down[1]
    ok(0.02 < ratio < 0.12, "volume 25 is much quieter than 70 (peak ratio %.3f, cubic 0.046)" % ratio)
    ok(pon[0] < 100 and poff[0] < 100, "push to talk blips are short")
    ok(pon[2] > poff[2] * 1.2, "push to talk: open blip higher than close blip")
    ok(down[1] < 32000, "no clipping (peak %d)" % down[1])
sys.exit(1 if fails else 0)
