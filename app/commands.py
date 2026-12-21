"""What the user asked for, turned into something that happens.

Three ways in, one subject. The overlay menu reports an action and says
nothing about what it means; the tray, the taskbar button and the hotkeys all
push a word into one queue; and the screenshot flow freezes a processed frame
before it opens a system dialog, then finishes with a file on disk. The
decision in every case is taken here, where the config, the params and the
pipeline are all reachable.

The screenshot is the part worth explaining. GetSaveFileNameW is modal: run
from the main loop it freezes the overlay on the last frame, and with a
recording running that pause lands in the MP4 as a still, because the PTS
comes from the clock rather than from the frame count. So the dialog runs in
its own thread and the answer comes back through a queue the loop drains. The
frame is copied before the dialog starts: Desktop Duplication sees ordinary
Win32 dialogs, and a frame requested after Save As closes can still be the
dialog's buffered frame (#89).
"""
from __future__ import annotations

import ctypes
import os
import queue
import sys
import threading
import time
import traceback
import webbrowser
from pathlib import Path

import channels
from badge import BadgeChannel
from ui_protect import UiDetector
import window_follow
import borderless as borderless_mod
import convert_jobs
import dialogs
import pipeline
import power
import protocol
import settings_io
from hotkeys import (HOTKEY_STALE_S, UNBIND_WORDS, HotkeyPress, build_bindings,
                     parse_binding)
from i18n import STRINGS as UI_STRINGS
from paths import BASE_DIR
from pipeline import restart_worker
from recorder import (GpuRecorder, RecordingError, RecordingStatus,
                      VideoRecorder)
from settings_io import (BOOSTY_DONATE_URL, BOOSTY_URL, CHANNEL_URL, PROFILES, REPO_URL, THEME_NAMES,
                         WORK_SCALE_MIN, WORK_SCALE_STEP,
                         _autostart_enabled, _next_preset_name,
                         _set_autostart, _work_size, hotkey_labels)
from tray import tray_labels
from winapi import give_back_foreground, window_frame_rect, window_under_cursor


#: ``pending_shot`` has requested one worker frame but has no destination yet.
#: Identity comparison ensures this sentinel cannot be confused with a future
#: path-like pending-shot state.
SHOT_FRAME_PENDING = object()

#: The conversion page's segmented choices: the action's name is the config
#: key, and these are the values it may take.
_CONVERT_CHOICES = {
    "convert_dest": settings_io.CONVERT_DESTS,
    "convert_codec": settings_io.CONVERT_CODECS,
    "convert_quality": settings_io.CONVERT_QUALITIES,
    "convert_image_format": settings_io.CONVERT_IMAGE_FORMATS,
    # Not the conversion page's, but the same kind of choice (#174).
    "record_codec": settings_io.RECORD_CODECS,
}


def _configured_directory(value, fallback: Path) -> Path:
    """Create and return a configured media directory or its portable default."""
    directory = (Path(value) if isinstance(value, str) and value.strip()
                 else fallback)
    directory.mkdir(parents=True, exist_ok=True)
    return directory


