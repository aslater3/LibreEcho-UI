# SPDX-License-Identifier: MIT
"""When a click of the interop lane plays, to a fraction of a frame.

The server's click is 5 ms of a 1 kHz square wave. A player that follows the
server in steps smaller than a frame delays the wave by fractions of one, which
moves the first loud frame by nothing or by a whole one. Here each edge of the
square is located in the smoothed wave, where it crosses the middle between the
two levels: a delay moves that point by exactly its own length.
"""
import math
import statistics

RATE = 48000
EDGE_FRAMES = 24
EDGES = 11                  # into the click, nine inside it, out of it
BEFORE = 64                 # frames sendspin_click_log.h logs ahead of the first loud one
SPAN = 368
SETTLED = 8                 # frames after the last edge: a put-in frame, a resampler's ringing
SMOOTH = [math.exp(-(i / 3) ** 2 / 2) for i in range(-12, 13)]
SMOOTH = [w / sum(SMOOTH) for w in SMOOTH]


def level(edge):
    """The square's sign from this edge on, 0 outside the click."""
    return 0 if edge < 0 or edge >= EDGES - 1 else 1 - 2 * (edge % 2)


def click_start(samples):
    """Where the click begins, in frames from the first sample, or None if what
    was played is no whole click."""
    amplitude = statistics.median(map(abs, samples[BEFORE + 2:BEFORE + (EDGES - 1) * EDGE_FRAMES - 2]))
    starts = []
    for edge in range(EDGES):
        middle = (level(edge - 1) + level(edge)) / 2 * amplitude
        rising = 1 if level(edge) > level(edge - 1) else -1
        expected = BEFORE + edge * EDGE_FRAMES

        def above(n):
            around = samples[n - len(SMOOTH) // 2:n + len(SMOOTH) // 2 + 1]
            return rising * (sum(map(float.__mul__, SMOOTH, map(float, around))) - middle)

        for n in range(expected - 5, expected + 5):
            before, after = above(n), above(n + 1)
            if before < 0 <= after:
                # An undelayed edge lies half a frame ahead of its first sample.
                starts.append(n - before / (after - before) - edge * EDGE_FRAMES + 0.5)
                break
        else:
            return None
    # A period played twice looks like the click until here, but does not end.
    if max(map(abs, samples[BEFORE + (EDGES - 1) * EDGE_FRAMES + SETTLED:])) > amplitude / 4:
        return None
    # Where a player put in or left out a frame, the later edges are off by one.
    # The click counts as played when most of its edges are.
    agreeing = max(([s for s in starts if abs(s - start) < 0.25] for start in starts), key=len)
    return statistics.median(agreeing) if len(agreeing) >= EDGES // 2 else None


def read_clicks(path):
    """Start of each logged click (ns on the player's clock), and the time of
    those that were not played whole."""
    times, broken = [], []
    for line in path.read_text().splitlines() if path.exists() else []:
        fields = dict(part.split('=', 1) for part in line.split())
        first_ns, frame_ns = float(fields['first_ns']), float(fields['frame_ns'])
        samples = [int(s) for s in fields['samples'].split(',')]
        if len(samples) != SPAN:
            raise RuntimeError(f'{path}: {len(samples)} frames logged for a click, not {SPAN}')
        start = click_start(samples) if fields['torn'] == '0' else None
        if start is None:
            broken.append(first_ns + BEFORE * frame_ns)
        else:
            times.append(first_ns + start * frame_ns)
    return times, broken
