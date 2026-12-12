"""The worker's side-channels: open one, remember that it is open.

Every channel here has the same shape - send a command, wait for its
acknowledgement, set a flag, and treat a refusal as "carry on without it".
None of them is fatal: the pipeline has a slower path for each one and says
so in the log.

    present    the worker shows the frame in its own window (WNDO)
    dda        the worker captures the screen itself (DDA1)
    wgc        the worker captures ONE window (WGCW)
    gray       the worker writes luminance back for the flow guides (GRAY)
    motion     the motion field travels at flow size, upscaled on the GPU
    out_shm    the result pixels come back through a section, not the pipe

They all take the pipeline state, because the worker, the reader and the
shared memory are REBOUND on every restart - a module that kept its own
references would be one restart away from writing into a dead pipe.

`*_attempted` is not `*_mode`: it means "this worker was already asked, do
not ask again every frame". A restart clears it, which is what the forget_*
functions are for.
"""
from __future__ import annotations

import ctypes
import sys
import time

from i18n import STRINGS as UI_STRINGS
from protocol import (WINDOW_FLAG_DISABLE, send_dda, send_gray,
                      send_motion_size, send_out, send_wgc, send_window)

# A desktop capture refused because the input is not ours yet - Winlogon's
# desktop at logon, a UAC prompt, the lock screen - is asked for again, a few
# seconds apart, for about two minutes. Any other refusal (a card that drives
# no display, #88) is final for this worker, as before.
DDA_RETRY_DELAY = 5.0
DDA_RETRY_LIMIT = 24
DDA_TRANSIENT = ("0x80070005",   # E_ACCESSDENIED: the input desktop is not ours
                 "0x887A0026",   # DXGI_ERROR_ACCESS_LOST
                 "0x887A0022")   # DXGI_ERROR_NOT_CURRENTLY_AVAILABLE


def enable_out_shm(st) -> None:
    """OUTS: agree that the result pixels will go through a section.

    Called after every worker start: the command lives inside its
    process and a new one knows nothing about it. A refusal is not
    fatal - the pixels travel down the pipe as before.
    """
    st.out_attempted = True
    if not st.want_out_shm:
        return
    try:
        st.shm.open_out(st.width, st.height)
        send_out(st.worker, st.width, st.height, st.shm.out_name)
        st.reader.wait_oak(timeout=15.0)
        st.out_shm = True
        print(f"[main] result pixels through shared memory "
              f"({st.width}x{st.height}, {st.shm.out_bytes / 1024 / 1024:.0f} MB)")
    except Exception as exc:
        st.out_shm = False
        print(f"[main] shared memory for pixels unavailable ({exc}) - "
              f"they go through the pipe", file=sys.stderr)


def sync_motion_size(st) -> None:
    """MOTS: agree the motion field resolution with the worker.

    Called after guides is created and after every worker start: the
    command lives inside the worker process and a new one knows
    nothing about it. A refusal is not fatal - we do the upscale on
    the CPU, as before.
    """
    st.motion_attempted = True
    if not st.want_motion_small:
        return
    st.guides.emit_small = True
    try:
        send_motion_size(st.worker, st.guides.motion_width, st.guides.motion_height)
        st.reader.wait_mack(timeout=15.0)
        st.motion_small = True
        print(f"[main] motion field {st.guides.motion_width}x{st.guides.motion_height} - "
              f"upscaled by the worker on the GPU")
    except Exception as exc:
        st.guides.emit_small = False
        st.motion_small = False
        print(f"[main] GPU motion upscale unavailable ({exc}) - doing it on the CPU",
              file=sys.stderr)


def enable_present(st) -> None:
    """Ask the worker to present the frame itself (WNDO).

    A refusal is not fatal: we stay on returning pixels to Python and
    drawing them in pygame - that path has not gone anywhere.
    """
    st.present_attempted = True
    try:
        send_window(st.worker, st.width, st.height, 0)
        st.reader.wait_wack(timeout=15.0)
        st.present_mode = True
        st.display.set_hud_only(True)
        st.display.raise_topmost()  # the HUD must be ABOVE the worker's window
        print("[main] presenting in the worker window: no frame comes back to Python")
    except Exception as exc:
        st.present_mode = False
        st.display.set_hud_only(False)
        print(f"[main] worker window unavailable ({exc}) - output through pygame",
              file=sys.stderr)


