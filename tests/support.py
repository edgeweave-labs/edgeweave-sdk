"""Shared by the SDK tests: build a C artifact with make when it is missing."""
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get("EDGEWEAVE_BUILD") or ROOT / "build")


def build(target):
    """`target` is a path under build/ (e.g. "build/libew_swipe.so"); the artifact is looked up in the build folder (EDGEWEAVE_BUILD)."""
    rel = target[len("build/"):] if target.startswith("build/") else target
    p = BUILD / rel
    r = subprocess.run(["make", "-s", str(p)], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("make %s failed:\n%s%s" % (target, r.stdout, r.stderr))
    return p
