#!/usr/bin/env python3
"""Count the interruptions of tone.c's tone in the sound that QEMU wrote.

Usage: gaps.py WAV [BEGIN [END]], BEGIN and END in bytes of the file.

Each millisecond is demodulated at both waves, over 48 frames on the left and
49 on the right. A silence is a run of frames at zero on both channels; a jump
is a change of phase, whose length in frames the two phases give together,
modulo 48 * 49, taken between -1176 and 1175. A step in level is printed apart
and is no interruption.
"""
import sys
import numpy as np

RATE, L, R = 48000, 48, 49


def demod(x, period):
    """The complex level of each whole wave from every 16th frame on."""
    n = np.arange(len(x))
    z = np.concatenate(([0], np.cumsum(x * np.exp(-2j * np.pi * (n % period) / period))))
    at = np.arange(0, len(x) - period, 16)
    return at, 2 * (z[at + period] - z[at]) / period


def main():
    raw = np.fromfile(sys.argv[1], dtype="<i2", offset=44)
    begin = (int(sys.argv[2]) - 44) // 4 if len(sys.argv) > 2 else 0
    end = (int(sys.argv[3]) - 44) // 4 if len(sys.argv) > 3 else len(raw) // 2
    x = raw[:len(raw) // 2 * 2].reshape(-1, 2)[max(begin, 0):end].astype(float)
    loud = np.flatnonzero(np.abs(x).max(axis=1) > 50)
    if not len(loud):
        print("no tone")
        return
    x = x[loud[0]:loud[-1] + 1]
    print("tone: %.3f s" % (len(x) / RATE))
    # Runs of silence: both channels at zero for longer than a wave's crossing.
    zero = (np.abs(x).max(axis=1) <= 1).astype(int)
    edge = np.flatnonzero(np.diff(np.concatenate(([0], zero, [0]))))
    silences = [(a, b) for a, b in zip(edge[::2], edge[1::2]) if b - a >= 8]
    at, zl = demod(x[:, 0], L)
    _, zr = demod(x[:, 1], R)
    m = min(len(zl), len(zr))
    at, zl, zr = at[:m], zl[:m], zr[:m]
    good = (np.abs(zl) > 100) & (np.abs(zr) > 100)
    for a, b in silences:
        good[(at > a - R) & (at < b)] = False
    pl = np.angle(zl) * L / (2 * np.pi)
    pr = np.angle(zr) * R / (2 * np.pi)
    # A place is steady when its phase holds over the next wave's length.
    step = 4
    dl = np.abs((pl[step:] - pl[:-step] + L / 2) % L - L / 2)
    dr = np.abs((pr[step:] - pr[:-step] + R / 2) % R - R / 2)
    steady = np.flatnonzero(good[:-step] & good[step:] & (dl < 0.4) & (dr < 0.4))
    events = []
    levels = []
    # The offset of the wave against the file, from each steady place.
    off = [(int(round(pl[i])) % L, int(round(pr[i])) % R) for i in steady]
    was = off[0]
    prev = steady[0]
    for i, o in zip(steady[1:], off[1:]):
        d = ((o[0] - was[0] + 24) % 48 - 24, (o[1] - was[1] + 24) % 49 - 24)
        if i - prev > 8 or max(abs(d[0]), abs(d[1])) > 1:
            jump = next(k for k in range(L * R) if (k - d[0]) % L == 0 and (k - d[1]) % R == 0) \
                if max(abs(d[0]), abs(d[1])) > 1 else 0
            if jump > L * R // 2:
                jump -= L * R
            if jump or i - prev > 8:
                silent = sum(b - a for a, b in silences if at[prev] - R <= a <= at[i] + R)
                events.append((at[prev] / RATE, silent, jump))
            was = o
        prev = i
    lv = np.abs(zl)
    k = 0
    for i in steady:
        if at[i] < k:
            continue
        j = i + 12
        if j < m and good[i] and good[j] and abs(lv[j] - lv[i]) > 0.02 * lv[i]:
            levels.append(at[i] / RATE)
            k = at[i] + RATE // 20
    lost = sum(s for _, s, _ in events)
    print("level steps: %d" % len(levels))
    start = [e for e in events if e[0] < 1]
    events = [e for e in events if e[0] >= 1]
    lost = sum(s for _, s, _ in events)
    print("interruptions: %d, silence %.1f ms in all; %d more in the first second" %
          (len(events), 1e3 * lost / RATE, len(start)))
    for t, s, j in events:
        near = min(levels, key=lambda v: abs(v - t)) if levels else None
        print("  at %8.3f s: silence %6.1f ms, jump %5d frames%s" %
              (t, 1e3 * s / RATE, j, "" if near is None else ", %+.0f ms from a level step" % (1e3 * (t - near))))


main()
