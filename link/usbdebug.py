"""The USB debug line of a device in Debug Mode, the host's side: the line protocol (firmware/ew_system/ew_usbdbg.h says what a line looks like; the device's engine is ew_usbdbg.c) and the client that
makes calls over it. The port is the serial console, so the same line carries the log: what is not a frame of ours is handed over as log.

`Client(io)` takes any object with `read(timeout_s) -> bytes` and `write(bytes)`: the serial port (link/usbport.py), or a pipe to the simulated device in tests."""
import base64
import binascii
import hashlib
import os
import re
import time
import zlib

from contract import cbor

REQ_DATA = 720                  # EW_UD_REQ_DATA
REPLY_LINE_MAX = 700            # EW_UD_REPLY_LINE
_ACK = re.compile(rb"^@ewa ([0-9a-f]{8}) ([0-9a-f]+) (ok|bad) ([0-9a-f]{8})$")
_REPLY = re.compile(rb"^@ewr ([0-9a-f]{8}) ([0-9a-f]+) ([me])([rp]) ([A-Za-z0-9+/=]*) ([0-9a-f]{8})$")


def request_frames(rid, data):
    parts = [data[i:i + REQ_DATA] for i in range(0, len(data), REQ_DATA)] or [b""]
    out = []
    for seq, part in enumerate(parts):
        head = b"@ewq %08x %x %s %s" % (rid, seq, b"e" if seq == len(parts) - 1 else b"m", base64.b64encode(part))
        out.append(b"\n%s %08x\n" % (head, zlib.crc32(head)))        # the line break in front ends whatever half a line is there
    return out


def unpack(data):
    """PackBits."""
    out, i = bytearray(), 0
    while i < len(data):
        n = data[i]
        if n < 128:
            out += data[i + 1:i + 2 + n]
            i += n + 2
        else:
            out += data[i + 1:i + 2] * (257 - n)
            i += 2
    return bytes(out)


class Receiver:
    """Puts the reply to request `rid` together from the bytes of the line. `log` collects the other lines, `acks` what the device said about the request's frames."""

    def __init__(self, rid):
        self.rid, self.log, self.acks, self._line = rid, [], [], bytearray()
        self.restart()

    def restart(self):
        self._parts, self.complete, self.broken = [], False, False

    @property
    def data(self):
        return b"".join(self._parts)

    def feed(self, data):
        self._line += data
        *lines, rest = bytes(self._line).split(b"\n")
        self._line = bytearray(rest)
        for ln in lines:
            self._take(ln.rstrip(b"\r"))

    def _take(self, ln):
        if not ln:
            return
        if not ln.startswith(b"@ew"):
            self.log.append(ln)
            return
        m = _ACK.match(ln) or _REPLY.match(ln)
        if m is None or int(ln[-8:], 16) != zlib.crc32(ln[:-9]):
            self.broken = self.broken or ln.startswith(b"@ewr")
            return
        if int(m[1], 16) != self.rid and not (ln.startswith(b"@ewa") and m[3] == b"bad"):    # a frame that arrived damaged has no id that can be believed
            return
        seq = int(m[2], 16)
        if ln.startswith(b"@ewa"):
            self.acks.append((seq, m[3] == b"ok"))
            return
        if self.complete or seq < len(self._parts):
            return
        if seq > len(self._parts):
            self.broken = True
            return
        try:
            raw = base64.b64decode(m[5], validate=True)
        except binascii.Error:
            self.broken = True
            return
        self._parts.append(unpack(raw) if m[4] == b"p" else raw)
        self.complete = m[3] == b"e"


class UsbDebugError(Exception):
    """The device did not answer, or it refused. `code` is the word in front of the colon of the device's error ("no_answer" when it did not answer at all)."""

    def __init__(self, text, code=None):
        super().__init__(text)
        self.code = code or text.split(":", 1)[0].strip()