def _unique_media_path(directory: Path, prefix: str, suffix: str) -> Path:
    """A timestamped path that cannot overwrite an existing result/staging file."""
    stamp = time.strftime("%Y%m%d-%H%M%S")
    millis = (time.time_ns() // 1_000_000) % 1000
    stem = f"{prefix}-{stamp}-{millis:03d}"
    for serial in range(10_000):
        tail = "" if serial == 0 else f"-{serial}"
        candidate = directory / f"{stem}{tail}{suffix}"
        if (not candidate.exists() and not Path(f"{candidate}.partial").exists()
                and not Path(f"{candidate}.gpu.partial").exists()):
            return candidate
    raise RuntimeError("could not allocate a unique media filename")


def save_screenshot(st, path: Path, rgba) -> None:
    """Save the processed frame, without our menu (#140).

    The menu used to be baked in, but the Screenshot button lives in that
    menu: every screenshot taken from it carried the panel over the picture.
    A screenshot is of the picture. Recordings still bake an open menu
    (main.py), where it shows what was being changed.
    """
    try:
        ok = dialogs.save_image(path, rgba)
        if ok:
            print(f"[main] screenshot: {path}")
            st.display.alert(UI_STRINGS[st.lang].get(
                "shot_saved", "Screenshot saved: {path}").format(path=path))
        else:
            print(f"[main] failed to write the screenshot: {path}", file=sys.stderr)
            st.display.alert(UI_STRINGS[st.lang]["shot_fail"])
    except Exception as exc:
        print(f"[main] screenshot failed: {exc}", file=sys.stderr)
        st.display.alert(UI_STRINGS[st.lang]["shot_fail"])


def nr_passes_alert(st, passes: int) -> str:
    """The alert for a pass-count hotkey: the count set, and the count that
    really runs where that differs.

    The cascade runs only under Boost, and only with a work size apart from
    the frame - a frame too small to step aside keeps its size and runs one
    pass (#126). The hotkey shows the state the pipeline is in, not just the
    number it accepted.
    """
    strings = UI_STRINGS[st.lang]
    live = settings_io.cascade_passes(st)
    if live > 1:
        width, height = int(st.width), int(st.height)
        if settings_io._work_size(width, height, st.work_scale, live) == (width, height):
            live = 1
    text = f"{strings['nr_passes']}: {passes}"
    if live != passes:
        text += f" ({strings['nr_passes_runs'].format(live=live)})"
    return text


def request_screenshot(st) -> None:
    """Request pixels before showing Save As, so the dialog cannot be captured.

    In presentation/DDA mode Python normally receives no pixels.  The next
    frame is explicitly requested through ``pending_shot``; main freezes that
    processed frame and only then starts the native dialog.  The copy matters:
    the shared-memory output slot is reused on the next worker response.
    """
    if st.shot_dialog_open or st.pending_shot is not None:
        return
    st.pending_shot = SHOT_FRAME_PENDING
    st.shot_requested_at = time.monotonic()
    print("[main] screenshot requested - capturing before Save As")


def freeze_screenshot_frame(st, rgba) -> bool:
    """Copy the requested result frame, then start the Save As dialog.

    Returns true only for the one frame requested by ``request_screenshot``.
    Keeping the sequencing in this module makes it testable without a worker:
    opening the dialog is structurally after the immutable frame copy (#89).
    """
    if st.pending_shot is not SHOT_FRAME_PENDING:
        return False
    st.pending_shot = None
    asked = getattr(st, "shot_requested_at", None)
    if asked is not None:
        # The click-to-frame wait. Small here + a slow dialog means the FRAME
        # was never the problem, and the next mark says where the time went.
        print(f"[main] screenshot: frame in hand "
              f"{(time.monotonic() - asked) * 1000:.0f} ms after the request")
    try:
        st.shot_rgba = rgba.copy()
    except Exception as exc:
        print(f"[main] could not freeze the screenshot frame: {exc}",
              file=sys.stderr)
        st.shot_rgba = None
        st.display.alert("No frame yet")
        return False
    if str(st.cfg.get("screenshot_mode", "ask")) == "auto":
        suffix = ".png" if str(st.cfg.get("screenshot_format", "png")) == "png" \
            else ".jpg"
        try:
            directory = _configured_directory(
                st.cfg.get("screenshot_dir"), BASE_DIR / "screenshots")
            path = _unique_media_path(directory, "neuralscreen", suffix)
            frozen = st.shot_rgba
            st.shot_rgba = None
            save_screenshot(st, path, frozen)
        except Exception as exc:
            st.shot_rgba = None
            print(f"[main] automatic screenshot failed: {exc}", file=sys.stderr)
            st.display.alert(UI_STRINGS[st.lang]["shot_fail"])
        return True
    open_save_dialog(st)
    return True


def open_save_dialog(st) -> None:
    """Show "Save as" without stalling the pipeline.

    GetSaveFileNameW is modal: in the main loop it would freeze the
    overlay on the last frame, and with a recording running the pause
    over the dialog would land in the MP4 as a still (PTS comes from
    the clock). So the dialog lives in its own thread and the path
    comes back through a queue. A second dialog is not opened - one
    window is already up.

    A configured screenshot_dir is the folder the dialog opens in,
    not a replacement for it (issue #20). ``freeze_screenshot_frame`` has
    already copied the selected image before this function is called.
    """
    if st.shot_dialog_open:
        return
    st.shot_dialog_open = True
    hwnd = st.display.get_hwnd()
    suffix = ".png" if str(st.cfg.get("screenshot_format", "png")) == "png" \
        else ".jpg"
    default_name = f"neuralscreen-{time.strftime('%Y%m%d-%H%M%S')}{suffix}"
    shot_dir = st.cfg.get("screenshot_dir")
    # The folder the dialog opens in has to exist, or the dialog silently falls
    # back to the library's own default location and the user's choice looks
    # lost (audit M2). A deleted folder, or one on a drive that is not
    # connected right now, is not an error - it just cannot be the start point.
    initial_dir = None
    if isinstance(shot_dir, str) and shot_dir.strip():
        candidate = Path(shot_dir)
        if candidate.is_dir():
            initial_dir = str(candidate)
        else:
            print(f"[main] the configured screenshot folder is not available "
                  f"({shot_dir}) - opening the dialog at the default")

    def _run() -> None:
        try:
            st.shot_paths.put(("save", dialogs.ask_save_path(
                hwnd, default_name, initial_dir,
                fallback_dir=BASE_DIR / "screenshots")))
        except Exception as exc:
            print(f"[main] the save dialog crashed: {exc}", file=sys.stderr)
            st.shot_paths.put(("save", None))

    asked = getattr(st, "shot_requested_at", None)
    if asked is not None:
        print(f"[main] screenshot: opening the dialog "
              f"{(time.monotonic() - asked) * 1000:.0f} ms after the request")
    threading.Thread(target=_run, name="save-dialog", daemon=True).start()


def drain_save_dialog(st) -> None:
    """Take the path from the dialog if the user has already answered."""
    try:
        while True:
            answer = st.shot_paths.get_nowait()
            st.shot_dialog_open = False
            if (isinstance(answer, tuple) and len(answer) == 2
                    and answer[0] in (
                        "save", "screenshot_dir", "recording_dir", "diagnostics",
                        "convert_pick", "convert_dir")):
                kind, shot_path = answer
            else:
                # Backward compatibility for tests and older producers.
                kind, shot_path = "save", answer
            if kind == "convert_pick":
                # The picker answered with the files chosen (a list; one Path
                # from an older producer). They join the queue HERE, on the
                # main thread, which is where the settings they are converted
                # with are read.
                if isinstance(shot_path, (str, Path)):
                    shot_path = [shot_path]
                if shot_path:
                    add_conversions(st, shot_path)
                continue
            if kind == "diagnostics":
                ok, detail = shot_path
                if ok:
                    print(f"[main] diagnostic package: {detail}")
                    st.display.alert(UI_STRINGS[st.lang].get(
                        "diagnostics_saved",
                        "Diagnostic package: {path}").format(path=detail),
                        duration=8.0)
                else:
                    st.display.alert(UI_STRINGS[st.lang].get(
                        "diagnostics_failed",
                        "Could not create diagnostic package"), duration=6.0)
                continue
            if kind == "convert_dir":
                # The conversion page shows the folder on its own row, so the
                # choice is its own confirmation - no alert over the panel.
                if shot_path is None:
                    continue
                st.cfg["convert_dir"] = str(shot_path)
                st.cfg["convert_dest"] = "folder"
                settings_io.save_menu_layout(st)
                st.display.menu.set_state({"convert_dir": str(shot_path),
                                           "convert_dest": "folder"})
                print(f"[main] convert_dir -> {shot_path}")
                continue
            if kind in ("screenshot_dir", "recording_dir"):
                if shot_path is None:
                    continue
                cfg_key = kind
                st.cfg[cfg_key] = str(shot_path)
                settings_io.save_menu_layout(st)
                st.display.menu.set_state({cfg_key: str(shot_path)})
                label_key = ("shot_folder_set" if kind == "screenshot_dir"
                             else "record_folder_set")
                fallback = ("Screenshot folder: {path}" if kind == "screenshot_dir"
                            else "Recording folder: {path}")
                message = UI_STRINGS[st.lang].get(label_key, fallback).format(
                    path=shot_path)
                print(f"[main] {kind} -> {shot_path}")
                st.display.alert(message)
                continue
            asked = getattr(st, "shot_requested_at", None)
            if asked is not None:
                print(f"[main] screenshot: the dialog answered "
                      f"{(time.monotonic() - asked) * 1000:.0f} ms after the "
                      f"request")
            if shot_path is None:
                st.shot_rgba = None
                print("[main] screenshot cancelled by the user")
                continue
            rgba = st.shot_rgba
            st.shot_rgba = None
            if rgba is None:
                st.display.alert("No frame yet")
                continue
            save_screenshot(st, shot_path, rgba)
    except queue.Empty:
        pass


#: The GPU recorder's frame rate. The frames cost the pipeline nothing
#: there, so the old recorder's 30 fps compromise does not apply.
GPU_RECORD_FPS = 60

#: record_codec's names -> the worker's REC codec values (#174).
REC_CODECS_BY_NAME = {"auto": protocol.REC_CODEC_AUTO, "h264": protocol.REC_CODEC_H264,
                      "hevc": protocol.REC_CODEC_HEVC, "av1": protocol.REC_CODEC_AV1}
REC_CODEC_AUTO = protocol.REC_CODEC_AUTO


def start_recorder(st, path: str):
    """The recorder for a new recording: on the GPU when that is switched on
    and the worker takes it, the old CPU path otherwise.

    The GPU recorder is the worker encoding the frame it presents - no pixel
    comes back to Python (recorder.GpuRecorder). The old one stays for two
    reasons: it is what "Record on the GPU" off asks for (it draws the open
    menu into the video, which the GPU path cannot see), and it is the
    fallback whenever the GPU one does not start - an encoder the driver
    refuses, a worker that is not there. A recording should not fail for
    want of the faster path.
    """
    worker = getattr(st, "worker", None)
    reader = getattr(st, "reader", None)
    if (bool(st.cfg.get("gpu_record", True)) and worker is not None
            and reader is not None and worker.poll() is None):
        # With HDR on, the file is what the display shows: HDR10 (the worker
        # takes it only where its frames really are HDR, and falls back to
        # SDR when no 10-bit encoder opens). NS_GREC_HDR=0 keeps it SDR.
        hdr = (bool(st.cfg.get("hdr", False))
               and os.environ.get("NS_GREC_HDR", "1") != "0")
        # The codec the user picked (#174: Premiere does not import AV1).
        # H.264 has no 10-bit NVENC encoder, so it is an SDR recording.
        codec = str(st.cfg.get("record_codec", "auto"))
        if hdr and codec == "h264":
            print("[main] recording in H.264: SDR (NVENC has no 10-bit H.264)")
            hdr = False
        try:
            return GpuRecorder(worker, reader, path, fps=GPU_RECORD_FPS,
                               audio=st.record_audio, hdr=hdr,
                               codec=REC_CODECS_BY_NAME.get(codec, REC_CODEC_AUTO))
        except Exception as exc:
            print(f"[main] GPU recording did not start ({exc}) - "
                  f"recording on the CPU instead", file=sys.stderr)
    # 30 fps, not 60: every recorded frame is a full 33 MB round-trip from
    # the worker (FRAME_FLAG_WANT_PIXELS -> pipe), and the measurement showed
    # 60 fps recording costs ~36% of the FPS (101 -> 65). Halving the frame
    # rate halves that cost; the picture quality per frame is identical.
    return VideoRecorder(path, st.width, st.height, fps=30,
                         audio=st.record_audio,
                         codec=str(st.cfg.get("record_codec", "auto")))


def begin_recording_finalization(st, *, announce: bool = True) -> bool:
    """Move the active recorder to background finalization without waiting."""
    rec = getattr(st, "recorder", None)
    if rec is None:
        return False
    if getattr(st, "recording_finalizer", None) is not None:
        raise RuntimeError("a recording is already finalizing")
    st.recorder = None
    rec.finish()
    st.recording_finalizer = rec
    st.recording_finalize_deadline = (
        time.monotonic() + float(rec.FINISH_TIMEOUT_S))
    print(f"[main] recording finalizing: {rec.path}")
    if announce:
        st.display.alert(UI_STRINGS[st.lang].get(
            "record_finalizing", "Finalizing recording..."))
    return True


def _recording_metadata(rec, result=None) -> dict:
    return {
        "container": "MP4",
        "codec": str(getattr(rec, "codec", "unknown")),
        "fps": float(getattr(rec, "fps", 0.0)),
        "audio": bool(getattr(rec, "audio_enabled", False)),
        "path": str((getattr(result, "path", None)
                     if result is not None else None) or rec.path),
        "status": str((getattr(result, "status", None)
                       if result is not None else rec.status).value),
    }


def poll_recording_finalizer(st) -> None:
    """Publish one terminal recording result; never wait on the UI thread."""
    rec = getattr(st, "recording_finalizer", None)
    if rec is None:
        return
    result = rec.wait(0)
    deadline = float(getattr(st, "recording_finalize_deadline", 0.0) or 0.0)
    if result is None and deadline and time.monotonic() >= deadline:
        try:
            rec.close(timeout=0)
        except RecordingError:
            pass
        result = rec.result
    if result is None:
        return

    metadata = _recording_metadata(rec, result)
    st.last_recording = metadata
    st.recording_finalizer = None
    st.recording_finalize_deadline = 0.0
    audio = "AAC" if metadata["audio"] else "no audio"
    detail = (f"{metadata['container']} | {metadata['codec']} | "
              f"{metadata['fps']:g} fps | {audio}")
    if result.status is RecordingStatus.PUBLISHED:
        print(f"[main] recording published: {metadata['path']} | {detail} | "
              f"{rec.written} frames, {rec.duration_ms / 1000.0:.1f}s, "
              f"dropped {rec.dropped}")
        # A GPU recording the worker ended by itself (a failed write, a
        # worker that died), or a CPU one whose encoder failed, is published
        # with what reached the disk - and the user is told it is shorter
        # than they asked for.
        cut = bool(getattr(rec, "cut_short", False))
        if cut:
            print("[main] the recording was cut short", file=sys.stderr)
        st.display.alert(UI_STRINGS[st.lang].get(
            "record_saved_cut" if cut else "record_saved",
            "Recording saved: {path}").format(path=metadata["path"]))
        return

    error = result.error
    stage = getattr(error, "stage", "finalize")
    partial = metadata["path"] if result.path else "—"
    print(f"[main] recording failed at {stage}: {error}; partial={partial}",
          file=sys.stderr)
    st.display.alert(UI_STRINGS[st.lang].get(
        "record_failed_stage", "Recording failed ({stage}); partial: {path}").format(
            stage=stage, path=partial))


#: Which title each folder picker carries: (strings key, English fallback).
_FOLDER_PICKERS = {
    "screenshot_dir": ("select_shot_dir", "Select the screenshot folder"),
    "recording_dir": ("select_record_dir", "Select the recording folder"),
    "convert_dir": ("select_convert_dir",
                    "Select the folder for converted files"),
}


def open_folder_picker(st, kind: str) -> None:
    """Open one media-directory picker and return a tagged queue result."""
    if kind not in _FOLDER_PICKERS or st.shot_dialog_open:
        return
    st.shot_dialog_open = True
    hwnd = st.display.get_hwnd()
    title_key, fallback = _FOLDER_PICKERS[kind]
    title = UI_STRINGS[st.lang].get(title_key, fallback)

    def _pick_dir() -> None:
        try:
            selected = dialogs.pick_directory(hwnd, title)
        except Exception as exc:
            print(f"[main] folder picker crashed: {exc}", file=sys.stderr)
            selected = None
        st.shot_paths.put((kind, selected))

    threading.Thread(target=_pick_dir, name="folder-picker", daemon=True).start()


def convert_settings(st) -> "convert_jobs.ConvertSettings":
    """What a file joining the queue NOW would be converted with.

    Read here, on the main thread, because this is where the live state is
    written: the queue's runner thread only ever sees this frozen copy. The
    look is the one the panel shows - the sliders, the profile, Boost and
    the cascade - and the output choices are the conversion page's own.
    """
    cfg = st.cfg
    out_dir = None
    if cfg.get("convert_dest") == "folder":
        out_dir = str(_configured_directory(cfg.get("convert_dir"),
                                            BASE_DIR / "converted"))
    return convert_jobs.ConvertSettings(
        params=dict(st.params),
        work_scale=float(st.work_scale),
        nr_small=bool(st.nr_small),
        nr_passes=int(getattr(st, "nr_passes", 1) or 1),
        flow_preset=str(cfg.get("flow_preset", "fast")),
        out_dir=out_dir,
        codec=str(cfg.get("convert_codec", "auto")),
        quality=str(cfg.get("convert_quality", "high")),
        image_format=str(cfg.get("convert_image_format", "keep")),
        copy_audio=cfg.get("convert_audio", True) is not False)


def add_conversions(st, paths) -> None:
    """Queue files - from the picker or dropped on the panel - and say so."""
    queue = getattr(st, "convert_queue", None)
    if queue is None:
        return
    s = UI_STRINGS[st.lang]
    try:
        settings = convert_settings(st)
    except OSError as exc:
        # The chosen folder cannot be created (a drive that is gone): the
        # files are not queued, and the reason is the folder, not the files.
        print(f"[main] the conversion folder is not usable: {exc}",
              file=sys.stderr)
        st.display.alert(s.get("convert_err_denied",
                               "cannot write there - pick a folder below"))
        return
    added, refused = queue.add(paths, settings)
    for name, reason in refused:
        print(f"[main] not queued for conversion: {name} ({reason})")
    if refused:
        st.display.alert(s.get(
            "convert_refused",
            "Not added ({n}): unsupported format or already queued").format(
                n=len(refused)))
    elif added and getattr(st.display.menu, "page", "") != "convert":
        # With the page open the new rows ARE the confirmation.
        st.display.alert(s.get("convert_added",
                               "Added to the conversion queue: {n}").format(
                                   n=len(added)))
    if added:
        print(f"[main] queued {len(added)} file(s) for conversion")


def pick_convert_files(st) -> None:
    """The "Add files" picker, off the UI thread (it is modal)."""
    if st.shot_dialog_open:
        return
    # A CONSTANT start folder, on purpose: Windows reopens the dialog where
    # the user last picked from whenever it is handed the same folder as the
    # first time, so this is where the very first visit starts and nothing
    # more (see dialogs.ask_open_paths).
    # Worked out BEFORE the dialog flag is raised: a recording folder on a
    # drive that is gone makes mkdir raise, and a raise after the flag left
    # it up for the session - screenshots, the folder pickers and this
    # picker all refused silently until a restart.
    try:
        start_dir = str(_configured_directory(st.cfg.get("recording_dir"),
                                              BASE_DIR / "recordings"))
    except OSError as exc:
        print(f"[main] the recording folder is unavailable ({exc}) - the "
              "picker opens where Windows last left it", file=sys.stderr)
        start_dir = None
    st.shot_dialog_open = True
    # pygame is not thread-safe: the handle is read here, on the main thread.
    hwnd = st.display.get_hwnd()
    title = UI_STRINGS[st.lang].get("convert_dialog",
                                    "Choose images or videos to convert")

    def _pick() -> None:
        try:
            chosen = dialogs.ask_open_paths(hwnd, start_dir, title)
        except Exception as exc:
            print(f"[main] the convert picker crashed: {exc}", file=sys.stderr)
            chosen = []
        st.shot_paths.put(("convert_pick", chosen))

    threading.Thread(target=_pick, name="convert-picker", daemon=True).start()


def convert_row_action(st, name: str) -> None:
    """A row's button: "convert_job:<id>:<stop|remove|show|retry>"."""
    queue = getattr(st, "convert_queue", None)
    if queue is None:
        return
    try:
        _prefix, job_id, what = name.split(":", 2)
        job_id = int(job_id)
    except ValueError:
        return
    settings = None
    if what == "retry":
        try:
            settings = convert_settings(st)
        except OSError:
            settings = None
    if queue.act(job_id, what, settings) and what == "show":
        # Explorer opens UNDER the overlay, and with the menu open every
        # click lands on the panel - the window it just opened would be on
        # screen and out of reach. Showing a file is leaving the panel.
        apply_menu_action(st, ("button", "close"))


def service_conversions(st) -> None:
    """Once per loop: announce what finished, and publish the queue's state.

    One file finished: its result. Several: one line for the batch, when the
    queue has run dry - an alert per file would bury each other. A file
    stopped by hand says nothing: the row already reads "stopped".
    """
    queue = getattr(st, "convert_queue", None)
    if queue is None:
        return
    s = UI_STRINGS[st.lang]
    finished = queue.pop_finished()
    batch = getattr(st, "convert_batch", None)
    if batch is None:
        batch = st.convert_batch = []
    batch.extend(job for job in finished
                 if job.status != convert_jobs.CANCELLED)
    summary = queue.summary()
    if batch and not summary["busy"]:
        done = [job for job in batch if job.status == convert_jobs.DONE]
        if len(batch) == 1 and done:
            st.display.alert(s.get("convert_done", "Converted: {path}").format(
                path=done[0].output), duration=8.0)
        elif len(batch) == 1:
            reason = s.get(f"convert_err_{batch[0].error or 'unknown'}",
                           s.get("convert_err_unknown", "failed"))
            st.display.alert(s.get(
                "convert_failed", "Conversion failed: {details}").format(
                    details=f"{batch[0].source.name} - {reason}"), duration=8.0)
        else:
            st.display.alert(s.get(
                "convert_batch_done", "Converted {done} of {total} files").format(
                    done=len(done), total=len(batch)), duration=8.0)
        batch.clear()
    st.convert_busy = summary["busy"]
    st.convert_progress = (summary["fraction"] if summary["running"]
                           else None)
    st.convert_status = (
        s.get("convert_working", "Converting {name}...").format(
            name=summary["running"])
        + (f"  {int(summary['fraction'] * 100)}%" if summary["fraction"] else "")
        if summary["running"] else "")


def create_diagnostics(st) -> None:
    """Build a sanitized support ZIP off the UI thread and report its path."""
    if st.shot_dialog_open:
        return
    st.shot_dialog_open = True
    st.display.alert(UI_STRINGS[st.lang].get(
        "diagnostics_working", "Creating diagnostic package..."))

    def _run() -> None:
        try:
            from compatibility_runtime import create_support_bundle
            result = (True, str(create_support_bundle(st, stage="manual")))
        except Exception as exc:
            print(f"[main] diagnostic package failed: {exc}", file=sys.stderr)
            result = (False, f"{type(exc).__name__}: {exc}")
        st.shot_paths.put(("diagnostics", result))

    threading.Thread(target=_run, name="diagnostic-bundle", daemon=True).start()


def open_support_folder(st) -> None:
    """Show the folder the diagnostic packages are written to (#196).

    The packages land in ``support-bundles/`` under the program's own folder,
    which a user could only find by hunting for the shortcut's location. The
    folder is created first: on a fresh install it does not exist until the
    first package is built.
    """
    try:
        from compatibility_runtime import SUPPORT_DIR
        SUPPORT_DIR.mkdir(parents=True, exist_ok=True)
        os.startfile(str(SUPPORT_DIR))  # noqa: S606 - a folder in Explorer
        print(f"[main] diagnostic package folder: {SUPPORT_DIR}")
    except Exception as exc:
        print(f"[main] could not open the diagnostic package folder: {exc}",
              file=sys.stderr)
        st.display.alert(UI_STRINGS[st.lang].get(
            "diagnostics_open_failed",
            "Could not open the folder with diagnostic packages"),
            duration=6.0)


def _window_action_hwnd(value) -> int:
    """Read HWND from the action identity, never from a displayed title."""
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    if isinstance(value, dict) and "hwnd" in value:
        return int(value["hwnd"])
    if isinstance(value, (tuple, list)) and value:
        return int(value[0])

    # Pre-1.13 menus emitted one combined identity token.  Keep that narrow
    # upgrade path, but new payloads/actions always carry an integer HWND and
    # titles containing colons never enter this branch.
    prefix, marker, _title = str(value).partition(": ")
    if not marker:
        raise ValueError("window action has no HWND")
    return int(prefix, 16)


def _hotkey_owner(st, parsed, cmd: str) -> str | None:
    """The command that already has this combination, or None.

    Compared without MOD_NOREPEAT: parse_binding adds it to every binding,
    and a key is the same key with or without it.
    """
    from hotkeys import MOD_NOREPEAT
    mods, vk = parsed
    for other_mods, other_vk, other_cmd, _name in (st.hotkey_bindings or {}).values():
        if other_cmd == cmd:
            continue
        if other_vk == vk and (other_mods & ~MOD_NOREPEAT) == (mods & ~MOD_NOREPEAT):
            return other_cmd
    return None


def update_ui_protection(st) -> None:
    """Frame Generation's interface protection, once per frame (v2.6.0).

    While FG runs and the setting is on, the still-interface rectangles of the
    latest gray frame go to the worker - only when they change; otherwise an
    empty list, once, so a worker never keeps protecting a stale place.

    Called on every pass of the main loop: a failure in it is logged and
    shown once and turns the protection off for the session (#177: a
    ValueError here ended the program the moment FG came on)."""
    if getattr(st, "ui_protect_broken", False):
        return
    if run_contained(st, "the interface protection",
                     lambda: _update_ui_protection(st) or True) is not True:
        st.ui_protect_broken = True
        print("[main] interface protection: off for this session after the "
              "failure above", file=sys.stderr)


def _update_ui_protection(st) -> None:
    worker = getattr(st, "worker", None)
    if worker is None or worker.poll() is not None:
        return
    want = (bool(st.cfg.get("fg_ui_protect", False))
            and bool(st.cfg.get("frame_generation", False))
            and bool(getattr(st, "gray_active", False)))
    rects = []
    if want:
        if getattr(st, "ui_detector", None) is None:
            st.ui_detector = UiDetector()
        gray = st.shm.read_gray() if getattr(st, "shm", None) is not None else None
        if gray is not None:
            rects = st.ui_detector.update(gray)
    elif getattr(st, "ui_detector", None) is not None:
        st.ui_detector.reset()
    sent = (worker.pid, tuple(rects))
    last = getattr(st, "ui_rects_sent", None)
    if last == sent:
        return
    if not rects and (last is None or last[0] != worker.pid):
        st.ui_rects_sent = sent   # a new worker starts with nothing protected
        return
    try:
        protocol.send_ui_rects(worker, rects)
        st.ui_rects_sent = sent
    except Exception as exc:
        print(f"[main] the interface rectangles did not reach the worker ({exc})",
              file=sys.stderr)


def toggle_borderless(st) -> None:
    """The processed window without its frame over its monitor, or back (#176).

    What was taken is kept per window and put back on the second click, and
    for every window still borderless when NeuralScreen exits
    (restore_borderless)."""
    hwnd = getattr(st, "window_hwnd", None)
    if not hwnd:
        return
    saved = getattr(st, "borderless_saved", None)
    if saved is None:
        saved = st.borderless_saved = {}
    if hwnd in saved:
        borderless_mod.restore(hwnd, saved.pop(hwnd))
        print(f"[main] window 0x{hwnd:X}: frame restored")
    else:
        taken = borderless_mod.make_borderless(hwnd)
        if taken is None:
            print(f"[main] window 0x{hwnd:X} is gone - nothing to make borderless",
                  file=sys.stderr)
            return
        saved[hwnd] = taken
        print(f"[main] window 0x{hwnd:X}: borderless over its monitor "
              f"(was {taken.rect}, style 0x{taken.style & 0xFFFFFFFF:08X})")
    try:
        st.display.menu.set_state({"borderless": hwnd in saved})
    except AttributeError:
        pass


def restore_borderless(st) -> None:
    """Every window still borderless gets its frame back (#176) - on exit."""
    saved = getattr(st, "borderless_saved", None) or {}
    for hwnd, taken in list(saved.items()):
        try:
            borderless_mod.restore(hwnd, taken)
        except Exception as exc:  # noqa: BLE001 - the exit goes on
            print(f"[main] window 0x{hwnd:X}: frame not restored ({exc})",
                  file=sys.stderr)
        saved.pop(hwnd, None)


def update_window_follow(st, now: float | None = None) -> None:
    """Window mode follows the focused window (#157, app/window_follow.py).

    Looked at four times a second while the setting is on and a live switch
    is possible: window mode, NR capturing, no recording, no menu, no switch
    under way. A followable window that keeps the focus long enough is
    switched to; a window that is not followable is logged once, with why.

    Called on every pass of the main loop, outside the menu's containment: a
    failure here (a switch that raises, a Win32 query) is logged and shown
    once and turns the following off for the session, instead of reaching
    main's top-level handler and closing the program."""
    if getattr(st, "focus_broken", False):
        return
    if run_contained(st, "following the focused window",
                     lambda: _update_window_follow(st, now) or True) is not True:
        st.focus_broken = True
        print("[main] follow: off for this session after the failure above",
              file=sys.stderr)


def _update_window_follow(st, now: float | None) -> None:
    follower = getattr(st, "focus_follower", None)
    if not st.cfg.get("window_follow", False):
        if follower is not None:
            follower.reset()
        return
    current = getattr(st, "window_hwnd", None)
    worker = getattr(st, "worker", None)
    if (not current or worker is None or worker.poll() is not None
            or not getattr(st, "dda_mode", False) or getattr(st, "off_suspended", False)
            or getattr(st, "recorder", None) is not None or st.display.menu.visible
            or st.display.is_switch_active()):
        if follower is not None:
            follower.reset()
        return
    now = time.monotonic() if now is None else now
    if now - (getattr(st, "focus_checked_at", None) or float("-inf")) < window_follow.CHECK_S:
        return
    st.focus_checked_at = now
    if follower is None:
        follower = st.focus_follower = window_follow.FocusFollower()
    focused = window_follow.focused_window()
    info = None
    if getattr(st, "focus_failed", None) not in (None, focused):
        st.focus_failed = None          # the focus left it: it may be tried again
    if focused and focused != int(current):
        info = window_follow.window_info(focused, int(current))
        reason = window_follow.why_not(info)
        if reason is None and focused == getattr(st, "focus_failed", None):
            reason = "it could not be captured - not again until the focus leaves it"
        if reason is None and not pipeline.live_switch_possible(st, focused):
            # Only the live switch is followed: anything else is a rebuild
            # (and a veil) for a focus change.
            reason = "the live switch cannot take it (a rebuild would)"
        if reason is not None:
            if getattr(st, "focus_skipped", None) != focused:
                st.focus_skipped = focused
                print(f"[main] follow: not taking 0x{focused:X} "
                      f"({info.process or '?'}, {info.cls or '?'}): {reason}")
            focused = 0
    target = follower.update(now, focused, int(current))
    if target and info is not None:
        print(f"[main] follow: 0x{target:X} ({info.process or '?'}, {info.cls or '?'}) "
              f"kept the focus {window_follow.DWELL_S:g} s - capturing it")
        pipeline.switch_window(st, target, veil=False)
        if getattr(st, "window_hwnd", None) != target:
            # Refused (a protected or elevated window, a failed probe): the
            # switch said so once; retrying every 8 s would say it forever.
            st.focus_failed = target
            print(f"[main] follow: 0x{target:X} was not taken - "
                  f"not again until the focus leaves it")


def send_badge_state(st) -> None:
    """Name the rate badge to a worker that has not heard of it, and hand the
    badge to the display while the worker presents (app/badge.py)."""
    present = bool(getattr(st, "present_mode", False))
    if present and getattr(st, "badge", None) is None:
        try:
            st.badge = BadgeChannel()
        except Exception as exc:   # no mapping: the HUD layer draws it, as before
            print(f"[main] the rate badge stays on the HUD layer ({exc})", file=sys.stderr)
            st.badge = False
    channel = st.badge if present and st.badge else None
    if getattr(st, "display", None) is not None:
        st.display.badge_out = channel
    worker = getattr(st, "worker", None)
    if (channel is None or worker is None or worker.poll() is not None
            or getattr(st, "badge_pid", None) == worker.pid):
        return
    try:
        protocol.send_badge(worker, channel.name)
        st.badge_pid = worker.pid
    except Exception as exc:
        print(f"[main] the rate badge did not reach the worker ({exc})", file=sys.stderr)


def lens_wanted(cfg: dict) -> bool:
    """Whether a worker has to be told LENS: the camera on, or the colour
    moved off zero - the grading runs with the camera off (#164), so a new
    worker that only hears LENS for the camera loses it."""
    if cfg.get("lens"):
        return True
    for key in settings_io.LENS_SIGNED_KEYS:
        try:
            if abs(float(cfg.get(key, 0.0))) >= 0.005:
                return True
        except (TypeError, ValueError):
            continue
    return False


def send_lens_state(st) -> None:
    """Tell the running worker the lens settings in the config - if one runs.

    Not waited for: the worker answers LNAK and the reader drops it. A worker
    that is not running is told by the main loop once it is (keyed on its
    pid, like the pass count), so nothing is lost here.
    """
    worker = getattr(st, "worker", None)
    if (getattr(st, "worker_failed", False) or worker is None
            or worker.poll() is not None):
        return
    try:
        protocol.send_lens(worker, bool(st.cfg.get("lens", False)),
                           float(st.cfg.get("lens_fov", settings_io.LENS_FOV_DEFAULT)),
                           float(st.cfg.get("lens_noise", settings_io.LENS_NOISE_DEFAULT)),
                           bend=st.cfg.get("lens_bend", True) is not False,
                           vignette=float(st.cfg.get("lens_vignette", 0.0)),
                           aberration=float(st.cfg.get("lens_aberration", 0.0)),
                           sensor=float(st.cfg.get("lens_sensor", 0.0)),
                           soft=float(st.cfg.get("lens_soft", 0.0)),
                           saturation=float(st.cfg.get("lens_saturation", 0.0)),
                           exposure=float(st.cfg.get("lens_exposure", 0.0)),
                           contrast=float(st.cfg.get("lens_contrast", 0.0)),
                           warmth=float(st.cfg.get("lens_warmth", 0.0)),
                           tint=float(st.cfg.get("lens_tint", 0.0)))
        st.lens_pid = worker.pid
    except Exception as exc:
        print(f"[main] the lens settings did not go through ({exc})", file=sys.stderr)


def _send_per_pass_now(st, params, *, enabled: bool, wait: bool = True) -> None:
    """Send the second set to the running worker - if there is one to send to.

    After the restart budget runs out the worker is shut down (its stdin is
    closed) while the menu stays usable, and a per-pass control moved in that
    state wrote into the closed pipe: ValueError, unhandled, the program
    closed. The set is kept on st and in the config either way; the next
    worker is told it by _send_per_pass_if_any after its first RNSZ.
    """
    worker = getattr(st, "worker", None)
    if (getattr(st, "worker_failed", False) or worker is None
            or worker.poll() is not None):
        print("[main] the per-pass parameters wait for a running worker")
        return
    try:
        pipeline.send_per_pass(worker, params, enabled=enabled)
        if wait:
            st.reader.wait_per_pass(timeout=pipeline.RACK_TIMEOUT)
    except Exception as exc:
        print(f"[main] the per-pass parameters did not go through ({exc})",
              file=sys.stderr)


def run_contained(st, what: str, fn, *args):
    """Run one dispatcher step for the main loop; a failure is not fatal.

    Every handler exception used to travel up to main's top-level handler and
    end the program: a click in a state nobody had tried - a per-pass slider
    after the worker failed (a write into its closed stdin), a monitor switch
    whose fallback capture could not open during a dock change, the GPU
    revert's rebuild - closed NeuralScreen with the picture gone. The failure
    is now logged with its traceback and shown, and the loop goes on; the
    next frame's own checks restart what the failed step left down.

    Only the main loop goes through here. apply_menu_action and
    drain_commands themselves still raise, so the tests that drive every
    control through them still see a crash as a crash.
    Returns what `fn` returned, or None when it raised.
    """
    try:
        return fn(*args)
    except Exception as exc:
        print(f"[main] {what} failed: {exc!r}", file=sys.stderr)
        traceback.print_exc()
        try:
            st.display.alert(UI_STRINGS[st.lang].get(
                "action_failed",
                "That did not work - the details are in NeuralScreen.log"))
        except Exception:
            pass
        return None


def _tray_is_home(st) -> bool:
    """With "Minimise to tray" on, the tray is where the program lives (#171):
    a menu opened from it does not bring the taskbar button back, and any
    close of the menu - the header's minimise, Esc, Num2 - leaves the program
    in the tray. Only while there is a tray icon to come back from."""
    tray = getattr(st, "tray", None)
    cfg = getattr(st, "cfg", None) or {}
    return (bool(cfg.get("tray_on_minimise", False)) and tray is not None
            and tray.alive() and getattr(st, "taskbar", None) is not None)


def _menu_closed_to_tray(st) -> None:
    """After a close of the menu: back to the tray when it is home (#171)."""
    if _tray_is_home(st) and not getattr(st, "in_tray", False):
        st.taskbar.set_visible(False)
        st.in_tray = True
        print("[main] menu closed - back to the tray (Minimise to tray is on)")


def _give_back_focus(st) -> None:
    """After a menu close: the window the user was in gets the keyboard back.

    The panel takes the focus on the user's first click and a close does not
    give it away - the layer turns click-through, but it stays foreground,
    and what the user types next lands in our queue. st.last_foreground is
    the last focused window that was not ours (main samples it every frame).
    """
    get_hwnd = getattr(st.display, "get_hwnd", None)
    target = getattr(st, "last_foreground", 0)
    if get_hwnd is None or not target:
        return
    try:
        if give_back_foreground(get_hwnd(), target):
            print(f"[main] menu closed: the foreground goes back to "
                  f"0x{int(target):X}")
    except Exception as exc:
        print(f"[main] could not give the foreground back: {exc}",
              file=sys.stderr)


def apply_menu_action(st, action: tuple) -> None:
    """A menu action -> a real setting.

    The menu changes nothing on its own: it reports what the user
    wants and the decision is taken here, where params and cfg live.
    """
    kind = action[0]
    if kind == "nr":
        st.tray_commands.put("toggle")
    elif kind == "nr_res":
        # How much resolution the network sees. The slider is only offered
        # while Boost is on, so every position is a real work resolution;
        # whether the reduced mode runs at all is the switch's business.
        want = min(settings_io.work_scale_cap(st), float(action[1]))
        _scale, profile, params = settings_io.queued_apply(st)
        pipeline.request_apply(st, want, profile, params, new_small=True)
    elif kind == "split":
        # No need to recreate the worker: the wipe position rides in
        # every frame's header.
        st.split_pos = min(1.0, max(0.0, float(action[1])))
    elif kind == "toggle" and action[1] == "lens":
        # The camera: a command of its own, applied to the next frame,
        # nothing rebuilt. Written through on the menu's close like the
        # sliders; a new worker is told by the main loop (send_lens_state).
        st.cfg["lens"] = not bool(st.cfg.get("lens", False))
        print(f"[main] camera {'on' if st.cfg['lens'] else 'off'}")
        st.display.menu.set_state({"lens": st.cfg["lens"]})
        send_lens_state(st)
    elif kind == "toggle" and action[1] == "lens_bend":
        # The fisheye within the camera - off leaves the noise, vignette and
        # the rest over an unbent picture (#159).
        st.cfg["lens_bend"] = st.cfg.get("lens_bend", True) is False
        print(f"[main] fisheye {'on' if st.cfg['lens_bend'] else 'off'} "
              f"({float(st.cfg.get('lens_fov', settings_io.LENS_FOV_DEFAULT)):.0f} degrees)")
        st.display.menu.set_state({"lens_bend": st.cfg["lens_bend"]})
        send_lens_state(st)
    elif kind == "lens_fov":
        try:
            fov = float(action[1])
        except (TypeError, ValueError):
            return
        st.cfg["lens_fov"] = float(min(settings_io.LENS_FOV_MAX,
                                       max(settings_io.LENS_FOV_MIN, round(fov))))
        send_lens_state(st)
    elif kind == "lens_noise":
        try:
            noise = float(action[1])
        except (TypeError, ValueError):
            return
        if noise != noise:
            return
        st.cfg["lens_noise"] = round(min(1.0, max(0.0, noise)), 2)
        send_lens_state(st)
    elif kind in settings_io.LENS_SIGNED_KEYS:
        # #164: the colour, -1..1 with 0 as it is.
        try:
            amount = float(action[1])
        except (TypeError, ValueError):
            return
        if amount != amount:
            return
        st.cfg[kind] = round(min(1.0, max(-1.0, amount)), 2)
        send_lens_state(st)
    elif kind in settings_io.LENS_AMOUNT_KEYS:
        try:
            amount = float(action[1])
        except (TypeError, ValueError):
            return
        if amount != amount:
            return
        st.cfg[kind] = round(min(1.0, max(0.0, amount)), 2)
        send_lens_state(st)
    elif kind == "toggle" and action[1] == "boost":
        # Boost: run the network at the work resolution instead of the full
        # frame, and composite its edit back onto the native 1:1 picture.
        # The work scale is NOT touched here - it is the user's setting and
        # has to survive the switch going off and on again, so the slider
        # comes back where it was left.
        # The user's latest intent, not the state that is still running: the
        # apply is debounced, so two quick clicks would otherwise both read
        # the old value and both ask for the same one (#115).
        want = not settings_io.queued_small(st)
        scale, profile, params = settings_io.queued_apply(st)
        if want:
            scale = min(settings_io.work_scale_cap(st), scale)
        pipeline.request_apply(st, scale, profile, params, new_small=want)
    elif kind == "toggle" and action[1] == "open_on_start":
        st.startup_menu = not st.startup_menu
        settings_io.save_menu_layout(st)
        print(f"[main] menu at startup: {'yes' if st.startup_menu else 'no'}")
    elif kind == "toggle" and action[1] == "autostart":
        # Autostart with Windows (HKCU Run). The state lives in the
        # registry, not in the config - read it and invert.
        new_state = not _autostart_enabled()
        if _set_autostart(new_state):
            print(f"[main] autostart with Windows: {'on' if new_state else 'off'}")
            st.display.alert(UI_STRINGS[st.lang].get(
                "autostart_on" if new_state else "autostart_off",
                "Autostart ON" if new_state else "Autostart OFF"))
        else:
            st.display.alert(UI_STRINGS[st.lang].get("autostart_err", "Autostart failed"))
    elif kind == "toggle" and action[1] in ("tray_on_minimise", "tray_on_close"):
        # A switch arrives as ("toggle", name) - the name is action[1], never
        # the kind. Written as its own `kind` at first, these two clicks fell
        # into the generic toggle branch and were dropped in silence: the
        # cells simply did not react (user, 20.09).
        name = action[1]
        st.cfg[name] = not bool(st.cfg.get(name, False))
        # The window procedure runs on its own thread and must not read the
        # config, so both answers are pushed to it on every change.
        tb = getattr(st, "taskbar", None)
        if tb is not None:
            tb.to_tray_on_minimise = bool(st.cfg.get("tray_on_minimise", False))
            tb.to_tray_on_close = bool(st.cfg.get("tray_on_close", False))
        settings_io.save_menu_layout(st)
        print(f"[main] {name}: {'on' if st.cfg[name] else 'off'}")
    elif kind == "toggle" and action[1] == "window_follow":
        st.cfg["window_follow"] = not bool(st.cfg.get("window_follow", False))
        st.display.menu.set_state({"window_follow": st.cfg["window_follow"]})
        settings_io.save_menu_layout(st)
        print(f"[main] follow the focused window: "
              f"{'on' if st.cfg['window_follow'] else 'off'}")
    elif kind == "toggle" and action[1] == "dim_on_rebuild":
        st.cfg["dim_on_rebuild"] = not (st.cfg.get("dim_on_rebuild", True) is not False)
        st.display.dim_on_rebuild = st.cfg["dim_on_rebuild"]
        st.display.menu.set_state({"dim_on_rebuild": st.cfg["dim_on_rebuild"]})
        settings_io.save_menu_layout(st)
        print(f"[main] dim while rebuilding: {'on' if st.cfg['dim_on_rebuild'] else 'off'}")
    elif kind == "toggle" and action[1] == "fg_ui_protect":
        # FG's interface protection: the frame loop sends the rectangles
        # (update_ui_protection) and an empty list once it is off.
        st.cfg["fg_ui_protect"] = not bool(st.cfg.get("fg_ui_protect", False))
        st.display.menu.set_state({"fg_ui_protect": st.cfg["fg_ui_protect"]})
        print(f"[main] FG interface protection: "
              f"{'on' if st.cfg['fg_ui_protect'] else 'off'}")
    elif kind == "toggle" and action[1] in ("fg_lite", "fg_match_display"):
        # FG Lite (DLSS-G preset C) and the multiplier matched to the display:
        # both ride in every frame header (main.py), so the next frame applies
        # them - the worker recreates FG for a Lite change, as for a new step.
        key = action[1]
        st.cfg[key] = not bool(st.cfg.get(key, False))
        st.display.menu.set_state({key: st.cfg[key]})
        settings_io.save_menu_layout(st)
        print(f"[main] FG {'lite' if key == 'fg_lite' else 'matched to the display'}: "
              f"{'on' if st.cfg[key] else 'off'}")
    elif kind == "toggle" and action[1] == "keep_speed_when_hidden":
        # #137: the background-speed opt-out. Applied at once rather than at
        # the next frame loop tick, so the switch and the two processes never
        # disagree about what is in force.
        st.cfg["keep_speed_when_hidden"] = not bool(
            st.cfg.get("keep_speed_when_hidden", True))
        if st.cfg["keep_speed_when_hidden"]:
            power.apply_both(st, True)
        else:
            power.apply_both(st, False)
        settings_io.save_menu_layout(st)
        print(f"[main] keep_speed_when_hidden: "
              f"{'on' if st.cfg['keep_speed_when_hidden'] else 'off'}")
    elif kind == "toggle" and action[1] == "hotkeys_enabled":
        # The master switch (#134). Off releases every binding for good -
        # unlike the suspend the menu uses while it waits for a rebind key,
        # which is always paired with a resume and lasts a moment. Written to
        # the config like the other switches, so "set and forget" survives a
        # restart, and the controller is told right away so the keys are back
        # in the hands of the game without waiting for one.
        was_on = st.cfg.get("hotkeys_enabled", True) is not False
        on = not was_on
        st.cfg["hotkeys_enabled"] = on
        st.hotkeys.set_enabled(on)
        settings_io.save_menu_layout(st)
        # Report the state the hotkey thread actually reached, not the one we
        # asked for: a switch that says "off" while the keys are still held
        # would be worse than no switch at all.
        done = getattr(st.hotkeys, "wait_enabled", None)
        settled = done(0.5) if done is not None else True
        print(f"[main] global hotkeys: {'on' if on else 'off'} "
              f"({len(getattr(st.hotkeys, 'registered', []))} registered"
              f"{'' if settled else ', not settled yet'})")
    elif kind == "toggle" and action[1] == "rec_indicator":
        # The recording indicator outside the menu: a config flag,
        # the HUD reads it on every redraw.
        st.cfg["rec_indicator"] = not bool(st.cfg.get("rec_indicator", True))
        settings_io.save_menu_layout(st)
        print(f"[main] recording indicator: {'on' if st.cfg['rec_indicator'] else 'off'}")
    elif kind == "toggle" and action[1] == "gpu_record":
        # How the NEXT recording is made; one already running keeps its path.
        st.cfg["gpu_record"] = not bool(st.cfg.get("gpu_record", True))
        settings_io.save_menu_layout(st)
        print(f"[main] record on the GPU: "
              f"{'on' if st.cfg['gpu_record'] else 'off'}")
    elif kind == "toggle" and action[1] == "frame_generation":
        st.cfg["frame_generation"] = not bool(st.cfg.get("frame_generation", False))
        # A fresh attempt re-arms the refusal alert: if the runtime says no
        # again, the user is told again (issue #76 - the silent ON).
        if st.cfg["frame_generation"]:
            st.fg_alerted = False
        settings_io.save_menu_layout(st)
    elif kind == "frame_multiplier":
        st.cfg["frame_multiplier"] = min(settings_io.FG_MULTIPLIER_MAX, max(2, int(action[1])))
        # A different multiplier is a fresh attempt at the feature: if the
        # runtime refused the previous one, it gets to answer again (issue
        # #82 - 2x may work where 3x does not).
        if st.cfg.get("frame_generation"):
            st.fg_alerted = False
        settings_io.save_menu_layout(st)
    elif kind == "frame_limit_mode":
        mode = str(action[1])
        if mode in settings_io.FRAME_LIMIT_MODES:
            st.cfg["frame_limit_mode"] = mode
            settings_io.save_menu_layout(st)
            print(f"[main] frame limit: "
                  f"{settings_io.frame_limit_fps(st.cfg) or 'unlimited'}")
    elif kind == "frame_limit_custom":
        try:
            value = int(action[1])
        except (TypeError, ValueError, OverflowError):
            return
        st.cfg["frame_limit_custom"] = min(
            settings_io.FRAME_LIMIT_CUSTOM_MAX,
            max(settings_io.FRAME_LIMIT_CUSTOM_MIN, value))
        settings_io.save_menu_layout(st)
        print(f"[main] custom frame limit: {st.cfg['frame_limit_custom']} fps")
    elif kind == "toggle" and action[1] == "spout":
        # The Spout2 bridge: the worker reads NS_SPOUT only at startup,
        # so the toggle goes through a worker restart (pipeline.apply_spout
        # owns the whole path, including the config write).
        pipeline.apply_spout(st, not bool(st.cfg.get("spout", False)))
    elif kind == "toggle" and action[1] == "hdr":
        # HDR compatibility: NS_HDR is read once per worker process too,
        # and it decides the capture format, so this is a restart as well.
        pipeline.apply_hdr(st, not bool(st.cfg.get("hdr", False)))
    elif kind == "toggle" and action[1] == "pass_params":
        # The second parameter set for passes 2..N. Off clears the key
        # entirely, which is not the same as setting it to the main values:
        # "no set" survives a profile change (every pass follows the profile),
        # while a stored copy of the current numbers would freeze pass 2 at
        # whatever the sliders happened to be when the switch was flipped.
        #
        # On seeds the set FROM the main parameters, so flipping the switch
        # changes nothing on screen by itself - the picture only moves once a
        # control in the set is actually moved.
        if st.nr_pass_params:
            st.nr_pass_params = None
            st.cfg.pop("nr_pass_params", None)
            print("[main] per-pass parameters off - every pass uses the main set")
        else:
            if int(getattr(st, "nr_passes", 1)) < 2:
                print("[main] per-pass parameters need at least two passes",
                      file=sys.stderr)
                return
            seeded = dict(st.params)
            st.nr_pass_params = {
                "style": int(seeded.get("style", 1)),
                **{k: float(seeded.get(k, 0.0)) for k in
                   settings_io.PER_PASS_KEYS},
                # What passes 2+ ran with until now: the main set without its
                # local tone, which darkens again on every pass. Switching
                # the set on must not change the picture by itself.
                "local_tone": 0.0,
            }
            st.cfg["nr_pass_params"] = dict(st.nr_pass_params)
            print(f"[main] per-pass parameters on, seeded from the main set: "
                  f"{st.nr_pass_params}")
        st.display.menu.set_state(
            {"nr_pass_params": dict(st.nr_pass_params or {})})
        settings_io.save_menu_layout(st)
        # No resize needed: the command carries the set on its own and the next
        # frame is evaluated with it. request_apply would rebuild the cascade
        # for nothing - and the cascade is not what changed.
        if st.nr_pass_params:
            _send_per_pass_now(st, st.nr_pass_params, enabled=True)
        else:
            # An explicit clear, not silence: the worker is running a set right
            # now and has to be told to drop it. A fresh worker would not need
            # this, but this one is mid-flight.
            _send_per_pass_now(st, None, enabled=False, wait=False)
    elif kind == "pass_param":
        # One control inside the second set. Held on st and written through on
        # the menu's close, like the main sliders - only the wire is immediate.
        name = str(action[1])
        value = action[2]
        if name == "style":
            try:
                picked = int(value)
            except (TypeError, ValueError):
                return
            if picked not in (0, 1, 2):
                return
            value = picked
        elif name not in settings_io.PER_PASS_KEYS:
            print(f"[main] unknown per-pass parameter {name!r}", file=sys.stderr)
            return
        if not st.nr_pass_params:
            # A control of the set arriving with the set off: the menu only
            # draws these while it is on, so this is a stale click or a bug.
            # Refusing is better than resurrecting a set nobody asked for.
            return
        st.nr_pass_params[name] = value
        st.cfg["nr_pass_params"] = dict(st.nr_pass_params)
        print(f"[main] pass 2+ {name} -> {value}")
        _send_per_pass_now(st, st.nr_pass_params, enabled=True)
    elif kind == "style":
        # Style travels with the parameters, so it applies the same way they
        # do since C1: a resize command with unchanged sizes, no feature
        # rebuild. Measured in test_param_effect - the frame changes and the
        # log says "parameters only".
        try:
            value = int(action[1])
        except (TypeError, ValueError):
            value = 1
        if 0 <= value <= 2:
            scale, profile, new_params = settings_io.queued_apply(st)
            new_params["style"] = value
            pipeline.request_apply(st, scale, profile, new_params)
    elif kind == "motion_backend":
        pipeline.apply_motion_backend(st, action[1])
    elif kind == "nr_preset":
        pipeline.apply_nr_preset(st, action[1])
    elif kind == "screenshot_mode":
        mode = str(action[1])
        if mode in ("ask", "auto"):
            st.cfg["screenshot_mode"] = mode
            settings_io.save_menu_layout(st)
    elif kind == "screenshot_format":
        image_format = str(action[1]).lower()
        if image_format in ("png", "jpg"):
            st.cfg["screenshot_format"] = image_format
            settings_io.save_menu_layout(st)
    elif kind in _CONVERT_CHOICES:
        # The conversion page's output choices. They reach the files queued
        # AFTER the change - a file already waiting keeps what it was added
        # with (convert_jobs, "the look it was ADDED with").
        value = str(action[1])
        if value in _CONVERT_CHOICES[kind]:
            st.cfg[kind] = value
            settings_io.save_menu_layout(st)
            if kind == "convert_dest" and value == "folder" \
                    and not st.cfg.get("convert_dir"):
                # "One folder" with no folder yet: ask for it now, rather than
                # quietly using a default the user never saw.
                open_folder_picker(st, "convert_dir")
    elif kind == "toggle" and action[1] == "convert_audio":
        st.cfg["convert_audio"] = not (st.cfg.get("convert_audio", True)
                                       is not False)
        settings_io.save_menu_layout(st)
    elif kind == "convert_files":
        # Files dropped on the panel.
        add_conversions(st, list(action[1] or []))
    elif kind == "param":
        scale, profile, new_params = settings_io.queued_apply(st)
        new_params[action[1]] = float(action[2])
        pipeline.request_apply(st, scale, profile, new_params)
    elif kind == "profile":
        scale, _profile, queued_params = settings_io.queued_apply(st)
        if action[1] in PROFILES:
            # A built-in profile moves the four sliders only (user rule
            # 15.09): the model is its own control and survives a profile
            # change. Taking the style from the profile made "Natural"
            # silently overwrite a Cinematic the user had just picked.
            new_params = dict(PROFILES[action[1]])
            new_params["style"] = int(queued_params.get("style", 1))
            pipeline.request_apply(st, scale, action[1], new_params)
        elif action[1] in st.presets:
            # A user preset DOES carry its own model - that is what saving
            # it promised - and its own colour (#210): the colour is global
            # config, so without this a preset's grading stayed on every
            # preset picked after it.
            preset = st.presets[action[1]]
            pipeline.request_apply(st, scale, action[1],
                                   settings_io.preset_params(preset))
            colour = settings_io.preset_colour(preset)
            st.cfg.update(colour)
            st.display.menu.set_state(dict(colour))
            send_lens_state(st)
        else:
            print(f"[main] unknown profile {action[1]!r} - ignored",
                  file=sys.stderr)
    elif kind == "lang":
        if action[1] in UI_STRINGS and action[1] != st.lang:
            st.lang = action[1]
            st.display.set_lang(st.lang)
            st.display.menu.set_state({"lang": st.lang})
            # The tray menu speaks the same language as the panel.
            if getattr(st, "tray", None) is not None:
                st.tray.set_labels(tray_labels(UI_STRINGS[st.lang]))
            print(f"[main] interface language -> {st.lang}")
    elif kind == "refresh_windows":
        # The windows page freezes its list while it is open, so the rows cannot
        # shuffle under the cursor mid-click (13.09). The cache is the freeze;
        # clearing it is a fresh reading, and the page stays where it is.
        st.window_list = None
    elif kind == "rename_preset":
        # A user preset gets the name typed in the rename field (#202). The
        # built-in profiles keep theirs, and a name already taken is refused
        # rather than silently overwriting the other preset.
        old, new = str(action[1]), str(action[2]).strip()
        s = UI_STRINGS[st.lang]
        if old not in st.presets or not new or new == old:
            return
        if new in PROFILES or new in st.presets:
            st.display.alert(s.get("preset_name_taken", "The name is taken: {}").format(new))
            return
        st.presets = {(new if k == old else k): v for k, v in st.presets.items()}
        st.cfg["presets"] = st.presets
        if st.cfg.get("profile") == old:
            st.cfg["profile"] = new
        # A change waiting in the debounce slot (or for NR to come back on)
        # still names the old preset: applied later it would make a profile
        # that no longer exists the active one.
        pending = getattr(st, "pending_apply", None)
        if pending is not None and pending[1] == old:
            st.pending_apply = (pending[0], new) + tuple(pending[2:])
        if not settings_io.save_menu_layout(st):
            st.presets = {(old if k == new else k): v for k, v in st.presets.items()}
            st.cfg["presets"] = st.presets
            if st.cfg.get("profile") == new:
                st.cfg["profile"] = old
            st.display.alert(s["save_fail"])
            return
        st.display.menu.set_state({"profiles": list(PROFILES) + list(st.presets),
                                   "profile": st.cfg["profile"],
                                   "preset_active": st.cfg["profile"] in st.presets})
        print(f"[main] preset renamed: {old} -> {new}")
        st.display.alert(s.get("preset_renamed", "Preset renamed: {}").format(new))
    elif kind == "capture":
        # While the menu waits for a keypress the global hotkeys must
        # be suspended: otherwise Num2 toggles the menu instead of
        # landing in the field.
        if action[1]:
            st.hotkeys.suspend()
        else:
            st.hotkeys.resume()
    elif kind == "hotkey":
        cmd, text = action[1], action[2]
        # Taking a command OFF the keyboard (#134) arrives here as the same
        # action with an unbind word in it, so the field, the config and the
        # controller all go through one path. It is not "an unparsable
        # combination": the user asked for no key, and that is a real answer.
        unbind = isinstance(text, str) and text.strip().lower() in UNBIND_WORDS
        parsed = None if unbind else parse_binding(text)
        taken_by = _hotkey_owner(st, parsed, cmd) if parsed is not None else None
        if not unbind and parsed is None:
            print(f"[main] could not parse the combination {text!r}", file=sys.stderr)
            st.display.alert(UI_STRINGS[st.lang]["hotkey_bad"])
        elif taken_by is not None:
            # Two commands on one key: RegisterHotKey refuses the second, the
            # poller fires only the first, and the label showed both - one of
            # them silently dead while the panel said "settings applied".
            print(f"[main] {text} is already bound to {taken_by} - {cmd} keeps "
                  f"its key", file=sys.stderr)
            st.display.alert(UI_STRINGS[st.lang].get(
                "hotkey_taken", "{} is already used by another action").format(text))
        else:
            over = st.cfg.get("hotkeys")
            over = dict(over) if isinstance(over, dict) else {}
            over[cmd] = text
            st.cfg["hotkeys"] = over
            st.hotkey_bindings = build_bindings(over)
            st.hotkeys.rebind(st.hotkey_bindings)
            st.display.menu.set_hotkeys(hotkey_labels(st.hotkey_bindings))
            if not settings_io.save_hotkeys(st, over):
                # The assignment works for this session but will not
                # survive a restart - the user must know.
                st.display.alert(UI_STRINGS[st.lang]["save_fail"])
                return
            print(f"[main] {cmd} -> {text}")
            waiter = getattr(st.hotkeys, "wait_rebound", None)
            if (waiter is not None and waiter(0.5)
                    and text in getattr(st.hotkeys, "failed", [])):
                # Another program holds the combination. Kept (it is what the
                # user chose, and the other program may let go of it), but
                # not reported as working.
                print(f"[main] {text} is held by another program - "
                      f"RegisterHotKey refused it", file=sys.stderr)
                st.display.alert(UI_STRINGS[st.lang].get(
                    "hotkey_in_use",
                    "{} is taken by another program - it will not work").format(text))
                return
            st.display.alert(UI_STRINGS[st.lang]["settings_applied"])
    elif kind == "theme":
        # The menu has already applied the theme to itself (overlay_ui).
        # It lands in st.cfg RIGHT HERE, not only in the file: the file is
        # written on menu close and on exit, but a rebuild in between -
        # a monitor switch, a GPU switch, one-window mode - recreates the
        # menu and restores the theme from st.cfg. With the value still
        # missing there, a monitor switch threw the user back to light
        # (issue #33).
        if action[1] in THEME_NAMES:
            st.cfg["theme"] = action[1]
        print(f"[main] menu theme -> {action[1]}")
    elif kind == "mini":
        # Same reason as the theme above: the menu has applied it to
        # itself, and st.cfg is what a rebuilt menu is restored from.
        st.cfg["menu_mini"] = bool(action[1])
        if st.display.menu.visible:
            # The panel takes the keyboard, the bar never does: switching to
            # the bar hands the keyboard back to whatever had it.
            st.display.apply_menu_mode_input()
            if action[1]:
                _give_back_focus(st)
        print(f"[main] menu -> {'bar' if action[1] else 'panel'}")
    elif kind == "folds":
        # The main page's open fold-outs (redesign B): the menu's own state,
        # kept so the panel opens the way it was left.
        st.cfg["menu_folds"] = [str(f) for f in (action[1] or [])
                                if f in settings_io.MENU_FOLDS]
    elif kind == "nr_passes":
        try:
            passes = int(action[1])
        except (TypeError, ValueError):
            print(f"[main] invalid pass count: {action[1]!r}", file=sys.stderr)
            return
        passes = min(4, max(1, passes))
        st.nr_passes = passes
        st.cfg["nr_passes"] = passes
        print(f"[main] NR cascade -> {passes} pass(es)")
        # The count travels with the parameters, so the ordinary apply
        # carries it - no teardown, no warm-up, no frozen picture. It went
        # through a full restart briefly, to re-read a residual strength
        # derived from the count; that strength is a setting now and the
        # seconds it cost were not worth it (user, 20.09).
        pipeline.request_apply(st, *settings_io.queued_apply(st))
    elif kind == "process_priority":
        level = str(action[1])
        if level not in power.PRIORITY_CLASSES:
            print(f"[main] invalid process priority: {action[1]!r}", file=sys.stderr)
            return
        st.cfg["process_priority"] = level
        power.apply_priority(st)
    elif kind == "notifications":
        level = str(action[1])
        if level not in ("all", "errors", "none"):
            print(f"[main] invalid notification level: {action[1]!r}", file=sys.stderr)
            return
        st.cfg["notifications"] = level
        st.display.set_alert_level(level)
        print(f"[main] pop-up notifications -> {level}")
    elif kind == "fps_overlay":
        corner = str(action[1])
        if corner not in ("off", "tl", "tr", "bl", "br"):
            print(f"[main] invalid counter corner: {action[1]!r}",
                  file=sys.stderr)
            return
        st.cfg["fps_overlay"] = corner
        print(f"[main] on-screen frame counter -> {corner}")
    elif kind == "menu_scale":
        # The menu has already applied it to itself. It lands in st.cfg here
        # for the same reason the theme does: a rebuild between now and the
        # next file write recreates the menu from st.cfg, and a size the user
        # just picked must survive that.
        try:
            step = round(float(action[1]), 2)
        except (TypeError, ValueError):
            print(f"[main] invalid interface scale: {action[1]!r}",
                  file=sys.stderr)
            return
        st.cfg["menu_scale"] = step
        # The automatic fit is spent the moment the user picks a size: it is a
        # starting point for a first launch, not a preference that keeps
        # correcting them.
        st.cfg["menu_scale_auto"] = False
        print(f"[main] interface scale -> {step:g}")
    elif kind == "gpu":
        # The value arrives as "N: NVIDIA GeForce ..." - the index is the
        # identity here (it is what NS_GPU takes), the name is the label.
        try:
            index = int(str(action[1]).split(":")[0])
        except (ValueError, IndexError):
            print(f"[main] invalid GPU: {action[1]!r}", file=sys.stderr)
            return
        pipeline.apply_gpu(st, index)
    elif kind == "monitor":
        # The value arrives as "N: WxH (\\\\.\\DISPLAY1)" - the
        # devicename is the identity, the index is only a label.
        try:
            new_monitor = str(action[1]).split(" (")[1].rstrip(")")
        except (ValueError, IndexError):
            print(f"[main] invalid monitor: {action[1]!r}", file=sys.stderr)
            return
        # A monitor the user picks is the one config.json keeps from now on,
        # whatever stood in for a missing one until here.
        st.monitor_wanted = None
        if new_monitor != st.capture.devicename:
            pipeline.switch_monitor(st, new_monitor)
    elif kind == "window":
        # The row carries HWND separately from its clean display title.
        try:
            target = _window_action_hwnd(action[1])
        except (TypeError, ValueError, IndexError, KeyError):
            print(f"[main] invalid window: {action[1]!r}", file=sys.stderr)
            return
        if not ctypes.windll.user32.IsWindow(ctypes.c_void_p(target)):
            print(f"[main] the window 0x{target:X} is gone", file=sys.stderr)
            st.display.alert(UI_STRINGS[st.lang]["win_fail"])
            return
        # Bring the chosen window to the front: the capture follows
        # it, and a window buried under others would show through
        # the overlay as a half-covered picture (user: the chosen
        # window must come to the foreground, no overlaps).
        user32 = ctypes.windll.user32
        user32.BringWindowToTop(ctypes.c_void_p(target))
        user32.SetForegroundWindow(ctypes.c_void_p(target))
        print(f"[main] window mode on from the menu - target hwnd "
              f"0x{target:X}")
        pipeline.switch_window(st, target)
    elif kind == "button":
        name = action[1]
        if name == "close":
            # Whatever route got here, the keyboard comes back. suspend() has
            # exactly one counterpart and closing the menu is the last moment
            # it can be reached; resume() on a controller that was never
            # suspended posts a message nobody acts on.
            st.hotkeys.resume()
            st.display.menu.visible = False
            st.display.set_menu_opaque(False)
            st.display.set_menu_input(False)
            _give_back_focus(st)
            settings_io.save_menu_layout(st)
            _menu_closed_to_tray(st)
            # The close button and Esc both land here, and neither used to say
            # so: the settings paths printed opened/closed, this one printed
            # nothing. A diagnostic package then read "21 opened against 0
            # closed", which cannot be interpreted - a menu that was never
            # closed and a close that was never logged look identical. The
            # duration is what dates it against the events around it.
            opened_at = getattr(st, "menu_opened_at", 0.0)
            if opened_at:
                print(f"[main] overlay menu closed (the close button, "
                      f"open for {time.monotonic() - opened_at:.1f} s)")
            else:
                print("[main] overlay menu closed (the close button)")
        elif name == "borderless":
            toggle_borderless(st)
        elif name == "window_close":
            # The header's "x" (#171): what a window's close does - to the
            # tray with "Close to tray" (and a tray icon to come back from),
            # otherwise the program quits.
            tray = getattr(st, "tray", None)
            if st.cfg.get("tray_on_close", False) and tray is not None and tray.alive():
                print("[main] the header's close: to the tray (Close to tray is on)")
                st.tray_commands.put("to_tray")
            else:
                print(f"[main] exit: the header's close in the overlay menu "
                      f"(frames processed {st.frame_index})")
                st.running = False
        elif name == "exit":
            print(f"[main] exit: button in the overlay menu "
                  f"(frames processed {st.frame_index})")
            st.running = False
        elif name.startswith("frame_multiplier:"):
            st.cfg["frame_multiplier"] = min(settings_io.FG_MULTIPLIER_MAX,
                                             max(2, int(name.split(":", 1)[1])))
            # Same re-arm as the menu's multiplier buttons: a new value is
            # a new attempt.
            if st.cfg.get("frame_generation"):
                st.fg_alerted = False
            else:
                # Picking a step with Frame Generation OFF turns it ON: the
                # steps and Off are one segment group, so a click on x3 has to
                # mean "run at x3" - otherwise the group would show a preference
                # nobody can see and the user would need two clicks for one
                # decision.
                #
                # NO tray command here. `toggle` is the NR switch, and sending
                # it turned the neural pass off 51 ms after FG came on (seen
                # live). The worker needs no command: it reads
                # frame_generation/frame_multiplier from every frame and
                # rebuilds its own resources when they change.
                st.cfg["frame_generation"] = True
                st.fg_alerted = False
            settings_io.save_menu_layout(st)
        elif name == "frame_generation:off":
            # The Off cell of the group. Same rule as above: write the config,
            # and the next frame carries it. `toggle` here would pause NR.
            if st.cfg.get("frame_generation"):
                st.cfg["frame_generation"] = False
                st.fg_alerted = False
            settings_io.save_menu_layout(st)
        elif name == "record":
            st.tray_commands.put("record")
        elif name == "screenshot":
            st.tray_commands.put("screenshot_menu")
        elif name == "window_mode":
            # The fullscreen button in the footer: the same action
            # as the Num5 hotkey - in window mode it returns to the
            # whole screen, in fullscreen mode it is a no-op with an
            # alert (the user asked for a visible "already active").
            if st.window_hwnd is not None:
                print("[main] window mode off - back to the whole screen")
                pipeline.switch_window(st, 0)
            else:
                st.display.alert(UI_STRINGS[st.lang]["fs_active"])
        elif name == "shot_dir":
            open_folder_picker(st, "screenshot_dir")
        elif name == "record_dir":
            open_folder_picker(st, "recording_dir")
        elif name in ("convert_add", "convert_pick"):
            pick_convert_files(st)
        elif name == "convert_dir":
            open_folder_picker(st, "convert_dir")
        elif name == "convert_clear":
            if st.convert_queue is not None:
                st.convert_queue.clear_finished()
        elif name == "convert_stop_all":
            if st.convert_queue is not None and st.convert_queue.stop_all():
                print("[main] conversions stopped from the menu")
                st.display.alert(UI_STRINGS[st.lang].get(
                    "convert_stopped", "Conversion stopped"))
        elif name.startswith("convert_job:"):
            convert_row_action(st, name)
        elif name == "diagnostics":
            create_diagnostics(st)
        elif name == "diagnostics_open":
            open_support_folder(st)
        elif name in ("boosty", "boosty_donate"):
            # The author's Boosty pages (3.0), from the settings window.
            url = BOOSTY_DONATE_URL if name == "boosty_donate" else BOOSTY_URL
            try:
                webbrowser.open(url)
                st.display.alert(UI_STRINGS[st.lang]["github_opened"])
            except Exception as exc:
                print(f"[main] could not open {url}: {exc}", file=sys.stderr)
        elif name == "github":
            # The hotkeys, profiles and requirements are described
            # only in the README - there was no way to learn about
            # them from the program itself.
            try:
                webbrowser.open(REPO_URL)
                st.display.alert(UI_STRINGS[st.lang]["github_opened"])
            except Exception as exc:
                print(f"[main] could not open {REPO_URL}: {exc}",
                      file=sys.stderr)
        elif name == "save_preset":
            # The current slider values, snapshotted as a named
            # preset. The NGX plumbing of the active profile rides
            # along, so the preset reproduces the exact look it was
            # saved with.
            name = _next_preset_name(st.presets)
            # What the sliders show: a change still waiting in the debounce
            # slot is part of it.
            st.presets[name] = settings_io.queued_apply(st)[2]
            # The colour shown now is part of the look (#210).
            st.presets[name].update(
                {key: float(st.cfg.get(key, 0.0)) for key in settings_io.LENS_SIGNED_KEYS})
            st.cfg["presets"] = st.presets
            if not settings_io.save_menu_layout(st):
                # The preset lives in memory but not on disk - the
                # user must know it will not survive a restart.
                del st.presets[name]
                st.cfg["presets"] = st.presets
                st.display.alert(UI_STRINGS[st.lang]["save_fail"])
                return
            st.display.menu.set_state(
                {"profiles": list(PROFILES) + list(st.presets)})
            print(f"[main] preset saved: {name}")
            st.display.alert(UI_STRINGS[st.lang].get(
                "preset_saved", "Preset saved: {}").format(name))
        elif name == "delete_preset":
            # Only a user preset can be deleted - the built-in
            # profiles are not deletable.
            if st.cfg["profile"] in st.presets:
                del st.presets[st.cfg["profile"]]
                st.cfg["presets"] = st.presets
                if not settings_io.save_menu_layout(st):
                    st.display.alert(UI_STRINGS[st.lang]["save_fail"])
                    return
                st.display.menu.set_state(
                    {"profiles": list(PROFILES) + list(st.presets)})
                print(f"[main] preset deleted: {st.cfg['profile']}")
                st.display.alert(UI_STRINGS[st.lang].get(
                    "preset_deleted", "Preset deleted: {}").format(st.cfg["profile"]))
                scale, _profile, queued_params = settings_io.queued_apply(st)
                new_params = dict(PROFILES["Natural"])
                new_params["style"] = int(queued_params.get("style", 1))
                pipeline.request_apply(st, scale, "Natural", new_params)
        elif name == "channel":
            # The channel label in the settings page opens the
            # channel (user rule 2026-09-08).
            try:
                webbrowser.open(CHANNEL_URL)
                st.display.alert(UI_STRINGS[st.lang]["github_opened"])
            except Exception as exc:
                print(f"[main] could not open {CHANNEL_URL}: {exc}",
                      file=sys.stderr)


def drain_commands(st) -> bool:
    """Handle the tray/hotkey commands; False when the program must quit.

    Called from the main loop AND from inside the recv wait: at 4K a
    heavy scene can take ~1 s per NGX frame, and the hotkeys must
    stay responsive while main waits for the worker (user: "NR toggle
    does not always fire in Cyberpunk").
    """
    stale = []
    try:
        while True:
            cmd = st.tray_commands.get_nowait()
            # #171: a key press that waited out a stall (a rebuild holds the
            # loop for seconds) is dropped, not replayed with the others in a
            # burst. Only presses: the tray's and the program's own commands
            # stay. Quit stays too - a quit asked for during a freeze is
            # still meant.
            if (isinstance(cmd, HotkeyPress) and cmd != "quit"
                    and time.monotonic() - cmd.at > HOTKEY_STALE_S):
                stale.append(cmd)
                continue
            if cmd == "quit":
                print(f"[main] exit: tray or the quit hotkey "
                      f"(frames processed {st.frame_index})")
                st.running = False
                taken = getattr(getattr(st, "hotkeys", None), "quit_taken", None)
                if taken is not None:
                    taken.set()
            elif cmd == "to_tray":
                # #93: the panel goes away, the taskbar button goes away, the
                # tray icon stays - and the PROCESSING does not stop. That is
                # the one thing this must not do quietly: the picture on screen
                # is the program's output, so a "minimise" that also stopped
                # the pass would change what the user sees without saying so.
                # The tray menu is the way back.
                # The tray icon is the ONLY way back once the button is
                # hidden, so it is checked first. It runs in a daemon thread
                # whose death is silent; hiding the button on the strength of
                # that would leave Task Manager as the way out.
                tray = getattr(st, "tray", None)
                if tray is None or not tray.alive():
                    print("[main] to the tray refused: there is no tray icon "
                          "to come back from", file=sys.stderr)
                    st.display.alert(UI_STRINGS[st.lang].get(
                        "tray_missing", "The tray icon is not available"))
                    continue
                if st.display.menu.visible:
                    st.hotkeys.resume()
                    st.display.menu.visible = False
                    st.display.set_menu_opaque(False)
                    st.display.set_menu_input(False)
                    _give_back_focus(st)
                    # Everything the ordinary close does, because this IS a
                    # close: the HUD layer goes back onto the captured window
                    # (in one-window mode it was stretched to the whole
                    # monitor while the menu was up), and the remap field is
                    # dropped - a menu left in `capturing` swallows the first
                    # keydown of the next open as a remap, and in the tray
                    # that next open can be hours away.
                    if st.window_hwnd is not None:
                        rect = window_frame_rect(st.window_hwnd)
                        if rect is not None:
                            st.display.set_window_layer(*rect)
                    st.display.menu.capturing = None
                    settings_io.save_menu_layout(st)
                if getattr(st, "taskbar", None) is not None:
                    st.taskbar.set_visible(False)
                st.in_tray = True
                print("[main] to the tray: the button is hidden, the neural "
                      "pass keeps running")
            elif cmd in ("settings", "show_settings"):
                # Coming back from the tray restores the button first: the
                # menu is about to be shown, and a menu with no button in the
                # taskbar is the state #93 is complaining about.
                # With "Minimise to tray" on, the tray is home and the
                # button stays hidden while the menu is open (#171).
                if getattr(st, "in_tray", False) and not _tray_is_home(st):
                    if getattr(st, "taskbar", None) is not None:
                        st.taskbar.set_visible(True)
                    st.in_tray = False
                    print("[main] back from the tray")
                # Num2 and the tray keep their useful toggle semantics. The
                # taskbar is different: Windows may deliver several activation
                # messages for one click, so it asks only to SHOW the menu.
                # Otherwise a duplicate activation can close a visible menu
                # and make NeuralScreen appear to hide itself (#87).
                st.display.menu.set_state(settings_io.menu_payload(st))
                was_open = st.display.menu.visible
                if cmd == "show_settings":
                    st.display.menu.visible = True
                    opened = True
                    # This is also the explicit recovery path for a layered
                    # overlay whose visual attributes were disturbed by the
                    # shell: retain its input state, but reapply the actual
                    # key/alpha attributes before claiming it is shown.
                    st.display.refresh_colorkey()
                else:
                    opened = st.display.menu.toggle()
                st.display.set_menu_opaque(opened)
                if opened:
                    st.display.apply_menu_mode_input()
                else:
                    st.display.set_menu_input(False)
                if was_open and not opened:
                    _give_back_focus(st)
                    _menu_closed_to_tray(st)
                if opened:
                    st.menu_opened_at = time.monotonic()
                    if not was_open:
                        # In one-window mode the HUD layer is the size of
                        # the captured window - a menu near the edge would
                        # be clipped by it. Expand the layer to the whole
                        # monitor while the menu is open, so the menu is
                        # always fully visible (user: menu lost outside a
                        # small window). The saved offset is honoured -
                        # layout() clamps it to the screen (user rule
                        # 10.09: fixed position until the user drags it).
                        if st.window_hwnd is not None:
                            st.display.set_fullscreen_layer(st.mon_w, st.mon_h)
                        # The pointer is NOT moved to the panel any more.
                        # It used to be: opening from the tray or the
                        # taskbar put the cursor in the middle of the title
                        # bar, on the reasoning that the pointer was already
                        # down there and the panel might be on another
                        # monitor. That reasoning has a cost that was not
                        # weighed - a pointer that moves itself is worse
                        # than a pointer you have to move, and it behaved
                        # differently depending on how the panel was opened,
                        # while the hotkey moved nothing at all (issue #96,
                        # Seedmanc). The reveal above is what makes the
                        # opening visible; the cursor stays where the user
                        # left it.
                    # Logical visibility is not physical visibility. After a
                    # monitor/GPU rebuild or a shell/compositor disturbance the
                    # log could say "opened" while the HWND stayed hidden or
                    # below the native presenter (#87/#88). Every open/show is
                    # therefore an explicit recovery operation; duplicate
                    # taskbar activations remain idempotent.
                    if not st.display.is_visible():
                        st.display.reveal()
                    st.display.set_visible(True)
                    # The user may have moved us to another virtual desktop
                    # through Task View: the 1x1 taskbar window travels there,
                    # the borderless overlay windows are left behind and the
                    # menu would be drawn on a desktop nobody is looking at
                    # ("the program does not expand on desktop 2", #93). Put
                    # the overlay pair where the taskbar window is. Unknown
                    # (interface absent) leaves everything untouched.
                    st.display.follow_taskbar_desktop()
                    st.display.raise_topmost()
                    st.display.draw_overlay(0.0)
                else:
                    # The menu closed: put the HUD layer back on the
                    # captured window.
                    if st.window_hwnd is not None:
                        rect = window_frame_rect(st.window_hwnd)
                        if rect is not None:
                            st.display.set_window_layer(*rect)
                    settings_io.save_menu_layout(st)
                    # Whatever route closed the menu, the keyboard comes back
                    # (audit H2). Only the close button used to resume, so a
                    # hotkey field that was waiting for a key left the global
                    # hotkeys unregistered for the rest of the session when the
                    # menu was closed from the tray or the taskbar: Num0-Num7
                    # and Ctrl+Alt+Q all dead, with no way back but a restart.
                    # The menu's own capturing flag goes with it - otherwise
                    # the next open silently swallows the first keydown as a
                    # remap. resume() on a controller that was never suspended
                    # is harmless (it posts a message nobody acts on).
                    st.hotkeys.resume()
                    st.display.menu.capturing = None
                print(f"[main] overlay menu {'opened' if opened else 'closed'}")
            elif cmd == "toggle":
                st.paused = not st.paused
                if not st.paused:
                    st.work_frame = None  # a fresh grab after the pause
                    if st.worker_failed:
                        # The worker died and was shut down (issue #3):
                        # revive it - a fresh process may succeed (a
                        # transient GPU conflict, a driver hiccup).
                        st.worker_failed = False
                        # The automatic revive is disarmed by the manual one.
                        # It used to stay armed: the user brought the worker
                        # back by hand, and up to 30 s later the deadline came
                        # round and restarted the healthy worker underneath
                        # them - a black screen out of nowhere (audit F4).
                        st.next_auto_revive = 0.0
                        print("[main] reviving the worker after the failure")
                        try:
                            pipeline.require_compatibility(st)
                            st.worker, st.worker_logs, st.reader, st.worker_stop = restart_worker(
                                st.worker, st.params, st.work_w, st.work_h,
                                st.effective_warmup,
                                st.width if (st.work_w != st.width or st.work_h != st.height) else 0,
                                st.height if (st.work_w != st.width or st.work_h != st.height) else 0,
                                st.worker_stop, st.shm)
                            channels.forget_present(st)
                            channels.forget_dda(st)
                            channels.forget_out(st)
                            # The manual revive restarts the worker like any
                            # other path, so the feature-18 verdict has to die
                            # with the worker that gave it (channels.py's
                            # contract). It was the one path that skipped this,
                            # so a card that started working kept the red dot
                            # and a pipeline that came back broken kept the
                            # green one - while TECHNICAL.md tells the user
                            # that dot is the thing to trust.
                            channels.forget_verdict(st)
                            channels.sync_motion_size(st)
                            st.frame_index = 0
                            st.pts = 0
                        except Exception as exc:
                            print(f"[main] worker revive failed ({exc}) - "
                                  f"staying NR OFF", file=sys.stderr)
                            st.paused = True
                            st.worker_failed = True
                    st.display.set_visible(True)
                print(f"[main] NR {'OFF' if st.paused else 'ON'}")
                st.display.alert(UI_STRINGS[st.lang]["nr_off" if st.paused else "nr_on"])
                st.tray._set_state(nr=not st.paused)
                # #166: the next start comes up the way NR was left.
                st.cfg["nr_on"] = not st.paused
                try:
                    settings_io.save_menu_layout(st)
                except Exception as exc:
                    print(f"[main] the NR state was not saved ({exc})", file=sys.stderr)
            elif cmd == "screenshot_menu":
                request_screenshot(st)
            elif cmd == "framegen":
                # A plain on/off for Frame Generation (user request 15.09).
                # The same path the menu switch takes, so the config write,
                # the alert re-arm and the header pair all behave the same.
                apply_menu_action(st, ("toggle", "frame_generation"))
                state = bool(st.cfg.get("frame_generation", False))
                st.display.menu.set_state({"frame_generation": state})
                print(f"[main] frame generation: {'on' if state else 'off'} "
                      f"({int(st.cfg.get('frame_multiplier', 2))}x)")
                st.display.alert(UI_STRINGS[st.lang].get(
                    "fg_on" if state else "fg_off",
                    "DLSS FG ON" if state else "DLSS FG OFF"))
            elif cmd == "lens":
                # The camera on/off from the keyboard (#164): the menu
                # switch's own path - the config, the menu state and the one
                # LENS command to the worker.
                apply_menu_action(st, ("toggle", "lens"))
                st.display.alert(UI_STRINGS[st.lang].get(
                    "lens_on" if st.cfg.get("lens") else "lens_off",
                    "Camera ON" if st.cfg.get("lens") else "Camera OFF"))
            elif cmd in ("nr_passes_up", "nr_passes_down"):
                # The NR cascade one pass up or down (#126), through the same
                # action the panel's control takes.
                current = int(getattr(st, "nr_passes", 1) or 1)
                passes = min(4, max(1, current + (1 if cmd == "nr_passes_up" else -1)))
                if passes != current:
                    apply_menu_action(st, ("nr_passes", passes))
                    st.display.menu.set_state({"nr_passes": passes})
                st.display.alert(nr_passes_alert(st, passes))
            elif cmd == "record":
                # Num0: record the NR frame into an MP4. The frames
                # are requested from the worker through
                # FRAME_FLAG_WANT_PIXELS (the screenshot mechanism,
                # but for every recorded frame).
                if st.recorder is None:
                    if getattr(st, "recording_finalizer", None) is not None:
                        st.display.alert(UI_STRINGS[st.lang].get(
                            "record_finalizing", "Finalizing recording..."))
                        continue
                    try:
                        rec_dir = _configured_directory(
                            st.cfg.get("recording_dir"), BASE_DIR / "recordings")
                        path = str(_unique_media_path(
                            rec_dir, "neuralscreen", ".mp4"))
                        st.recorder = start_recorder(st, path)
                    except Exception as exc:
                        print(f"[main] recording did not start: {exc}", file=sys.stderr)
                        st.display.alert(f"REC ERROR: {exc}")
                        st.recorder = None
                    else:
                        audio = "AAC" if st.recorder.audio_enabled else "no audio"
                        detail = (f"MP4 | {st.recorder.codec} | "
                                  f"{st.recorder.fps:g} fps | {audio}")
                        engine = ("CPU" if getattr(st.recorder, "takes_pixels", True)
                                  else "GPU")
                        print(f"[main] recording started: {path} | {detail} | "
                              f"encoded on the {engine}")
                        st.display.alert(UI_STRINGS[st.lang].get(
                            "record_started", "Recording: {details}").format(
                                details=detail))
                else:
                    try:
                        begin_recording_finalization(st)
                    except Exception as exc:
                        print(f"[main] failed to finalize the recording: {exc}", file=sys.stderr)
                        st.display.alert(UI_STRINGS[st.lang]["rec_save_fail"])
            elif cmd == "window_mode":
                # The window under the cursor wins: it works on the
                # desktop too (the focused window there is Progman,
                # which is not capturable), and it is what the user
                # is looking at. Fall back to the last focused
                # foreign window when the cursor is over nothing
                # capturable (our own overlay, the desktop).
                if st.window_hwnd is not None:
                    print("[main] window mode off - back to the whole screen")
                    pipeline.switch_window(st, 0)
                else:
                    target = window_under_cursor() or st.last_foreground
                    if target:
                        print(f"[main] window mode on - target hwnd "
                              f"0x{target:X}")
                        pipeline.switch_window(st, target)
                    else:
                        # Nothing but our own windows has had the
                        # focus, so there is nothing to capture but
                        # ourselves.
                        print("[main] window mode: no window to capture "
                              "(only our own windows have had the focus)",
                              file=sys.stderr)
                        st.display.alert(UI_STRINGS[st.lang]["win_none"])
            elif cmd in ("scale_up", "scale_down"):
                # The hotkeys walk one ladder: every step below the cap is a
                # work resolution with Boost on, and the step above it is the
                # full frame with Boost off. Without that last part the keys
                # would change the number in the alert and nothing in the
                # picture whenever Boost happened to be off - the network
                # runs at the full size then whatever the scale says
                # (measured bit for bit, 12.09).
                cap = settings_io.work_scale_cap(st)
                # The user's latest intent, not the running state: the apply
                # is debounced, so a second key press inside the debounce
                # window would otherwise walk the ladder from the step the
                # user has just left (#115).
                queued_scale, queued_profile, queued_params = \
                    settings_io.queued_apply(st)
                cur = (queued_scale if settings_io.queued_small(st)
                       else cap + WORK_SCALE_STEP)
                delta = WORK_SCALE_STEP if cmd == "scale_up" else -WORK_SCALE_STEP
                new_scale = min(cap + WORK_SCALE_STEP,
                                max(WORK_SCALE_MIN, cur + delta))
                if abs(new_scale - cur) > 1e-6:
                    want_small = new_scale <= cap + 1e-6
                    applied = new_scale if want_small else queued_scale
                    new_w, new_h = _work_size(st.width, st.height, applied,
                                              settings_io.cascade_passes(st))
                    print(f"[main] work_scale -> {new_scale:.2f} ({new_w}x{new_h}), "
                          f"boost {'on' if want_small else 'off'}")
                    # Off the ladder's top step the numbers the user is shown
                    # are the full frame, not the scale that stays stored for
                    # when Boost comes back: an alert reading "0.70" would
                    # name a position that does not exist.
                    st.display.alert(UI_STRINGS[st.lang]["work_scale_changed"].format(
                        new_scale if want_small else 1.0,
                        new_w if want_small else st.width,
                        new_h if want_small else st.height))
                    pipeline.request_apply(st, applied, queued_profile, queued_params,
                                           new_small=want_small)
    except queue.Empty:
        pass
    if stale:
        print(f"[main] {len(stale)} hotkey press(es) dropped - made while the loop "
              f"was busy, up to {time.monotonic() - min(p.at for p in stale):.1f} s "
              f"ago: {', '.join(sorted(set(stale)))}")
    return st.running
