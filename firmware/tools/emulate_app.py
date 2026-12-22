#!/usr/bin/env python3
"""emulate_app.py: run an app on an emulated chip without PSRAM, connected to a small Hub, and measure what is left of the memory (docs/design/small-devices.md).

    emulate_app.py [--out DIR] [--chips esp32c3,esp32] [--qemu DIR] [--json FILE]

Builds firmware/idf/kit/emulator for every chip (all at the same time), starts Espressif's QEMU, and plays the Hub: the app of the firmware runs and draws, reaches the Hub with its sensor and its key, and then apps are
installed over the network that a device has to survive: one with a page of weave.ui, one that calls itself for ever, one that takes all the memory, one that declares more memory than there is, one that needs a capability the
board lacks. After each of them the device has to answer. Exit code 1: something did not happen. Exit code 2: nothing was judged, because the emulator itself stood still (it happens on a very busy computer; run it again).
Needs ESP-IDF in the environment (`. $IDF_PATH/export.sh`) and QEMU (`idf_tools.py install qemu-riscv32 qemu-xtensa`; --qemu or EW_QEMU: the folder with qemu-system-riscv32 and qemu-system-xtensa, when they are not in the PATH).
QEMU has no radio: the image contains the Wi-Fi code and what it would allocate is held back (firmware/idf/kit/emulator/main/main.c). What this does not show: the speed of the chip, and what Wi-Fi really takes."""
import argparse
import asyncio
import concurrent.futures as cf
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path[:0] = [str(ROOT), str(ROOT / "firmware" / "tools")]

import build_matrix  # noqa: E402
from contract import cbor  # noqa: E402
from link import message, session  # noqa: E402
from runtime import app_manifest  # noqa: E402

CHIPS = ("esp32c3", "esp32")                                                  # what QEMU emulates and has little memory
PROJECT = ROOT / "firmware/idf/kit/emulator"
# The clock of the emulated C3 counted by instructions: see __wrap_esp_cpu_wait_for_intr in the project's main.c
CLOCK = {"esp32c3": ("-icount", "4")}
PHY_PARTITION = 0xF000                                                        # board_build.py partitions()
TOPIC_MANIFEST, TOPIC_REQUEST, TOPIC_REPLY = 1, 2, 3
HUB_ID = 0x45574D5548554201
FIELDS = ("free", "lowest", "base", "app_max", "limit", "used", "peak", "stack_left", "main_stack_left", "pieces", "led")
# The network card of QEMU: its driver is only for the emulator. The image keeps the Wi-Fi code of the board, so that what is left of the RAM is what a real image leaves. No watchdogs: the emulated clock does not follow the
# computer's when that is busy.
SDKCONFIG = '''CONFIG_ETH_USE_OPENETH=y
CONFIG_ESP_TASK_WDT_INIT=n
CONFIG_ESP_INT_WDT=n
'''
CAPS = '''
[[capability]]
id = "led"
kind = "actuator.led"
  [capability.spec]
  colors = ["green"]
'''
W = 'local weave = require "weave"\n'
UI = W + '''local screen = weave.need("screen")
local text = { render = function(self, s, px) return { ok = true, w = #s * 6, h = px, bits = string.rep("\\0", ((#s * 6 + 7) // 8) * px) } end }
local wide = { spec = { width = 240, height = 284, palette = { "white", "black" } }, show = function() return { ok = true } end }
local u = weave.ui.new(wide, text)
u:text(20, 110, "title", 28)
u:row(20, 160, 200, "net", "ok", { fn = function() end })
u:flush()
screen:show({ background = "black", elements = { { kind = "text", x = 4, y = 4, tier = "small", color = "white", text = "ui" } } })
'''


class Failed(Exception):
    pass


class Stalled(Exception):
    """The emulated chip stands still: not one line from a task that prints every second and waits for nothing but the tick. That is QEMU (main.c, __wrap_esp_cpu_wait_for_intr), so nothing is judged."""


STALL_S = 25


def app(name, lua, heap_kb=0, needs=None):
    spec = {"id": name, "needs": {k: {"kind": v, "count": "one", "optional": False, "where": {}} for k, v in (needs or {}).items()}, "settings": {}, "decls": {}, "ui": {"chrome": "full"}, "refresh": None, "version": "1"}
    return {"spec": spec, "name": name, "mark": "", "order": 0, "heap_kb": heap_kb, "hidden": False, "system": False, "widget": None, "icon": None, "files": {"main.lua": lua.encode()}}