class Client:
    """One caller at a time (the port is opened exclusively). `on_log(line: bytes)` gets every line of the console that is not ours."""

    ACK_S, TRIES = 0.7, 6

    def __init__(self, io, on_log=None, clock=time.monotonic):
        self.io, self.on_log, self._clock = io, on_log, clock
        self._rid = int.from_bytes(os.urandom(4), "big")        # a new process does not reuse the id of the last one: the device answers a repeated id from memory

    def _pump(self, rx, timeout):
        data = self.io.read(timeout)
        if data:
            rx.feed(data)
        if rx.log:
            for ln in rx.log:
                if self.on_log is not None:
                    self.on_log(ln)
            rx.log.clear()

    def _send(self, rx, frame, seq):
        for _ in range(self.TRIES):
            rx.acks.clear()
            try:
                self.io.write(frame)
            except TimeoutError:                                 # the port is there and nobody on the device reads it: the same as no answer, and trying again only waits longer
                break
            end = self._clock() + self.ACK_S
            while self._clock() < end:
                self._pump(rx, 0.05)
                if (seq, True) in rx.acks:
                    return
                if any(not ok for _, ok in rx.acks):
                    break                                        # it arrived damaged: again, now
        raise UsbDebugError("no_answer: the device does not answer on this port")

    def raw(self, payload, timeout=30.0):
        self._rid = (self._rid + 1) & 0xffffffff
        rx, frames = Receiver(self._rid), request_frames(self._rid, payload)
        for seq, frame in enumerate(frames):
            self._send(rx, frame, seq)
        end, quiet = self._clock() + timeout, self._clock()
        while not rx.complete:
            before = len(rx._parts)
            self._pump(rx, 0.05)
            now = self._clock()
            if len(rx._parts) != before:
                quiet, end = now, max(end, now + 5.0)            # a long reply that is coming in is not cut off
            if rx.broken or (rx._parts and now - quiet > 1.0 and not rx.complete):
                rx.restart()                                     # a reply frame was lost: the same request again, the device answers from memory and does nothing twice
                for seq, frame in enumerate(frames):
                    self._send(rx, frame, seq)
                quiet = now
            if now > end:
                raise UsbDebugError("no_answer: the device took the request but did not answer it within %d seconds (an app may be busy)" % timeout)
        return rx.data

    def call(self, kind, method, args=None, timeout=30.0):
        """The result map. Raises UsbDebugError when the device refuses the call or the method itself says ok = false."""
        reply = cbor.loads(self.raw(cbor.dumps({"k": kind, "m": method, "a": args or {}}), timeout))
        if not reply.get("ok"):
            raise UsbDebugError(str(reply.get("error", "the device refused the call")))
        result = reply.get("result") or {}
        if result.get("ok") is False:
            raise UsbDebugError(str(result.get("error", "failed")))
        return result

    def install(self, app_id, rev, files, target="sd", perms=None, progress=None, wait=60.0):
        """Install an app the way the Hub does (sys.install): `files` is {path: bytes}, `rev` their hash (the packer's). Returns what the device then says it has. Nothing changes on the device before the last
        chunk was checked by the device itself."""
        listing = [{"p": p, "n": len(b), "h": hashlib.sha256(b).hexdigest()} for p, b in files.items()]
        args = {"id": app_id, "rev": rev, "target": target, "files": listing}
        if perms:
            args["perms"] = dict(perms)          # {class: "auto" | "ask" | "deny"}; without it the device asks the first time the app needs one
        begun = self.call("sys.install", "begin", args)
        try:
            stream = b"".join(files.values())
            step = max(512, min(8192, int(begun.get("chunk_max") or 8192)))
            for off in range(0, len(stream), step):
                self.call("sys.install", "chunk", {"offset": off, "data": stream[off:off + step]})
                if progress is not None:
                    progress(min(off + step, len(stream)), len(stream))
            self.call("sys.install", "commit")
        except UsbDebugError:
            try:
                self.call("sys.install", "abort", timeout=5.0)
            except UsbDebugError:
                pass
            raise
        self.settled(wait)
        for app in self.installed():
            if app["id"] == app_id and app["rev"] == rev:
                return app
        raise UsbDebugError("readback_failed: the device does not report %s at the revision that was sent" % app_id)

    def settled(self, wait=60.0):
        """Wait for the installer to finish what was asked (install, remove, roll back)."""
        end = self._clock() + wait
        while True:
            st = self.call("sys.install", "status")
            if st.get("state") == "done":
                return
            if st.get("state") == "failed":
                raise UsbDebugError(str(st.get("error") or "failed"))
            if self._clock() > end:
                raise UsbDebugError("no_answer: the device did not finish within %d seconds" % wait)
            time.sleep(0.1)

    def installed(self):
        rows = []
        while True:
            r = self.call("sys.install", "list", {"offset": len(rows)})
            rows += r.get("apps") or []
            if not r.get("apps") or len(rows) >= r.get("total", 0):
                return rows

    def follow(self, timeout):
        """Hand console lines to on_log for `timeout` seconds."""
        rx, end = Receiver(self._rid), self._clock() + timeout
        while self._clock() < end:
            self._pump(rx, min(0.2, max(0.0, end - self._clock())))
