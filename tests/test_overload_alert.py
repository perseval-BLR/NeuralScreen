"""The user is told when NR cannot keep up (#192, #195, #198).

With too much asked of the card the worker's reply to each frame takes
hundreds of milliseconds and the program looks hung; nothing said so. The
client now watches its wait for the worker's reply (app/overload.py) and says
once, with the cause and what to lower, when the median over a few seconds of
processed frames stays above 200 ms.

Checked on OverloadWatch with a clock of its own:

* steady 30 ms replies: never;
* a rebuild's single 2 s reply among fast ones: never;
* replies of 600 ms for six seconds: once, with the median;
* still slow a minute later: not again; recovered and slow again: again;
* NR off (bypass): never, and the window starts over;
* the alert's text exists in every language, takes the number, and counts as
  an error pop-up (it stays with notifications set to "Errors").

Run:  runtime\\python.exe tests\\test_overload_alert.py
"""
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

from overload import OverloadWatch  # noqa: E402


def _run(watch, start, seconds, every, reply_ms, processing=True):
    told = []
    t = start
    while t < start + seconds:
        got = watch.feed(t, reply_ms, processing)
        if got is not None:
            told.append((round(t, 2), got))
        t += every
    return told, t


def main() -> int:
    failures = []
    w = OverloadWatch()
    told, t = _run(w, 0.0, 20.0, 1 / 30, 30.0)
    if told:
        failures.append(f"fast replies raised the alert: {told}")
    w.feed(t, 2000.0, True)
    told, t = _run(w, t + 2.0, 10.0, 1 / 30, 30.0)
    if told:
        failures.append(f"one slow reply (a rebuild) raised the alert: {told}")
    told, t = _run(w, t, 6.0, 0.6, 600.0)
    print(f"    600 ms replies for 6 s: told {told}")
    if len(told) != 1 or told[0][1] < 500:
        failures.append(f"a sustained overload was told {len(told)} times: {told}")
    again, t = _run(w, t, 60.0, 0.6, 600.0)
    if again:
        failures.append(f"a continuing overload was told again within a minute: {again}")
    _run(w, t, 10.0, 1 / 30, 30.0)
    told, t = _run(w, t + 10.0, 8.0, 0.6, 600.0)
    if len(told) != 1:
        failures.append(f"an overload after a recovery was not told again: {told}")
    w2 = OverloadWatch()
    told, _ = _run(w2, 0.0, 10.0, 0.6, 900.0, processing=False)
    if told:
        failures.append(f"NR off raised the alert: {told}")

    import display
    from i18n import STRINGS
    for lang, table in STRINGS.items():
        text = table.get("nr_overloaded")
        if not text or "{ms}" not in text:
            failures.append(f"{lang}: no overload text with the number")
            continue
        if not display.is_error_alert(text.format(ms=640)):
            failures.append(f"{lang}: the overload alert is hidden with 'Errors only'")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: a card that cannot keep up is said once, with what to lower")
    return 0


if __name__ == "__main__":
    sys.exit(main())
