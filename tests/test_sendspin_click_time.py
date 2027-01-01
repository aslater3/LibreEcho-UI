#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Click times to a fraction of a frame (sendspin_click_time.py), checked on
clicks delayed by a known amount: by a resampler as good as a player's (64
taps, 512 phases, Kaiser window, beta 10, linear between the phases, dithered
to 16 bits), at a steady and at a changing rate, and by the whole-frame
corrections of both SDK versions."""
import math
import random
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import sendspin_click_time as clicks

FRAME_US = 1e6 / clicks.RATE
TAPS, PHASES = 64, 512
AMPLITUDE = 16384
START = 400                 # where the undelayed click begins
LOUD = 4000                 # CLICK_LOG_LOUD


def bessel_i0(x):
    term = total = 1.0
    for k in range(1, 60):
        term *= (x / 2 / k) ** 2
        total += term
    return total


def phase_taps(phase):
    taps = []
    for k in range(TAPS):
        x = k - (TAPS // 2 - 1) - phase / PHASES
        sinc = 1.0 if x == 0 else math.sin(math.pi * x) / (math.pi * x)
        inside = 1 - (x / (TAPS / 2)) ** 2
        taps.append(sinc * bessel_i0(10 * math.sqrt(inside)) / bessel_i0(10) if inside > 0 else 0.0)
    return [t / sum(taps) for t in taps]


TABLE = [phase_taps(p) for p in range(PHASES + 1)]


def square():
    wave = [0] * 1200
    for n in range(240):
        wave[START + n] = AMPLITUDE if n // 24 % 2 == 0 else -AMPLITUDE
    return wave


def delayed(wave, frames, rng, drift=lambda into: 0.0):
    """The wave played `frames` later, and by `drift` frames more as the click goes on."""
    out = [0] * len(wave)
    for n in range(TAPS, len(wave) - TAPS):
        source = n - frames - drift(n - START)
        whole = math.floor(source)
        at = (source - whole) * PHASES
        phase = min(int(at), PHASES - 1)
        window = wave[whole - TAPS // 2 + 1:whole + TAPS // 2 + 1]
        if any(window):
            near, far = (sum(map(float.__mul__, TABLE[p], map(float, window))) for p in (phase, phase + 1))
            out[n] = round(near + (at - phase) * (far - near) + rng.random() - rng.random())
    return out


def ramp(into):
    """Frames of delay when the rate goes from -300 to +300 ppm during the click."""
    inside = min(max(into, 0), 240)
    return 1e-6 * (-300 * min(into, 0) - 300 * inside + 300 * inside ** 2 / 240 + 300 * max(into - 240, 0))


def step(at):
    """Frames of delay when the rate jumps from 0 to 1000 ppm, `at` frames into the click."""
    return lambda into: 1e-3 * max(into - at, 0)


def averaged(wave, at, count):
    """One frame more or less at `at`, as SDK 0.14.7 does it."""
    middle = round((wave[at - 1] + wave[at]) / 2)
    return wave[:at] + [middle] + wave[at:] if count > 0 else wave[:at - 1] + [middle] + wave[at + 1:]


def faded(wave, at, count, length):
    """One frame more or less, faded in over a piece of `length` frames."""
    out = wave[:at]
    for n in range(length + count):
        weight = n / (length + count - 1)
        out.append(round((1 - weight) * wave[at + n] + weight * wave[at + n - count]))
    return out + wave[at + length:]


def measured_us(wave):
    """As logged and measured: microseconds after the undelayed click."""
    loud = next(n for n, s in enumerate(wave) if abs(s) > LOUD)
    first = loud - clicks.BEFORE
    start = clicks.click_start(wave[first:first + clicks.SPAN])
    if start is None:
        raise SystemExit('FAIL: a whole click was not recognised')
    return (first + start - START) * FRAME_US


def main():
    rng = random.Random(1)
    failures, worst = [], {}

    def check(what, wave, expected_us):
        error = min((measured_us(wave) - e for e in expected_us), key=abs)
        worst[what] = max(worst.get(what, 0.0), abs(error))
        if abs(error) > 1:
            failures.append(f'{what}: {error:+.2f} us, expected {expected_us}')

    wave = square()
    # The distance is what the lane judges, so each shift starts from several
    # places between two frames.
    for shift_us in (0, 5, 19, 21):
        for base in (0.0, 0.13, 0.31, 0.5, 0.77, 0.98):
            a = measured_us(delayed(wave, base, rng))
            b = measured_us(delayed(wave, base + shift_us / FRAME_US, rng))
            worst['distance'] = max(worst.get('distance', 0.0), abs(b - a - shift_us))
            if abs(b - a - shift_us) > 1:
                failures.append(f'{shift_us} us apart, from {base} frames: measured {b - a:.2f}')
            check('delay', delayed(wave, base, rng), (base * FRAME_US,))
    # A click whose rate changes counts with the delay in its middle.
    for base in (0.0, 0.13, 0.31, 0.5, 0.77, 0.98):
        for what, drift in ('rate ramp', ramp), *(('rate step', step(at)) for at in range(0, 241, 20)):
            check(what, delayed(wave, base, rng, drift), ((base + drift(120)) * FRAME_US,))
    for count in (-1, 1):
        for at in range(START - 30, START + 271):
            # The click plays at the time most of it has: that of its first
            # half or of its second.
            half = 120 - 12, 120 + 12
            into = at - START
            before, after = 0.0, count * FRAME_US
            expected = (after,) if into < half[0] else (before,) if into > half[1] else (before, after)
            for base in (0.0, 0.4):
                shifted = delayed(wave, base, rng) if base else wave
                check('averaged frame', averaged(shifted, at, count), [e + base * FRAME_US for e in expected])
        for length in (960, 2048, 4096):
            for into in range(0, length - 240, 97):
                piece = [0] * 4200 + wave + [0] * 4200
                fade = faded(piece, 4200 + START - into, count, length)[4200:]
                check('faded frame', fade, (count * FRAME_US * (into + 120) / (length + count - 1),))
    broken = wave[:START + 100] + [0] * (len(wave) - START - 100)
    if clicks.click_start(broken[START - clicks.BEFORE:][:clicks.SPAN]) is not None:
        failures.append('a click that stops after 100 of 240 frames counted as whole')
    # One period of the square played twice leaves every edge up to the last one
    # where it belongs, with what follows a millisecond late.
    for into in range(1, 241):
        at = START + into
        for base in (0.0, 0.4):
            shifted = delayed(wave, base, rng) if base else wave
            twice = shifted[:at] + shifted[at - 48:at] + shifted[at:]
            loud = next(n for n, s in enumerate(twice) if abs(s) > LOUD)
            if clicks.click_start(twice[loud - clicks.BEFORE:][:clicks.SPAN]) is not None:
                failures.append(f'48 frames played twice, up to {into} frames into the click, counted as whole')
    for what, error in worst.items():
        print(f'{what}: largest error {error:.3f} us')
    if failures:
        print(f'click time FAIL ({len(failures)}):', *failures[:12], sep='\n  ', file=sys.stderr)
        return 1
    print('click time PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