def suspend_for_off(st) -> None:
    """Stop the worker's continuous capture and presentation channels.

    The worker process stays alive, so turning NR back on does not pay for a
    fresh NGX initialisation.  With no FRM1 messages and both capture sources
    closed it is idle: no desktop capture, neural evaluation or Present loop
    keeps running behind ``NR OFF``.

    Unlike the best-effort ``enable_*`` helpers, failure is deliberately
    propagated.  A half-suspended worker could leave a stale topmost picture
    or an active capture session behind; the lifecycle layer responds by
    shutting that worker down and revives it only when the user turns NR on.
    """
    if st.present_mode:
        send_window(st.worker, 0, 0, WINDOW_FLAG_DISABLE)
        st.reader.wait_wack(timeout=15.0)
    st.present_mode = False
    # Keep negotiation disarmed until the lifecycle layer resumes the loop.
    st.present_attempted = True

    if st.dda_mode:
        if st.window_hwnd is not None:
            send_wgc(st.worker, 0)
            st.reader.wait_wgak(timeout=15.0)
        else:
            send_dda(st.worker, 0, 0)
            st.reader.wait_dack(timeout=15.0)
    st.dda_mode = False
    st.dda_attempted = True
    st.dda_retry_at = 0.0
    st.gray_active = False


def forget_present(st) -> None:
    """The worker restarted - its window and settings died with the process."""
    st.present_mode = False
    st.present_attempted = False
    st.motion_small = False
    st.motion_attempted = False
    st.display.set_hud_only(False)


def sync_gray(st) -> None:
    """GRAY: renegotiate the reverse luminance channel for guides.

    The worker writes exactly the flow size of guides into the
    mapping. The channel changes together with guides (flow may
    change after RNSZ), so a resync is needed in enable_dda and
    after apply. A refusal is not fatal - guides stay on dxcam.
    """
    if not st.dda_mode:
        return
    try:
        gw, gh = st.guides.flow_width, st.guides.flow_height
        st.shm.open_gray(gw, gh)
        send_gray(st.worker, gw, gh, st.shm.gray_name)
        st.reader.wait_gak(timeout=15.0)
        st.gray_active = True
        print(f"[main] gray channel {gw}x{gh}: guides take luminance from the worker")
    except Exception as exc:
        st.gray_active = False
        # In window mode dxcam sees the whole monitor, not the window, so the
        # loop sends zero motion instead (main.py, window_blind).
        fallback = ("zero motion" if getattr(st, "window_hwnd", None) is not None
                    else "guides through dxcam")
        print(f"[main] gray channel unavailable ({exc}) - {fallback}",
              file=sys.stderr)


def enable_dda(st) -> None:
    """Ask the worker to capture the screen itself (DDA1).

    While it is active FRM1 frames carry FRAME_FLAG_NO_COLOR - no
    colour goes down the pipe, the worker takes it from Desktop
    Duplication straight on the GPU. Together with DDA we activate
    the reverse gray channel: the worker writes luminance there (the
    flow field size), guides read it and no longer depend on dxcam.
    A refusal is not fatal: we stay on sending frames from Python.
    """
    st.dda_attempted = True
    st.dda_retry_at = 0.0
    # The worker's own log list, read again after the reply: `or []` would
    # swap an empty one for a fresh list the worker never writes to.
    logs = getattr(st, "worker_logs", None)
    if logs is None:
        logs = []
    seen = len(logs)
    try:
        # In DDA mode guides still need the frame (motion), so dxcam
        # keeps running - we simply stop sending colour to the worker.
        send_dda(st.worker, st.width, st.height, 0)
        st.reader.wait_dack(timeout=15.0)
        st.dda_mode = True
        st.dda_retries = 0
        st.gpu_switch_pending = False  # the card runs capture - nothing is split
        sync_gray(st)
        print("[main] screen capture inside the worker (DDA1): no colour through the pipe")
    except Exception as exc:
        st.dda_mode = False
        print(f"[main] capture inside the worker unavailable ({exc}) - frames through Python",
              file=sys.stderr)
        # Refused because the desktop is not ours yet (#158): until here the
        # whole session stayed on the slow Python capture, because nothing
        # asked again.
        # The reason is in the worker's log, which a thread of its own reads
        # from stderr - it can land a moment after the DACK on stdout.
        deadline = time.monotonic() + 0.5
        while True:
            refusal = " ".join(str(line) for line in logs[seen:]
                               if "DuplicateOutput" in str(line))
            if refusal or time.monotonic() >= deadline:
                break
            time.sleep(0.02)
        retries = int(getattr(st, "dda_retries", 0) or 0)
        if any(code in refusal for code in DDA_TRANSIENT) and retries < DDA_RETRY_LIMIT:
            st.dda_retries = retries + 1
            st.dda_retry_at = time.monotonic() + DDA_RETRY_DELAY
            print(f"[main] the desktop refused the capture for now - asking again "
                  f"in {DDA_RETRY_DELAY:.0f} s ({st.dda_retries}/{DDA_RETRY_LIMIT})",
                  file=sys.stderr)
        # The chosen card could not open a capture session for THIS monitor.
        # It may drive another display, which is exactly the multi-GPU #88
        # case. The pipeline is SPLIT now: the network runs on the chosen
        # card while Python captures the selected display and relays frames.
        # A deliberate GPU switch deserves one visible explanation.
        if st.gpu_switch_pending:
            st.gpu_switch_pending = False
            st.display.alert(UI_STRINGS[st.lang].get(
                "gpu_split", "The chosen card drives no display - the capture stays on the display card"))


