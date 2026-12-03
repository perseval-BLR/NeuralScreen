"""Telling the user that NR cannot keep up (#192, #195, #198).

With too much asked of the card - NR passes, a high work scale, a high FG
multiplier, a heavy game in focus - the worker's answer to each frame takes
hundreds of milliseconds. The picture then lags seconds behind, the menu
answers slowly, and from the outside it looks like a hang (one report: the real
rate fell to 1.6 fps at three passes). Nothing said so.

The measure is the client's wait for the worker's reply ("recv"), not the
frame rate: a still screen is held without evaluating and drops the rate on
purpose, while a slow reply means the card really is behind. When the median
wait over a few seconds of processed frames stays above the limit, the user is
told once - and again only after it recovered and fell behind anew, or after a
long quiet spell.
"""
from __future__ import annotations

from collections import deque

#: A reply slower than this means the card cannot keep up (5 fps).
SLOW_REPLY_MS = 200.0
#: For this long, so a rebuild's or a scene cut's one slow frame does not count.
WINDOW_S = 5.0
#: Fewest replies in the window to judge it (a stall of several seconds gives
#: one or two very slow replies, which is enough to say so).
MIN_SAMPLES = 3
#: Once told, not again within this, even if it never recovered.
REPEAT_S = 120.0


class OverloadWatch:
    def __init__(self):
        self._samples: deque = deque()
        self._told_at: float | None = None
        self._armed = True

    def feed(self, now: float, reply_ms: float, processing: bool) -> float | None:
        """One reply. Returns the median wait (ms) when the user should be
        told now, else None. `processing`: NR was asked to process this frame
        (not NR OFF / bypass)."""
        if not processing:
            self._samples.clear()
            return None
        self._samples.append((now, float(reply_ms)))
        while self._samples and now - self._samples[0][0] > WINDOW_S:
            self._samples.popleft()
        if len(self._samples) < MIN_SAMPLES or now - self._samples[0][0] < WINDOW_S * 0.6:
            return None
        waits = sorted(ms for _t, ms in self._samples)
        median = waits[len(waits) // 2]
        if median < SLOW_REPLY_MS * 0.5:
            self._armed = True          # recovered: the next overload is news
            return None
        if median < SLOW_REPLY_MS:
            return None
        if not self._armed and self._told_at is not None and now - self._told_at < REPEAT_S:
            return None
        self._armed = False
        self._told_at = now
        return median
