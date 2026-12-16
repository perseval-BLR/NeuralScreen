"""The release carries the faster NR runtime 310.9.16 next to 310.8 (#207, #208, #209).

310.9.16 has the new, smaller model (preset B, its default) - several users
asked for it in the package instead of fetching it themselves. It does not
create the feature on older cards (RTX 3060 Ti: 0xBAD00002, #175; a 4070 Ti
Super, #199), so it ships in native\\libraries\\, where the worker tries it
first, and the bundled 310.8 in native\\ stays: on a card where 310.9.16
fails, the start-up check falls back to 310.8 (test_byo_fallback) and caches
the failure.

Checked on the builder's own package list:

1. native/libraries/nvngx_dlssnr.dll is in the package - it is untracked
   (.gitignore: native/libraries/*.dll), so only the mandatory list brings it;
2. it is pinned by hash like the other runtime binaries;
3. native/nvngx_dlssnr.dll (310.8, the fallback) is still in the package;
4. the working copy's file is 310.9.16 or newer - the runtime with presets;
5. another untracked DLL in native/libraries/ (a developer's own FG build)
   does not ride along.

Fails before the change: the package has no native/libraries/nvngx_dlssnr.dll.

Run:  runtime\\python.exe tests\\test_nr_runtime_bundled.py
"""
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import build_release_zip as builder  # noqa: E402
import nr_runtime  # noqa: E402

NEW = "native/libraries/nvngx_dlssnr.dll"
OLD = "native/nvngx_dlssnr.dll"


def main() -> int:
    failures = []
    package = set(builder._package_paths({}, builder.MANDATORY_FILES, []))

    if NEW not in package:
        failures.append(f"{NEW} is not in the release package")
    if NEW not in builder.REQUIRED_RUNTIME_ARTIFACTS:
        failures.append(f"{NEW} is not pinned by hash (REQUIRED_RUNTIME_ARTIFACTS)")
    if OLD not in package:
        failures.append(f"{OLD} (310.8, the fallback for older cards) left the package")

    version = nr_runtime.file_version(BASE / NEW)
    if not nr_runtime.has_presets(version):
        failures.append(f"{NEW} is {version}, expected 310.9.16 or newer")

    stray = "native/libraries/nvngx_dlssg.dll"
    if stray in package:
        failures.append(f"{stray} (untracked, not mandatory) is in the package")

    for line in failures:
        print("FAIL:", line)
    if not failures:
        print(f"PASS: {NEW} {'.'.join(map(str, version))} ships beside {OLD}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