def build(chip, out):
    d = Path(out) / chip
    (d / "config").mkdir(parents=True, exist_ok=True)
    text = build_matrix.profile("emu-" + chip, (chip, 4, 0, {"apps": "one", "console": "uart"}, True)) + CAPS
    if not (d / "board.toml").is_file() or (d / "board.toml").read_text(encoding="utf-8") != text:
        (d / "board.toml").write_text(text, encoding="utf-8")
    for name, conf in (("config/edgeweave_config.h", build_matrix.CONFIG), ("sdkconfig.defaults", SDKCONFIG)):
        if not (d / name).is_file() or (d / name).read_text(encoding="utf-8") != conf:
            (d / name).write_text(conf, encoding="utf-8")
    py = os.path.join(os.environ["IDF_PYTHON_ENV_PATH"], "bin", "python") if os.environ.get("IDF_PYTHON_ENV_PATH") else sys.executable
    env = {k: v for k, v in os.environ.items() if not k.startswith("EDGEWEAVE_")}
    env["IDF_TARGET"] = chip
    with open(d / "build.log", "w", encoding="utf-8") as log:
        rc = subprocess.run([py, os.path.join(os.environ["IDF_PATH"], "tools/idf.py"), "-B", str(d / "build"), "-DSDKCONFIG=%s" % (d / "build/sdkconfig"), "-DEW_BOARD_PROFILE=%s" % (d / "board.toml"),
                             "-DEW_CONFIG_DIR=%s" % (d / "config"), "-DSDKCONFIG_DEFAULTS=%s" % (d / "sdkconfig.defaults"), "build"], cwd=PROJECT, stdout=log, stderr=subprocess.STDOUT, env=env).returncode
        if rc == 0:
            rc = subprocess.run([py, "-m", "esptool", "--chip", chip, "merge_bin", "--fill-flash-size", "4MB", "-o", str(d / "flash.bin"), "@flash_args"], cwd=d / "build", stdout=log, stderr=subprocess.STDOUT, env=env).returncode
    if rc != 0:
        raise Failed("%s does not build: %s" % (chip, d / "build.log"))
    return d / "flash.bin"


def qemu(chip, folder):
    name = "qemu-system-riscv32" if build_matrix.chips.load()[chip]["arch"] == "riscv" else "qemu-system-xtensa"
    p = shutil.which(name, path=folder) if folder else shutil.which(name)
    if p is None:
        raise Failed("no %s: idf_tools.py install qemu-riscv32 qemu-xtensa, or --qemu <folder>" % name)
    return p


