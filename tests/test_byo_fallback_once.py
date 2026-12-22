"""The "310.9.16 does not run on this card" message is said once, not at every start.

v2.7.3 ships the NR runtime 310.9.16 in native\\libraries\\. On RTX 40 and
older it does not create the feature: the start-up gate falls back to the
bundled 310.8 (#175) and the failed check is cached - but the alert came at
every start, for every owner of those cards, about a file they did nothing
to put there.

Checked on announce_byo_fallback with a stand-in display and a temporary
marker file:

1. the first start that falls back says so;
2. the next start with the same runtime, worker, driver and card (the same
   compatibility key) says nothing - the log still has the fallback line;
3. a different key (an update, a new driver, another card) says it again;
4. without a key (the preflight could not even build one) it is said - when
   in doubt, the user hears it;
5. no fallback, no message.

Fails before the change: the alert came at the second start too.

Run:  runtime\\python.exe tests\\test_byo_fallback_once.py
"""
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import compatibility_runtime as runtime  # noqa: E402


def _start(marker: Path, *, fallback=True, key="k1"):
    alerts = []
    st = SimpleNamespace(
        lang="en", byo_fallback=fallback, byo_fallback_key=key,
        display=SimpleNamespace(alert=lambda text, *a, **k: alerts.append(text)))
    runtime.announce_byo_fallback(st, marker=marker)
    return alerts


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        marker = Path(tmp) / "told.txt"
        if len(_start(marker)) != 1:
            failures.append("the first fallback was not announced")
        if _start(marker):
            failures.append("the same runtime and card were announced again at the next start")
        if len(_start(marker, key="k2")) != 1:
            failures.append("a new key (update, driver, card) was not announced")
        if _start(marker, key="k2"):
            failures.append("the new key was announced twice")
        if len(_start(marker, key=None)) != 1:
            failures.append("without a key the fallback went unsaid")
        if _start(marker, fallback=False):
            failures.append("a start without a fallback showed the message")
        # A marker that is not text (corruption, a foreign file) is treated
        # as never announced - it used to raise UnicodeDecodeError out of
        # bring_up and stop the start-up (code review, 22.12).
        marker.write_bytes(b"\xff\xfe\x00\x81 not utf-8")
        try:
            if len(_start(marker, key="k3")) != 1:
                failures.append("a corrupt marker swallowed the announcement")
        except Exception as exc:
            failures.append(f"a corrupt marker stopped the start-up: {exc!r}")
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: the fallback message comes once per runtime, worker, driver and card")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