def rearm_dda_if_due(st) -> bool:
    """Let the loop ask for the desktop capture again once a retry is due."""
    due = float(getattr(st, "dda_retry_at", 0.0) or 0.0)
    if (not due or getattr(st, "dda_mode", False) or st.window_hwnd is not None
            or time.monotonic() < due):
        return False
    st.dda_retry_at = 0.0
    st.dda_attempted = False
    return True


def enable_wgc(st) -> bool:
    """Ask the worker to capture the target WINDOW (WGCW).

    The same deal as DDA1 - the colour stops going down the pipe and the
    reverse gray channel feeds the guides - except the source is one window,
    which is why the overlay does not have to hide from screen capture.

    False means the window is not usable any more: closed, minimised, or the
    worker refused it. Rebuilding the pipeline for the whole screen is the
    caller's business - this module opens channels, it does not decide what
    the program shows, and that callback into the pipeline was the one thing
    keeping this code inside main().
    """
    st.dda_attempted = True
    if st.window_hwnd is None:
        return True
    # c_void_p: windll.user32 has no prototype for IsWindow, and a handle at
    # or above 2**31 passed as a bare int raised ArgumentError here.
    if not ctypes.windll.user32.IsWindow(ctypes.c_void_p(st.window_hwnd)):
        print("[main] the captured window is gone - back to full screen",
              file=sys.stderr)
        return False
    try:
        send_wgc(st.worker, st.window_hwnd)
        aw, ah = st.reader.wait_wgak(timeout=15.0)
        st.dda_mode = True
        # The same as in DDA: the chosen card is capturing, so nothing is
        # split and the question a GPU switch asked is answered. Left armed,
        # the flag sat there until some later, unrelated DDA refusal fired a
        # "the chosen card drives no display" alert about a switch made long
        # ago (audit F5).
        st.gpu_switch_pending = False
        sync_gray(st)
        print(f"[main] window capture inside the worker (WGCW): "
              f"{aw}x{ah}, no colour through the pipe")
        return True
    except Exception as exc:
        st.dda_mode = False
        print(f"[main] window capture unavailable ({exc}) - back to full screen",
              file=sys.stderr)
        st.display.alert(UI_STRINGS[st.lang]["win_fail"])
        return False


def forget_dda(st) -> None:
    """The worker restarted - its DDA capture died with the process."""
    st.dda_mode = False
    st.dda_attempted = False
    st.dda_retry_at = 0.0
    st.dda_retries = 0
    st.gray_active = False


def forget_out(st) -> None:
    """The worker restarted - it knows nothing about the OUTS section."""
    st.out_shm = False
    st.out_attempted = False


def forget_verdict(st) -> None:
    """The worker restarted - its verdict on feature 18 died with it.

    st.gpu_ok is latched on purpose: refresh_gpu_ok() decides once and
    returns immediately ever after, which is what keeps it off the per-frame
    path. But the latch belongs to ONE worker process - a replacement calls
    CreateFeature again and can answer differently, so the answer has to be
    forgotten along with the process that gave it.

    Without this a revived worker inherited the dead one's verdict. A card
    that started working kept the red dot; worse, a pipeline that came back
    BROKEN kept the green one - while TECHNICAL.md tells the user that dot
    is the thing to trust ("it goes green only when the worker actually
    created feature 18"). rebuild_pipeline cleared the pair itself, so the
    monitor and window switches were already right; the four restart paths
    (a lost worker, a silent worker, the auto-revive, and do_restart's
    fallback) were not.

    NOT called for a live RNSZ resize (resize_window_live): that keeps the
    same process, so the verdict it gave still stands.
    """
    st.gpu_ok = None
    st.gpu_alerted = False
    st.gpu_scan_mark = None


def probe_window_capture(st, hwnd: int) -> tuple:
    """Ask the CURRENT worker for the capture size of a window.

    It switches that worker's source as a side effect, which is
    harmless: the caller tears it down immediately afterwards.
    """
    send_wgc(st.worker, hwnd)
    return st.reader.wait_wgak(timeout=15.0)
