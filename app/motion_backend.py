"""Track the backend actually initialized by the current worker."""


def normalize_backend(value):
    """The motion backend name: NVOFA is the default, anything else is CPU.

    Only the exact string "cpu" selects CPU DIS. Everything else - a missing
    key, an old config that predates the field, junk - means the shipped
    default, NVOFA (user rule 16.09). The worker path is what the program is
    built around; CPU stays as the automatic fallback when the driver
    refuses, and as an explicit choice in the menu.
    """
    return "cpu" if value == "cpu" else "nvofa"


class MotionBackendStatus:
    def __init__(self):
        self.worker = None
        self.active = False
        self.failed = False
        self._last = None

    def update(self, worker, logs):
        """Called every frame: reads only the lines added since the last call.

        It used to walk the whole buffer back to the verdict line on every
        frame - and once that line had rotated out of the 2000-line buffer,
        every frame walked all 2000 lines. The newest line seen is remembered
        by identity (each line is its own string object) and the walk stops
        there; the verdict is kept when the buffer rotates."""
        if worker is not self.worker:
            self.worker = worker
            self.active = self.failed = False
            self._last = None
        last = self._last
        for line in reversed(logs):
            if last is not None and line is last:
                break
            if "[nvofa] unavailable:" in line:
                self.active, self.failed = False, True
                break
            if "[nvofa] active:" in line:
                self.active, self.failed = True, False
                break
        self._last = logs[-1] if logs else None
        return self.active