class Device:
    """The emulated device and the Hub it is connected to."""

    def __init__(self, chip, flash, exe, log):
        self.chip, self.flash, self.exe, self.logfile = chip, flash, exe, open(log, "w", encoding="utf-8")
        self.lines, self.stat, self.replies, self.published, self.manifest = [], None, {}, [], None
        self.next_id, self.session, self.ready, self.tick = 1, None, asyncio.Event(), asyncio.Event()
        self.heard = None                                                       # when the last line of the report task came

    async def stalled(self):
        while self.heard is None or time.monotonic() - self.heard < STALL_S:
            await asyncio.sleep(1)
        raise Stalled()

    async def start(self):
        self.server = await asyncio.start_server(self.hub, "127.0.0.1", 0)
        with open(self.flash, "r+b") as f:                                    # hub_port() in main.c
            f.seek(PHY_PARTITION)
            f.write(self.server.sockets[0].getsockname()[1].to_bytes(2, "little"))
        self.proc = await asyncio.create_subprocess_exec(
            self.exe, "-nographic", "-machine", self.chip, *CLOCK.get(self.chip, ()), "-drive", "file=%s,if=mtd,format=raw" % self.flash, "-nic", "user,model=open_eth",
            stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        self.reader = asyncio.create_task(self.read())

    async def stop(self):
        if self.proc.returncode is None:
            self.proc.kill()
        await self.proc.wait()
        self.reader.cancel()
        self.server.close()
        self.logfile.close()

    async def read(self):
        while line := await self.proc.stdout.readline():
            line = line.decode("utf-8", "replace").rstrip()
            self.logfile.write(line + "\n")
            self.logfile.flush()
            self.lines.append(line)
            if line.startswith("EMU "):
                self.heard = time.monotonic()
                w = line.split()
                if len(w) == len(FIELDS) + 3:
                    self.stat = {**dict(zip(FIELDS, map(int, w[1:]))), "state": w[-2], "app": w[-1]}
            self.tick.set()

    async def hub(self, reader, writer):
        try:
            s = await session.respond(reader, writer, HUB_ID, timeout=60)
            while True:
                m = message.decode(await s.recv_message())
                if m["cmd"] == "PUBLISH":
                    await s.send_message(message.encode_ack(m["message_id"], message.ACK_ACCEPTED))
                    v = cbor.loads(m["payload"])
                    if m["topic"] == TOPIC_MANIFEST:
                        self.manifest, self.session = v, s
                        self.ready.set()
                    elif m["topic"] == TOPIC_REPLY:
                        f = self.replies.pop(v["id"], None)
                        if f is not None and not f.done():
                            f.set_result(v)
                    else:
                        self.published.append((m["topic"], v))
                    self.tick.set()
        except (session.LinkClosed, session.LinkReset, ConnectionError, TimeoutError) as e:
            self.lines.append("HUB: the link ended: %s" % e)

    async def call(self, cap, method, **args):
        n, self.next_id = self.next_id, self.next_id + 1
        self.replies[n] = f = asyncio.get_running_loop().create_future()
        await self.session.send_message(message.encode_deliver(n, HUB_ID, TOPIC_REQUEST, cbor.dumps({"id": n, "cap": cap, "method": method, "args": args})))
        r = await asyncio.wait_for(f, 30)
        return r.get("result", r)

    async def until(self, what, cond, timeout=40):
        end = time.monotonic() + timeout
        while not (v := cond()):
            self.tick.clear()
            if self.proc.returncode is not None or any("Guru Meditation" in x or "abort()" in x for x in self.lines[-40:]):
                raise Failed("the device ended while waiting for: %s" % what)
            try:
                await asyncio.wait_for(self.tick.wait(), max(0.01, end - time.monotonic()))
            except asyncio.TimeoutError:
                raise Failed("did not happen in %d s: %s (last: %s)" % (timeout, what, self.stat)) from None
        return v

    async def state(self, state, app_, timeout=40):
        await self.until("%s is %s" % (app_, state), lambda: self.stat and (self.stat["state"], self.stat["app"]) == (state, app_), timeout)
        return dict(self.stat)

    async def remove(self):
        """No installed app is left (the app's task does the work, so the answer of `remove` comes before it is done)."""
        for _ in range(100):
            apps = [x for x in (await self.call("install", "list"))["apps"] if x["id"] != "room"]
            if not apps:
                return
            await self.call("install", "remove", id=apps[0]["id"])
            await asyncio.sleep(0.2)
        raise Failed("the installed app cannot be removed")

    async def install(self, a, rev="r1"):
        files = {"app.cbor": app_manifest.manifest(a, a["files"], rev), **a["files"]}
        r = await self.call("install", "begin", id=a["spec"]["id"], rev=rev, target="internal", perms={"control": "auto"}, files=[{"p": p, "n": len(b), "h": app_manifest.sha256_hex(b)} for p, b in files.items()])
        if not r.get("ok"):
            return r
        data = b"".join(files.values())
        for at in range(0, len(data), r["chunk_max"]):
            c = await self.call("install", "chunk", offset=at, data=data[at:at + r["chunk_max"]])
            if not c.get("ok"):
                return c
        return await self.call("install", "commit")


def topic(manifest, cap, data):
    return next(c["data"][data] for c in manifest["caps"] if c["id"] == cap)


async def scenario(d, row):
    await d.until("the runtime's own test", lambda: any(x.startswith("SELFTEST 0 ") for x in d.lines))
    await asyncio.wait_for(d.ready.wait(), 60)
    kinds = {c["kind"] for c in d.manifest["caps"]}
    if not {"display.scene", "sys.install", "input.button", "sense.temperature"} <= kinds:
        raise Failed("the manifest lacks a kind: %s" % sorted(kinds))
    temp, key = topic(d.manifest, "temperature", "value"), topic(d.manifest, "button", "event")
    await d.until("the temperature at the Hub", lambda: any(t == temp for t, _ in d.published))
    await d.until("the key at the Hub", lambda: any(t == key and v == "click" for t, v in d.published))
    await d.until("the LED that the app switches with the key", lambda: d.stat and d.stat["led"] == 1)
    s = await d.state("running", "room")
    row.update(base=s["base"], app_max=s["app_max"], sample=s["peak"], pieces=s["pieces"], free=s["free"])
    # an app with a page of weave.ui, from the Hub; it replaces the app of the firmware
    r = await d.install(app("ui", UI, needs={"screen": "display.scene"}))
    if not r.get("ok"):
        raise Failed("install: %s" % r)
    s = await d.state("running", "ui")
    await asyncio.sleep(1.5)
    row["ui"] = d.stat["peak"]
    for a, state, why in ((app("deep", W + "local function f(t) return (tostring(setmetatable({}, {__tostring = function() return f(t) .. 'x' end}))) end\nf()\n"), "stopped", "overflow"),
                          (app("greedy", W + "local t = {}\nwhile true do t[#t + 1] = string.rep('x', 500) .. #t end\n"), "stopped", "記憶體")):
        await d.remove()
        r = await d.install(a)
        if not r.get("ok"):
            raise Failed("install %s: %s" % (a["name"], r))
        await d.state(state, a["name"])
        if not any("ew_app: %s " % a["name"] in x and why in x for x in d.lines):
            raise Failed("%s did not end with %r" % (a["name"], why))
    row["peak_greedy"] = d.stat["peak"]
    for a, why in ((app("big", W, heap_kb=900), "too_large"), (app("odd", W, needs={"cam": "camera.still"}), "missing")):
        await d.remove()
        r = await d.install(a)
        if r.get("ok") or why not in str(r.get("error")):
            raise Failed("%s was not refused with %r: %s" % (a["name"], why, r))
    s = await d.state("running", "room", 60)
    row.update(lowest=s["lowest"], stack_left=s["stack_left"], main_stack_left=s["main_stack_left"], ok=True)


async def play(chip, flash, exe, out):
    d = Device(chip, flash, exe, Path(out) / chip / "run.log")
    row = {"chip": chip, "ok": False}
    try:
        await d.start()
        run, still = asyncio.create_task(scenario(d, row)), asyncio.create_task(d.stalled())
        await asyncio.wait((run, still), return_when=asyncio.FIRST_COMPLETED)
        (still if run.done() else run).cancel()
        await (run if run.done() and not run.cancelled() else still)
    except Stalled:
        row["error"], row["stalled"] = "the emulator stood still for %d s: nothing judged, run it again" % STALL_S, True
        row["last"] = d.lines[-3:]
    except (Failed, asyncio.TimeoutError, KeyError, IndexError) as e:
        row["error"] = str(e) or type(e).__name__
        row["last"] = d.lines[-12:]
    finally:
        await d.stop()
    return row


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    a.add_argument("--out", type=os.path.abspath, default=str(ROOT / "build" / "emulator"))
    a.add_argument("--chips", default=",".join(CHIPS))
    a.add_argument("--qemu", default=os.environ.get("EW_QEMU"))
    a.add_argument("--json")
    o = a.parse_args(argv)
    if not os.environ.get("IDF_PATH"):
        a.error("IDF_PATH is not set (source ESP-IDF's export.sh)")
    todo = o.chips.split(",")

    async def one(chip, pool):
        try:
            exe = qemu(chip, o.qemu)
            flash = await asyncio.get_running_loop().run_in_executor(pool, build, chip, o.out)
            return await play(chip, flash, exe, o.out)
        except Failed as e:
            return {"chip": chip, "ok": False, "error": str(e)}

    async def everything():
        with cf.ThreadPoolExecutor(len(todo)) as pool:
            return await asyncio.gather(*(one(c, pool) for c in todo))

    rows = asyncio.run(everything())
    for r in rows:
        if r["ok"]:
            print("ok    %(chip)-8s free before the link %(base)d, an app can have %(app_max)d; the sample app takes %(sample)d, a page of weave.ui %(ui)d; lowest free %(lowest)d; stacks left: app %(stack_left)d, node %(main_stack_left)d" % r)
        else:
            print("FAIL  %-8s %s\n      %s" % (r["chip"], r["error"], "\n      ".join(r.get("last", []))))
    if o.json:
        Path(o.json).write_text(json.dumps(rows, indent=1), encoding="utf-8")
    bad = [r for r in rows if not r["ok"]]
    return 0 if not bad else 2 if all(r.get("stalled") for r in bad) else 1


if __name__ == "__main__":
    sys.exit(main())
