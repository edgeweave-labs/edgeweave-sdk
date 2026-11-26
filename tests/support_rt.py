"""Run a Lua snippet in weave-rt (the app runtime, built by `make`) and read back what it logged: for the pure parts of weave.ui and weave (no screen, no capabilities)."""
import subprocess
import tempfile
import time
from pathlib import Path

from contract import cbor
from tests.support import build


def run_lua(source, timeout=10.0, wait=0.5):
    """Run source as the main.lua of an app with no needs; returns the list of weave.log lines, and raises on an error the runtime reports."""
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-rt-") as d:
        (Path(d) / "main.lua").write_text(source, encoding="utf-8")
        p = subprocess.Popen([str(build("build/weave-rt")), str(Path(d) / "main.lua"), "--virtual-clock"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        p.stdin.write(cbor.dumps({"op": "init", "app": "t", "needs": {}, "settings": {}, "store": {}}).hex() + "\n")
        p.stdin.flush()
        time.sleep(wait)
        p.stdin.write(cbor.dumps({"op": "advance", "seconds": 5}).hex() + "\n")        # virtual clock: wake the sleepers (weave.defer) the way the system layer's tick does
        p.stdin.write(cbor.dumps({"op": "quit"}).hex() + "\n")
        p.stdin.flush()
        out, _ = p.communicate(timeout=timeout)
    logs, errors = [], []
    for line in out.splitlines():
        m = cbor.loads(bytes.fromhex(line))
        op = m.get("op")
        text = lambda v: v.decode() if isinstance(v, bytes) else v
        if op in (b"log", "log"):
            logs.append(text(m["msg"]))
        elif op in (b"error", "error"):
            errors.append("%s: %s" % (text(m.get("where")), text(m.get("msg"))))
    if errors:
        raise AssertionError("the runtime reported: %s (logs so far: %s)" % (errors, logs))
    return logs
