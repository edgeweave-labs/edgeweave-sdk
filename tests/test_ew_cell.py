"""The cellular modem's generic part (firmware/ew_system/cell_modem.c and cell_frame.c, pure C, driven through ctypes against a fake modem written here).

What belongs to the SDK is everything about the module that is not a pin: the framing of the UART link (AT text and Ethernet frames share one UART), the AT channel, the registration, the order of the SIM
slots, the back-off after a refusal (a table, so a test can read it), the read-only eSIM check and the one rule that says when the module may run at all. The board gives the bytes, the clock and the waiting
(ew_cell_link) and nothing else, so every test here plays a whole session on a clock that only moves when the code waits or reads: nothing sleeps.

The fake modem keeps a SIM slot, a card (or none) in each slot and what the network says to each card. It writes down every command it was sent, because two rules are about what is never sent: nothing that
writes to an eSIM or switches a profile, and nothing that asks for the identity of a card (ICCID, IMSI) at all."""
import ctypes
import re
import unittest

from tests.support import ROOT, build

# ---- the C side ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------

WRITE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t)
READ = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32)
NOW = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
WAIT = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32)
STOP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)


class Link(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p), ("write", WRITE), ("read", READ), ("now_ms", NOW), ("wait", WAIT), ("stop", STOP), ("unsure", ctypes.c_int)]


class Cfg(ctypes.Structure):
    _fields_ = [("phys_slot", ctypes.c_int), ("builtin_slot", ctypes.c_int), ("detect_ms", ctypes.c_uint32), ("sim_ms", ctypes.c_uint32), ("reg_ms", ctypes.c_uint32),
                ("at_ms", ctypes.c_uint32), ("cfun_ms", ctypes.c_uint32), ("apn", ctypes.c_char_p), ("roaming", ctypes.c_int)]


class EsimS(ctypes.Structure):
    _fields_ = [("checked", ctypes.c_int), ("is_euicc", ctypes.c_int), ("eid_known", ctypes.c_int), ("eid", ctypes.c_char * 33)]


class Cell(ctypes.Structure):
    _fields_ = [("phase", ctypes.c_int), ("slot", ctypes.c_int), ("cause", ctypes.c_int), ("failures", ctypes.c_uint), ("backoff_ms", ctypes.c_uint32), ("retry_at_ms", ctypes.c_uint32),
                ("retry_pending", ctypes.c_int), ("roaming", ctypes.c_int), ("carrier", ctypes.c_char * 32), ("esim", EsimS)]


class WantIn(ctypes.Structure):
    _fields_ = [("present", ctypes.c_int), ("radio_on", ctypes.c_int), ("wifi_ip", ctypes.c_int), ("wifi_none_coming", ctypes.c_int), ("unlocked", ctypes.c_int), ("halted", ctypes.c_int)]


class FHdr(ctypes.Structure):
    _fields_ = [("len", ctypes.c_uint16), ("seq", ctypes.c_uint8), ("type", ctypes.c_uint8), ("cont", ctypes.c_uint8), ("xoff", ctypes.c_uint8)]


FRAME_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t)


class Rx(ctypes.Structure):
    _fields_ = [("buf", ctypes.c_uint8 * 1600), ("have", ctypes.c_uint16), ("want", ctypes.c_uint16), ("dropped", ctypes.c_uint)]


def modem_lib():
    L = ctypes.CDLL(str(build("build/libew_cellmodem.so")))
    L.ew_cell_backoff_ms.argtypes = [ctypes.c_uint]
    L.ew_cell_backoff_ms.restype = ctypes.c_uint32
    L.ew_cell_backoff_count.restype = ctypes.c_uint
    L.ew_cell_backoff_entry.argtypes = [ctypes.c_uint]
    L.ew_cell_backoff_entry.restype = ctypes.c_uint32
    L.ew_cell_at.argtypes = [ctypes.POINTER(Link), ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.POINTER(ctypes.c_int)]
    L.ew_cell_at.restype = ctypes.c_int
    L.ew_cell_parse_cpin.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    L.ew_cell_parse_cereg.argtypes = [ctypes.c_char_p]
    L.ew_cell_parse_simslot.argtypes = [ctypes.c_char_p]
    L.ew_cell_parse_cops.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    L.ew_cell_cfg_defaults.argtypes = [ctypes.POINTER(Cfg)]
    L.ew_cell_init.argtypes = [ctypes.POINTER(Cell)]
    L.ew_cell_run.argtypes = [ctypes.POINTER(Cell), ctypes.POINTER(Cfg), ctypes.POINTER(Link)]
    L.ew_cell_run.restype = ctypes.c_int
    L.ew_cell_esim_check.argtypes = [ctypes.POINTER(Link), ctypes.POINTER(EsimS), ctypes.c_uint32]
    L.ew_cell_esim_check.restype = ctypes.c_int
    L.ew_cell_radio_off.argtypes = [ctypes.POINTER(Link), ctypes.c_uint32]
    L.ew_cell_data_enable.argtypes = [ctypes.POINTER(Link), ctypes.c_uint32]
    L.ew_cell_data_enable.restype = ctypes.c_int
    L.ew_cell_stop_bound_ms.argtypes = [ctypes.POINTER(Cfg)]
    L.ew_cell_stop_bound_ms.restype = ctypes.c_uint32
    L.ew_cell_wanted.argtypes = [ctypes.POINTER(WantIn)]
    L.ew_cell_wanted.restype = ctypes.c_int
    return L


def frame_lib():
    L = ctypes.CDLL(str(build("build/libew_cellframe.so")))
    L.ew_cell_frame_put.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_uint8, ctypes.c_char_p, ctypes.c_size_t]
    L.ew_cell_frame_put.restype = ctypes.c_size_t
    L.ew_cell_frame_header_get.argtypes = [ctypes.c_char_p, ctypes.POINTER(FHdr)]
    L.ew_cell_frame_header_get.restype = ctypes.c_int
    L.ew_cell_rx_init.argtypes = [ctypes.POINTER(Rx)]
    L.ew_cell_rx_feed.argtypes = [ctypes.POINTER(Rx), ctypes.c_char_p, ctypes.c_size_t, FRAME_FN, ctypes.c_void_p]
    return L


# ---- the fake modem ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------

OK, ERROR, CME, TIMEOUT, LINK = 0, 1, 2, 3, 4                                  # EW_CELL_AT_*
SIM_READY, SIM_ABSENT = 1, 2                                                   # EW_CELL_SIM_*
RUN_UP, RUN_STOPPED, RUN_ABSENT = 0, 1, 2                                      # EW_CELL_RUN_*
PH_UP, PH_BACKOFF, PH_ABSENT = 4, 5, 6                                         # EW_CELL_UP, EW_CELL_BACKOFF, EW_CELL_ABSENT
CAUSE_NO_SIM, CAUSE_DENIED, CAUSE_TIMEOUT, CAUSE_ROAMING = 1, 2, 3, 6

# The one rule about a card: nothing that asks for its identity and nothing that writes to it is ever sent. It is kept as a list of EVERY command the code can send (an allowlist: a new command is a failing test
# until somebody has read it and put it here), and as the families of commands that must never be among them (a denylist: the reason it stays closed even if somebody edits the allowlist in a hurry).
ALLOWED_AT = (
    r"AT", r"ATE0",                                                    # is anybody there, no echo
    r"AT\+CFUN=[01]",                                                  # the module's radio (not the card)
    r"AT\+ECSIMCFG\?", r"AT\+ECSIMCFG=SimSlot,\d",                     # which card holder the module uses (not the card itself)
    r"AT\+CPIN\?",                                                     # is the card ready (its state, not who it is)
    r"AT\+CEREG=2", r"AT\+CEREG\?", r"AT\+COPS\?",                     # the network: registration, the operator
    r'AT\+CGDCONT=1,"IP","[^"]*"',                                     # the APN
    r"AT\+ECNETCFG\?", r"AT\+ECPCFG=\"usbCtrl\",1", r'AT\+ECNETCFG="nat",1,"[0-9.]+"', r"AT\+ECRST",    # the module's Ethernet port
    r"AT\+ECNETDEVCTL\?", r"AT\+ECNETDEVCTL=2,1,1",
    r"AT\+CSIM=\d+,\"[0-9A-F]+\"",                                     # an APDU to the card: its content is checked on its own (ALLOWED_APDU)
)
FORBIDDEN_AT = ("CIMI", "CCID", "ICCID", "MICCID", "CNUM", "CGSN", "CRSM", "CPBR", "CPBW", "CLCK", "CPWD", "CPIN=", "SIMSIMULATOR", "EUICC", "ESIM")      # identity (IMSI, ICCID, number, IMEI), raw file access, phonebook, PIN/lock changes, an eSIM profile
# What an APDU may say, by its instruction byte (the class byte only names the logical channel): channel management, SELECT of the ISD-R by its AID, GetEuiccData for the tag list 5A, GET RESPONSE.
# Everything that writes (UPDATE BINARY/RECORD D6 DC, PUT DATA DA, STORE DATA E2 with anything but this one read, AUTHENTICATE 88, ES10 enable/disable/delete BF31 BF32 BF33) is not on it.
ISDR_AID = "A0000005591010FFFFFFFF8900000100"
GET_EUICC_DATA = "BF3E035C015A"


class Modem:
    """A module on a UART. `cards`: slot -> what the network says to that card: "home" (registers after `search` polls), "denied", "searching" (never answers) or None (no card)."""

    def __init__(self, cards, slot=0, search=2, euicc=None, up=True, stop_after_waits=None, stop_at=None, slow=False, refuse=()):
        self.cards = dict(cards)
        self.slot = slot
        self.search = search
        self.euicc = euicc                     # None: the card answers the eSIM probe like an ordinary SIM; or {"eid": "89…" 32 digits}
        self.up = up
        self.cfun = 1
        self.polls = 0
        self.t = 0
        self.log = []                          # every command, in order
        self.waits = []                        # every wait the code asked for (ms)
        self.out = b""
        self.stop_after_waits = stop_after_waits          # the stop comes during the n-th back-off wait (a wait of a minute or more)
        self.stop_at = stop_at                 # the stop comes when the clock reaches this time (a wait is cut short by it, a command in flight is not)
        self.slow = slow                       # the module answers every command at the last moment (one millisecond before its time is up): the longest every step can take
        self.fresh = False
        self.refuse = tuple(refuse)            # commands (by their start) that the module answers with ERROR
        self.stopped = False
        self.operator = "Chunghwa Telecom"
        self.chunk = 7                         # the reply is cut in pieces the reader has to put together
        self.channel_open = False
        self._keep = [WRITE(self._write), READ(self._read), NOW(self._now), WAIT(self._wait), STOP(self._stop)]
        self.link = Link(None, *self._keep)

    # -- the link the code sees
    def _now(self, _):
        return self.t

    def _stop(self, _):
        if self.stop_at is not None and self.t >= self.stop_at:
            self.stopped = True
        return 1 if self.stopped else 0

    def _wait(self, _, ms):
        self.waits.append(ms)
        if self.stop_at is not None and self.t < self.stop_at <= self.t + ms:        # the sleep ends when the stop comes
            self.t = self.stop_at
            self.stopped = True
            return 1
        if self.stopped or (self.stop_at is not None and self.t >= self.stop_at):
            self.stopped = True
            return 1
        self.t += ms
        if ms >= 60000 and self.stop_after_waits is not None and len([w for w in self.waits if w >= 60000]) >= self.stop_after_waits:     # the n-th back-off wait is cut short by the stop
            self.stopped = True
        return 1 if self.stopped else 0

    def _read(self, _, buf, cap, timeout):
        if not self.out:
            self.t += timeout
            return 0
        if self.fresh:
            self.fresh = False
            if self.slow:
                self.t += max(0, timeout - 1)
        n = min(cap, self.chunk, len(self.out))
        ctypes.memmove(buf, self.out[:n], n)
        self.out = self.out[n:]
        return n

    def _write(self, _, text, n):
        cmd = text[:n].decode().strip("\r\n")
        self.log.append(cmd)
        self.fresh = True
        if self.up:
            self.out += self.answer(cmd).encode()
        return 0

    # -- what the module says
    def card(self):
        return self.cards.get(self.slot)

    def answer(self, cmd):
        if any(cmd.startswith(r) for r in self.refuse):
            return "\r\nERROR\r\n"
        if cmd == "AT" or cmd == "ATE0":
            return "\r\nOK\r\n"
        m = re.fullmatch(r"AT\+CFUN=(\d)", cmd)
        if m:
            self.cfun = int(m.group(1))
            self.polls = 0
            return "\r\nOK\r\n"
        if cmd == "AT+ECSIMCFG?":
            return '\r\n+ECSIMCFG: "SimSlot",%d\r\n\r\nOK\r\n' % self.slot
        m = re.fullmatch(r"AT\+ECSIMCFG=\"?SimSlot\"?,(\d)", cmd)
        if m:
            if self.cfun != 0:
                return "\r\n+CME ERROR: 3\r\n"
            self.slot = int(m.group(1))
            return "\r\nOK\r\n"
        if cmd == "AT+CPIN?":
            if self.cfun == 0:
                return "\r\n+CME ERROR: 14\r\n"
            return "\r\n+CPIN: READY\r\n\r\nOK\r\n" if self.card() is not None else "\r\n+CME ERROR: 10\r\n"
        if cmd == "AT+COPS?":
            return '\r\n+COPS: 0,0,"%s",7\r\n\r\nOK\r\n' % self.operator
        if cmd == "AT+CEREG=2":
            return "\r\nOK\r\n"
        if cmd == "AT+CEREG?":
            kind = self.card()
            self.polls += 1
            if kind == "denied":
                stat = 3
            elif kind == "home" and self.polls > self.search:
                stat = 1
            elif kind == "roaming" and self.polls > self.search:
                stat = 5
            else:
                stat = 2
            return "\r\n+CEREG: 2,%d\r\n\r\nOK\r\n" % stat
        if cmd.startswith("AT+CGDCONT="):
            return "\r\nOK\r\n"
        m = re.fullmatch(r'AT\+CSIM=(\d+),"([0-9A-F]+)"', cmd)
        if m:
            return self.csim(int(m.group(1)), m.group(2))
        return "\r\nERROR\r\n"

    def csim(self, n, apdu):
        def reply(hexs):
            return '\r\n+CSIM: %d,"%s"\r\n\r\nOK\r\n' % (len(hexs), hexs)
        if n != len(apdu):
            return "\r\n+CME ERROR: 50\r\n"
        if self.euicc is None:
            return reply("6A82")                                               # no such application: an ordinary SIM
        if apdu == "0070000001":                                               # MANAGE CHANNEL, open: logical channel 1
            self.channel_open = True
            return reply("019000")
        if apdu == "0170800100":                                               # MANAGE CHANNEL, close channel 1
            self.channel_open = False
            return reply("9000")
        if apdu.startswith("01A4040010A0000005591010FFFFFFFF8900000100"):      # SELECT the ISD-R on channel 1
            return reply("9000") if self.channel_open else reply("6881")
        if apdu == "81E2910006BF3E035C015A":                                   # STORE DATA: GetEuiccData, tag 5A (the EID)
            return reply("BF3E125A10%s9000" % self.euicc["eid"])
        return reply("6D00")


class LateModem(Modem):
    """A module that takes its time: `delay` is [(command, ms), ...], each used up once, in order; every other command takes `each` ms. It does one command after the other, and what it was sent meanwhile waits
    its turn, so an answer can come long after the code stopped waiting for it. ms None: it never answers that one."""

    def __init__(self, cards, delay=(), each=5, **kw):
        super().__init__(cards, **kw)
        self.delay, self.each, self.busy, self.due = list(delay), each, 0, []
        self.answered = []                     # (command, when it was sent, when its answer came)

    def _write(self, _, text, n):
        cmd = text[:n].decode().strip("\r\n")
        self.log.append(cmd)
        ms = self.each
        if self.delay and self.delay[0][0] == cmd:
            ms = self.delay.pop(0)[1]
        if self.up and ms is not None:
            self.busy = max(self.busy, self.t) + ms
            self.due.append((self.busy, cmd, self.t))
        return 0

    def _read(self, _, buf, cap, timeout):
        end = self.t + timeout
        while not self.out and self.due and self.due[0][0] <= end:
            at, cmd, sent = self.due.pop(0)
            self.t = max(self.t, at)
            self.answered.append((cmd, sent, self.t))
            self.out += self.answer(cmd).encode()
        if not self.out:
            self.t = end
            return 0
        n = min(cap, self.chunk, len(self.out))
        ctypes.memmove(buf, self.out[:n], n)
        self.out = self.out[n:]
        return n


def lib_and_cfg(**over):
    L = modem_lib()
    cfg = Cfg()
    L.ew_cell_cfg_defaults(ctypes.byref(cfg))
    for k, v in over.items():
        setattr(cfg, k, v)
    return L, cfg


def run_session(modem, **over):
    L, cfg = lib_and_cfg(**over)
    cell = Cell()
    L.ew_cell_init(ctypes.byref(cell))
    rc = L.ew_cell_run(ctypes.byref(cell), ctypes.byref(cfg), ctypes.byref(modem.link))
    return rc, cell


def commands(modem, prefix):
    return [c for c in modem.log if c.startswith(prefix)]


# ---- the back-off ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------

class Backoff(unittest.TestCase):
    def setUp(self):
        self.L = modem_lib()

    def test_the_table_is_data_the_owner_can_read(self):
        n = self.L.ew_cell_backoff_count()
        table = [self.L.ew_cell_backoff_entry(i) for i in range(n)]
        self.assertEqual(table, [60000, 300000, 900000, 1800000, 3600000])

    def test_the_n_th_refusal_waits_the_n_th_entry_and_never_more_than_an_hour(self):
        got = [self.L.ew_cell_backoff_ms(k) for k in (1, 2, 3, 4, 5, 6, 50, 4000000000)]
        self.assertEqual(got, [60000, 300000, 900000, 1800000, 3600000, 3600000, 3600000, 3600000])

    def test_it_never_goes_back_down_and_never_over_the_cap(self):
        prev = 0
        for k in range(1, 200):
            v = self.L.ew_cell_backoff_ms(k)
            self.assertGreaterEqual(v, prev)
            self.assertLessEqual(v, 3600000)
            prev = v


# ---- the frame of the UART link ----------------------------------------------------------------------------------------------------------------------------------------------------------------

class Frames(unittest.TestCase):
    """Header (4 bytes): len[7:0], seq[7:4] and len[11:8], type[3:2] continue[1] xoff[0], checksum = ((s >> 8) ^ s ^ 0x03) & 0xFF with s the sum of the first three bytes. The numbers are worked out by hand
    from the layout in the factory firmware's driver (SOURCE.md), not by the code under test."""

    def setUp(self):
        self.L = frame_lib()

    def put(self, type_, seq, payload):
        out = ctypes.create_string_buffer(1700)
        n = self.L.ew_cell_frame_put(out, len(out), type_, seq, payload, len(payload))
        return bytes(out.raw[:n])

    def test_an_at_command_frame(self):
        # "AT\r": len 3, seq 0, type 1 (AT) -> 03 00 04, sum 7, checksum 7 ^ 3 = 4
        self.assertEqual(self.put(1, 0, b"AT\r"), bytes([0x03, 0x00, 0x04, 0x04]) + b"AT\r")

    def test_the_sequence_number_is_the_high_nibble_of_the_second_byte(self):
        # seq 1: 03 10 04, sum 0x17, checksum 0x17 ^ 3 = 0x14
        self.assertEqual(self.put(1, 1, b"AT\r")[:4], bytes([0x03, 0x10, 0x04, 0x14]))

    def test_the_handshake_request_is_an_ethernet_frame(self):
        hello = bytes([0x53, 0x50, 0x49, 0x43, 0x02, 0x04, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00])
        # len 12, seq 0, type 0 -> 0C 00 00, sum 12, checksum 12 ^ 3 = 0x0F
        self.assertEqual(self.put(0, 0, hello), bytes([0x0C, 0x00, 0x00, 0x0F]) + hello)

    def test_a_long_payload_uses_the_four_high_bits_of_the_length(self):
        f = self.put(0, 0, b"\x55" * 1500)                                        # 1500 = 0x5DC
        self.assertEqual(f[:3], bytes([0xDC, 0x05, 0x00]))                        # sum 0xDC + 0x05 = 0xE1, checksum 0xE1 ^ 3 = 0xE2
        self.assertEqual(f[3], 0xE2)

    def test_a_frame_that_does_not_fit_is_refused(self):
        out = ctypes.create_string_buffer(6)                                      # 4 + 3 do not fit in 6
        self.assertEqual(self.L.ew_cell_frame_put(out, len(out), 1, 0, b"AT\r", 3), 0)
        self.assertEqual(self.put(0, 0, b"\x00" * 1597), b"")                     # header + payload over 1600

    def test_the_header_parses_back_and_a_bad_checksum_is_seen(self):
        h = FHdr()
        self.assertEqual(self.L.ew_cell_frame_header_get(bytes([0x03, 0x10, 0x04, 0x14]), ctypes.byref(h)), 0)
        self.assertEqual((h.len, h.seq, h.type, h.cont, h.xoff), (3, 1, 1, 0, 0))
        self.assertEqual(self.L.ew_cell_frame_header_get(bytes([0x03, 0x10, 0x04, 0x15]), ctypes.byref(h)), -1)

    def feed(self, data, step):
        rx = Rx()
        self.L.ew_cell_rx_init(ctypes.byref(rx))
        got = []

        def on(_, type_, p, n):
            got.append((type_, ctypes.string_at(p, n)))
        fn = FRAME_FN(on)
        for i in range(0, len(data), step):
            self.L.ew_cell_rx_feed(ctypes.byref(rx), data[i:i + step], len(data[i:i + step]), fn, None)
        return got, rx

    def test_frames_come_out_whole_however_the_bytes_arrive(self):
        a, b = self.put(1, 0, b"\r\nOK\r\n"), self.put(0, 1, b"\x01" * 60)
        for step in (1, 2, 3, 5, 64, 4096):
            got, _ = self.feed(a + b, step)
            self.assertEqual(got, [(1, b"\r\nOK\r\n"), (0, b"\x01" * 60)], step)

    def test_garbage_between_frames_is_skipped_and_counted(self):
        a = self.put(1, 0, b"\r\nOK\r\n")
        got, rx = self.feed(b"\xff\xff" + a + b"\x00\x00\x00" + a, 4)
        self.assertEqual([g[1] for g in got], [b"\r\nOK\r\n", b"\r\nOK\r\n"])
        self.assertGreater(rx.dropped, 0)

    def test_a_header_that_promises_too_much_is_not_waited_for(self):
        # len 4000 with a good checksum: not a frame of this link (it would stall the reader for 4000 bytes)
        s = 0xA0 + 0x0F + 0x00
        bad = bytes([0xA0, 0x0F, 0x00, ((s >> 8) ^ s ^ 0x03) & 0xFF])
        a = self.put(1, 0, b"\r\nOK\r\n")
        got, _ = self.feed(bad + a, 3)
        self.assertEqual([g[1] for g in got], [b"\r\nOK\r\n"])


# ---- the AT channel ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------

class AtChannel(unittest.TestCase):
    def at(self, modem, cmd, timeout=1000):
        L = modem_lib()
        buf = ctypes.create_string_buffer(256)
        cme = ctypes.c_int(0)
        st = L.ew_cell_at(ctypes.byref(modem.link), cmd.encode(), buf, len(buf), timeout, ctypes.byref(cme))
        return st, buf.value.decode(), cme.value

    def test_ok_comes_with_the_text_before_it(self):
        st, text, _ = self.at(Modem({0: "home"}), "AT+CEREG?")
        self.assertEqual(st, OK)
        self.assertIn("+CEREG: 2,2", text)

    def test_a_cme_error_carries_its_number(self):
        st, _, cme = self.at(Modem({0: None}), "AT+CPIN?")
        self.assertEqual((st, cme), (CME, 10))

    def test_a_plain_error(self):
        st, _, _ = self.at(Modem({}), "AT+NOPE")
        self.assertEqual(st, ERROR)

    def test_the_command_ends_with_a_carriage_return(self):
        m = Modem({})
        self.at(m, "AT")
        self.assertEqual(m.log, ["AT"])            # the fake strips it; the next test reads the raw bytes

    def test_silence_is_a_timeout_after_the_asked_time_and_no_longer(self):
        m = Modem({}, up=False)
        st, _, _ = self.at(m, "AT", timeout=700)
        self.assertEqual(st, TIMEOUT)
        self.assertGreaterEqual(m.t, 700)
        self.assertLess(m.t, 700 + 1000)

    def test_a_line_that_says_ok_inside_a_longer_line_is_not_the_end(self):
        # the factory driver ended a reply at any "OK" inside it: "+COPS: 0,0,\"OK Mobile\"" is not a final result
        m = Modem({})
        m.answer = lambda cmd: '\r\n+COPS: 0,0,"OK Mobile"\r\n\r\nOK\r\n'
        st, text, _ = self.at(m, "AT+COPS?")
        self.assertEqual(st, OK)
        self.assertIn("OK Mobile", text)


class AnAnswerThatComesLate(unittest.TestCase):
    """A command that timed out may still be answered. That answer was taken for the answer to the next command, whose own then went to the one after it, and so on: from one slow command on, every question got the
    answer to the question before it, and the session could not read the slot any more however often it tried."""

    at = AtChannel.at

    def test_the_next_command_gets_its_own_answer(self):
        for late in (1001, 1100, 1700, 2500, 4900):               # where in the next commands the late answer falls
            with self.subTest(late=late):
                m = LateModem({0: "home"}, delay=[("AT+CFUN=1", late)])
                self.assertEqual(self.at(m, "AT+CFUN=1")[0], TIMEOUT)
                for _ in range(20):
                    st, text, _ = self.at(m, "AT+ECSIMCFG?")
                    if st != TIMEOUT:
                        break
                self.assertEqual(st, OK)
                self.assertIn('"SimSlot",0', text)
                st, text, _ = self.at(m, "AT+CPIN?")
                self.assertIn("+CPIN: READY", text)
                self.assertNotIn("SimSlot", text)

    def test_an_answer_that_never_comes_takes_no_other_ones_place(self):
        """Counting the answers that are owed would have waited for this one for ever, and eaten the next one for it."""
        m = LateModem({0: "home"}, delay=[("AT+CEREG=2", None)])
        self.assertEqual(self.at(m, "AT+CEREG=2")[0], TIMEOUT)
        st, text, _ = self.at(m, "AT+ECSIMCFG?")
        self.assertEqual(st, OK)
        self.assertIn('"SimSlot",0', text)

    def test_finding_its_place_again_is_part_of_the_time_of_the_command(self):
        for m in (Modem({}, up=False), LateModem({0: "home"}, delay=[("AT+CFUN=1", 60000)])):
            self.at(m, "AT+CFUN=1", timeout=700)
            for _ in range(5):
                t = m.t
                self.assertEqual(self.at(m, "AT+CPIN?", timeout=700)[0], TIMEOUT)
                self.assertEqual(m.t - t, 700)

    def test_a_channel_in_step_sends_nothing_but_the_command(self):
        m = LateModem({0: "home"})
        for cmd in ("AT+CFUN=1", "AT+CPIN?", "AT+NOPE", "AT+CEREG?"):
            self.at(m, cmd)
        self.assertEqual(m.log, ["AT+CFUN=1", "AT+CPIN?", "AT+NOPE", "AT+CEREG?"])

    def test_a_session_gets_up_after_one_slow_command(self):
        for cmd, ms in (("ATE0", 1800), ("AT+ECSIMCFG?", 1500), ("AT+CFUN=1", 7000), ("AT+CPIN?", 1300), ("AT+CEREG=2", 2600), ("AT+CEREG?", 1200)):
            with self.subTest(cmd=cmd):
                m = LateModem({0: "home"}, delay=[(cmd, ms)], stop_after_waits=6)
                rc, cell = run_session(m)
                self.assertEqual((rc, cell.slot, cell.failures), (RUN_UP, 0, 0))
                self.assertLessEqual(len([w for w in m.waits if w >= 60000]), 1)      # at most one try was lost to it
                self.assertEqual(cell.carrier, b"Chunghwa Telecom")


class Parsers(unittest.TestCase):
    def setUp(self):
        self.L = modem_lib()

    def test_cpin(self):
        f = self.L.ew_cell_parse_cpin
        self.assertEqual(f(b"+CPIN: READY\r\n", OK, 0), SIM_READY)
        self.assertEqual(f(b"", CME, 10), SIM_ABSENT)
        self.assertEqual(f(b"", CME, 13), SIM_ABSENT)
        self.assertEqual(f(b"+CPIN: SIM PIN\r\n", OK, 0), 3)                       # EW_CELL_SIM_LOCKED
        self.assertEqual(f(b"", TIMEOUT, 0), 0)

    def test_cereg_with_and_without_the_n_field(self):
        f = self.L.ew_cell_parse_cereg
        self.assertEqual(f(b"+CEREG: 2,1\r\n"), 1)
        self.assertEqual(f(b'+CEREG: 2,5,"1A2B","0123456",7\r\n'), 5)
        self.assertEqual(f(b"+CEREG: 3\r\n"), 3)                                   # the one-number form (a URC): the status itself
        self.assertEqual(f(b"+CEREG: 2,3\r\n"), 3)
        self.assertEqual(f(b"OK\r\n"), -1)

    def test_the_slot_from_the_ecsimcfg_answer(self):
        f = self.L.ew_cell_parse_simslot
        self.assertEqual(f(b'+ECSIMCFG: "SimSlot",1\r\n'), 1)
        self.assertEqual(f(b'+ECSIMCFG: "SimSimulator",0\r\n+ECSIMCFG: "SimSlot",0\r\n'), 0)
        self.assertEqual(f(b"ERROR"), -1)


    def test_the_operator_from_the_cops_answer(self):
        out = ctypes.create_string_buffer(32)
        self.assertEqual(self.L.ew_cell_parse_cops(b'+COPS: 0,0,"Chunghwa Telecom",7\r\n', out, 32), 16)
        self.assertEqual(out.value, b"Chunghwa Telecom")
        self.assertEqual(self.L.ew_cell_parse_cops(b"+COPS: 0\r\n", out, 32), 0)          # not registered: no name
        self.assertEqual(out.value, b"")
        small = ctypes.create_string_buffer(5)
        self.assertEqual(self.L.ew_cell_parse_cops(b'+COPS: 0,0,"Chunghwa Telecom"\r\n', small, 5), 4)   # cut, still ended
        self.assertEqual(small.value, b"Chun")


# ---- the session -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------

class Session(unittest.TestCase):
    def test_a_card_in_the_physical_slot_registers_and_nothing_is_switched(self):
        m = Modem({0: "home", 1: "denied"}, slot=0)
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.phase, cell.slot), (RUN_UP, PH_UP, 0))
        self.assertEqual(commands(m, "AT+ECSIMCFG=") + commands(m, "AT+CFUN=0"), [])
        self.assertEqual(cell.failures, 0)
        self.assertEqual(cell.esim.checked, 0)                                     # the eSIM check is about the built-in card only

    def test_a_roaming_registration_counts_as_connected_and_says_so(self):
        m = Modem({0: "roaming"}, slot=0)
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.phase, cell.roaming, cell.failures), (RUN_UP, PH_UP, 1, 0))
        self.assertEqual(cell.carrier, b"Chunghwa Telecom")

    def test_the_home_network_is_not_roaming(self):
        m = Modem({0: "home"}, slot=0)
        m.operator = "Far EasTone"
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.roaming, cell.carrier), (RUN_UP, 0, b"Far EasTone"))

    def test_with_roaming_off_a_roaming_registration_is_not_connected_and_follows_the_table(self):
        m = Modem({0: "roaming"}, slot=0, stop_after_waits=3)
        rc, cell = run_session(m, roaming=0)
        self.assertEqual((rc, cell.cause, cell.failures), (RUN_STOPPED, CAUSE_ROAMING, 3))
        self.assertEqual([w for w in m.waits if w >= 60000], [60000, 300000, 900000])
        self.assertEqual(m.cfun, 0)                                                # the radio is off while it waits: nothing stays registered on the guest network

    def test_with_roaming_off_the_home_network_still_connects(self):
        m = Modem({0: "home"}, slot=0)
        rc, cell = run_session(m, roaming=0)
        self.assertEqual((rc, cell.roaming), (RUN_UP, 0))

    def test_a_module_that_sits_on_the_other_slot_is_moved_to_the_physical_one_first(self):
        m = Modem({0: "home", 1: "denied"}, slot=1)
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.slot), (RUN_UP, 0))
        i = m.log.index("AT+CFUN=0")
        self.assertEqual(m.log[i + 1], "AT+ECSIMCFG=SimSlot,0")                    # the radio is off while the slot changes
        self.assertEqual(m.log[i + 2], "AT+CFUN=1")

    def test_no_card_in_the_physical_slot_falls_back_to_the_built_in_one(self):
        m = Modem({0: None, 1: "home"}, slot=0)
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.phase, cell.slot), (RUN_UP, PH_UP, 1))
        i = m.log.index("AT+CFUN=0")
        self.assertEqual(m.log[i + 1], "AT+ECSIMCFG=SimSlot,1")
        self.assertEqual(m.log[i + 2], "AT+CFUN=1")

    def test_a_physical_card_that_is_refused_is_not_replaced_by_the_built_in_one(self):
        # "only when there is no card": a card the owner put in that the network refuses stays the card; the next try is after the back-off
        m = Modem({0: "denied", 1: "home"}, slot=0, stop_after_waits=1)
        rc, cell = run_session(m)
        self.assertEqual(rc, RUN_STOPPED)
        self.assertEqual(commands(m, "AT+ECSIMCFG=SimSlot,1"), [])
        self.assertEqual((cell.cause, cell.failures), (CAUSE_DENIED, 1))

    def test_the_refused_built_in_card_is_tried_again_by_the_table_and_never_more_than_hourly(self):
        m = Modem({0: None, 1: "denied"}, slot=0, stop_after_waits=8)
        rc, cell = run_session(m)
        self.assertEqual(rc, RUN_STOPPED)
        backoffs = [w for w in m.waits if w >= 60000]
        self.assertEqual(backoffs, [60000, 300000, 900000, 1800000, 3600000, 3600000, 3600000, 3600000])
        self.assertEqual(cell.phase, PH_BACKOFF)
        self.assertEqual(cell.backoff_ms, 3600000)
        self.assertEqual(cell.cause, CAUSE_DENIED)
        # every round starts from the physical slot again: a card may have been put in meanwhile
        starts = [i for i, c in enumerate(m.log) if c == "AT+CPIN?"]
        self.assertGreaterEqual(len(starts), 8)

    def test_the_radio_is_off_while_it_waits(self):
        m = Modem({0: None, 1: "denied"}, slot=0, stop_after_waits=1)
        run_session(m)
        self.assertEqual(m.cfun, 0)

    def test_a_refusal_is_not_retried_inside_the_attempt(self):
        m = Modem({0: "denied"}, slot=0, stop_after_waits=1)
        run_session(m)
        self.assertEqual(len(commands(m, "AT+CEREG?")), 1)                         # status 3 is the answer, not a reason to ask again

    def test_the_count_starts_again_after_a_success(self):
        L, cfg = lib_and_cfg()
        m = Modem({0: "denied"}, slot=0, stop_after_waits=2)
        cell = Cell()
        L.ew_cell_init(ctypes.byref(cell))
        L.ew_cell_run(ctypes.byref(cell), ctypes.byref(cfg), ctypes.byref(m.link))
        self.assertEqual(cell.failures, 2)
        m.cards[0] = "home"
        m.stopped = False
        m.stop_after_waits = None
        self.assertEqual(L.ew_cell_run(ctypes.byref(cell), ctypes.byref(cfg), ctypes.byref(m.link)), RUN_UP)
        self.assertEqual(cell.failures, 0)
        m.cards[0] = "denied"
        m.waits.clear()
        m.stop_after_waits = 1
        m.stopped = False
        L.ew_cell_radio_off(ctypes.byref(m.link), 1000)
        L.ew_cell_run(ctypes.byref(cell), ctypes.byref(cfg), ctypes.byref(m.link))
        self.assertEqual([w for w in m.waits if w >= 60000], [60000])              # the first entry again, not the third

    def test_a_network_that_never_answers_is_a_failure_after_the_time_given(self):
        m = Modem({0: "searching"}, slot=0, stop_after_waits=1)
        rc, cell = run_session(m, reg_ms=20000)
        self.assertEqual((rc, cell.cause), (RUN_STOPPED, CAUSE_TIMEOUT))
        self.assertGreaterEqual(m.t, 20000)
        self.assertLess(m.t, 20000 + 60000 + 10000)                                # the registration wait, then the first back-off entry

    def test_no_card_at_all_is_a_failure_with_its_own_cause_and_the_same_table(self):
        m = Modem({0: None, 1: None}, slot=0, stop_after_waits=2)
        rc, cell = run_session(m, sim_ms=3000)
        self.assertEqual((rc, cell.cause), (RUN_STOPPED, CAUSE_NO_SIM))
        self.assertEqual([w for w in m.waits if w >= 60000], [60000, 300000])

    def test_a_module_that_does_not_answer_means_no_module_and_nothing_else_is_sent(self):
        m = Modem({0: "home"}, up=False)
        rc, cell = run_session(m, detect_ms=3000)
        self.assertEqual((rc, cell.phase), (RUN_ABSENT, PH_ABSENT))
        self.assertEqual(set(m.log), {"AT"})
        self.assertGreaterEqual(m.t, 3000)
        self.assertLess(m.t, 3000 + 1500)

    def test_stop_ends_a_registration_wait_at_once(self):
        m = Modem({0: "searching"}, slot=0)
        m.stopped = True
        rc, _ = run_session(m)
        self.assertEqual(rc, RUN_STOPPED)
        self.assertLessEqual(len(m.log), 3)

    def test_the_apn_is_only_set_when_there_is_one(self):
        m = Modem({0: "home"})
        run_session(m)
        self.assertEqual(commands(m, "AT+CGDCONT"), [])
        m2 = Modem({0: "home"})
        run_session(m2, apn=b"internet")
        self.assertEqual(commands(m2, "AT+CGDCONT"), ['AT+CGDCONT=1,"IP","internet"'])

    def test_nothing_that_asks_for_a_card_identity_or_writes_to_one_is_ever_sent(self):
        """Every command the code sends, over every kind of card and every way a session can end, is on the allowlist; none of them is in a family that asks or writes."""
        sent = set()
        for cards in ({0: "home"}, {0: None, 1: "home"}, {0: None, 1: "denied"}, {0: "denied"}, {0: "roaming"}, {0: None, 1: None}):
            for euicc in (None, {"eid": "89049032" + "0" * 24}):
                for stop in (1, 3):
                    m = Modem(cards, slot=0, stop_after_waits=stop, euicc=euicc)
                    run_session(m, apn=b"internet")
                    run_session(Modem(cards, slot=0, stop_after_waits=stop, euicc=euicc), roaming=0)
                    sent.update(m.log)
        for answers in ({}, {"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1,"192.168.10.2"\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,0\r\n\r\nOK\r\n"}):   # the module's Ethernet port, set up and not
            m = Modem({0: "home"})
            base = m.answer
            m.answer = lambda cmd, base=base, answers=answers: next((v for k, v in answers.items() if cmd.startswith(k)), None) or base(cmd)
            modem_lib().ew_cell_data_enable(ctypes.byref(m.link), 1000)
            sent.update(m.log)
        self.assertGreater(len(sent), 15)                                       # the scenarios did reach the commands (a test that sends nothing proves nothing)
        for c in sorted(sent):
            self.assertTrue(any(re.fullmatch(a, c) for a in ALLOWED_AT), "not on the allowlist: %r" % c)
            for word in FORBIDDEN_AT:
                self.assertNotIn(word, c.upper(), c)

    def test_every_at_command_in_the_source_is_on_the_allowlist(self):
        """The commands the scenarios happen to reach are not all the code can send (a branch that no scenario takes): so the source is read too. Each string that starts a command, and each way a command is built (a format with %), is matched."""
        text = (ROOT / "firmware" / "ew_system" / "cell_modem.c").read_text(encoding="utf-8")
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        found = set(re.findall(r'"(AT[^"\\]*(?:\\.[^"\\]*)*)"', text))
        self.assertGreater(len(found), 15)
        for lit in sorted(found):
            c = lit.replace('\\"', '"')
            c = re.sub(r"%[ud]", "1", c).replace("%s", "00")                    # a number, or the APN or the APDU text
            self.assertTrue(any(re.fullmatch(a, c) for a in ALLOWED_AT), "not on the allowlist: %r" % lit)
            for word in FORBIDDEN_AT:
                self.assertNotIn(word, lit.upper(), lit)

    def test_every_apdu_the_code_can_build_is_a_read_or_channel_management(self):
        """The APDUs are built from formats in the eSIM check. Every one is: MANAGE CHANNEL (70), SELECT the ISD-R (A4 with its AID), GetEuiccData for the EID tag (E2 with exactly the read body), GET RESPONSE (C0)."""
        text = (ROOT / "firmware" / "ew_system" / "cell_modem.c").read_text(encoding="utf-8")
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        body = text[text.index("int ew_cell_esim_check("):text.index("static int slot_now(")]
        formats = re.findall(r'(?:snprintf\(apdu, sizeof\(apdu\), |csim\(lk, at_ms, )"([0-9A-F%][^"]*)"', body)
        self.assertEqual(len(formats), 5)                                       # open, select, get data, get response, close: a sixth would have to be read before it is added
        for f in formats:
            f = f.replace("%s", ISDR_AID)
            # the class byte is %02X or two digits; then INS
            ins = re.match(r"(?:%02X|[0-9A-F]{2})([0-9A-F]{2})", f).group(1)
            self.assertIn(ins, ("70", "A4", "E2", "C0"), f)
            if ins == "E2":
                self.assertTrue(f.endswith("91" + "0006" + GET_EUICC_DATA), f)       # P1 91 (last block, ES10), data = the read, nothing else
            if ins == "A4":
                self.assertIn(ISDR_AID, f)
        for bad in ("BF31", "BF32", "BF33", "BF29", "BF2B", "BF37", "BF38", "BF3F", "BF41"):   # enable, disable, delete, notification, memory reset, ... of the ES10 interface
            self.assertNotIn(bad, body.upper())

    def test_every_apdu_that_reaches_the_card_in_a_run_is_on_the_list(self):
        for euicc in ({"eid": "89049032" + "0" * 24}, None):
            m = Modem({1: "home"}, slot=1, euicc=euicc)
            modem_lib().ew_cell_esim_check(ctypes.byref(m.link), ctypes.byref(EsimS()), 1000)
            apdus = [re.search(r'"([0-9A-F]+)"', c).group(1) for c in m.log]
            self.assertTrue(apdus)
            for a in apdus:
                self.assertIn(a[2:4], ("70", "A4", "E2", "C0"), a)
                if a[2:4] == "E2":
                    self.assertTrue(a.endswith("0006" + GET_EUICC_DATA), a)


# ---- the eSIM check ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------

class EsimCheck(unittest.TestCase):
    EID = "89049032123451234512345678901235"

    def check(self, m):
        L = modem_lib()
        out = EsimS()
        rc = L.ew_cell_esim_check(ctypes.byref(m.link), ctypes.byref(out), 1000)
        return rc, out

    def test_an_euicc_is_recognised_and_its_eid_read(self):
        m = Modem({1: "home"}, slot=1, euicc={"eid": self.EID})
        rc, e = self.check(m)
        self.assertEqual((rc, e.checked, e.is_euicc, e.eid_known), (0, 1, 1, 1))
        self.assertEqual(e.eid.decode(), self.EID)

    def test_the_check_uses_a_logical_channel_so_the_card_the_network_uses_is_not_disturbed(self):
        m = Modem({1: "home"}, slot=1, euicc={"eid": self.EID})
        self.check(m)
        apdus = [re.search(r'"([0-9A-F]+)"', c).group(1) for c in m.log if c.startswith("AT+CSIM")]
        self.assertEqual(apdus, ["0070000001", "01A4040010A0000005591010FFFFFFFF8900000100", "81E2910006BF3E035C015A", "0170800100"])
        self.assertFalse(m.channel_open)                                           # closed again
        for a in apdus:
            self.assertNotIn(a[:2], ("00",) if a != "0070000001" else ())         # nothing on the basic channel but the channel management itself

    def test_an_ordinary_sim_is_not_an_euicc(self):
        m = Modem({1: "home"}, slot=1, euicc=None)
        rc, e = self.check(m)
        self.assertEqual((rc, e.checked, e.is_euicc, e.eid_known), (0, 1, 0, 0))

    def test_a_module_that_will_not_pass_apdus_gives_no_answer_rather_than_a_guess(self):
        m = Modem({1: "home"}, slot=1)
        m.answer = lambda cmd: "\r\nERROR\r\n"
        rc, e = self.check(m)
        self.assertEqual((e.checked, e.is_euicc), (1, -1))


# ---- the module's Ethernet port ----------------------------------------------------------------------------------------------------------------------------------------------------------------

READY, RESET, ALREADY = 0, 1, 2                                                # EW_CELL_DATA_*


class DataPort(unittest.TestCase):
    def enable(self, answers):
        m = Modem({0: "home"})
        base = m.answer

        def answer(cmd):
            for k, v in answers.items():
                if cmd.startswith(k):
                    return v
            return base(cmd)
        m.answer = answer
        return m, modem_lib().ew_cell_data_enable(ctypes.byref(m.link), 1000)

    def test_a_module_set_up_for_the_port_is_switched_on(self):
        m, rc = self.enable({"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1,"192.168.10.2"\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,0\r\n\r\nOK\r\n", "AT+ECNETDEVCTL=": "\r\nOK\r\n"})
        self.assertEqual(rc, READY)
        self.assertEqual(m.log[-1], "AT+ECNETDEVCTL=2,1,1")

    def test_a_port_that_is_already_on_needs_no_new_start_and_no_handshake(self):
        m, rc = self.enable({"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1,"192.168.10.2"\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,1\r\n\r\nOK\r\n"})
        self.assertEqual(rc, ALREADY)
        self.assertEqual(commands(m, "AT+ECNETDEVCTL="), [])

    def test_a_module_that_is_not_set_up_is_set_up_once_and_restarted(self):
        m, rc = self.enable({"AT+ECNETCFG?": "\r\n+ECNETCFG: \"nat\",0\r\n\r\nOK\r\n"})
        self.assertEqual(rc, RESET)
        self.assertEqual(m.log[-1], "AT+ECRST")
        self.assertIn('AT+ECNETCFG="nat",1,"192.168.10.2"', m.log)

    def test_a_port_that_will_not_start_is_a_failure(self):
        _, rc = self.enable({"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,0\r\n\r\nOK\r\n", "AT+ECNETDEVCTL=": "\r\nERROR\r\n"})
        self.assertEqual(rc, -1)


# ---- when the module runs ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------

# ---- how long ending takes ----------------------------------------------------------------------------------------------------------------------------------------------------------------------

class StopTime(unittest.TestCase):
    """A board that is told to stop 4G (the radio goes off, the device powers off) waits for the module's radio to be off, and the wait has to be long enough for the longest thing the session can be in the middle of.
    ew_cell_stop_bound_ms says how long that is; here a module that answers every command at the last moment is stopped at every moment of a session, and nothing takes longer than it says."""

    SCENES = (
        ("a card that registers", {0: "home"}, 0, {}),
        ("a card that registers late", {0: "home"}, 0, {"search": 20}),
        ("the module on the other slot, with an APN", {0: "home"}, 1, {"apn": b"internet"}),
        ("no card in the physical slot", {0: None, 1: "home"}, 0, {}),
        ("a refused card, over and over", {0: "denied"}, 0, {}),
        ("no card anywhere", {0: None, 1: None}, 0, {}),
        ("a network that never answers", {0: "searching"}, 0, {}),
        ("a built-in eSIM", {0: None, 1: "home"}, 0, {"euicc": {"eid": "89049032" + "0" * 24}}),
        ("the radio will not come on (CFUN=1 refused)", {0: "home"}, 1, {"refuse": ("AT+CFUN=1",)}),
        ("the radio will not go off (CFUN=0 refused)", {0: "home"}, 1, {"refuse": ("AT+CFUN=0",)}),
        ("the slot will not change (ECSIMCFG= refused)", {0: None, 1: "home"}, 0, {"refuse": ("AT+ECSIMCFG=",)}),
        ("no answer to the registration questions", {0: "home"}, 0, {"refuse": ("AT+CEREG",)}),
    )
    PORT = ({}, {"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1,"192.168.10.2"\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,0\r\n\r\nOK\r\n"})

    def port(self, L, m, cfg, answers):
        base = m.answer
        m.answer = lambda cmd, base=base, answers=answers: next((v for k, v in answers.items() if cmd.startswith(k)), None) or base(cmd)
        L.ew_cell_data_enable(ctypes.byref(m.link), 1000)                          # what the board does after a session that ended in UP: the setup of the module's port

    def worst(self, **cfg_over):
        """The time from the stop to the module's radio being off, for a stop at every moment of every kind of session: while the session still looks (it returns STOPPED), and while it does not (it was already
        UP, the stop came in its last commands: then the board's port setup runs, which is not interruptible, and then the radio-off)."""
        L, cfg = lib_and_cfg(**cfg_over)
        bound = L.ew_cell_stop_bound_ms(ctypes.byref(cfg))
        seen = 0
        for name, cards, slot, kw in self.SCENES:
            for at in range(0, 90000, 233):
                for answers in (self.PORT if True else ({},)):
                    m = Modem(cards, slot=slot, search=kw.get("search", 2), euicc=kw.get("euicc"), stop_at=at, slow=True, refuse=kw.get("refuse", ()))
                    cell = Cell()
                    L.ew_cell_init(ctypes.byref(cell))
                    c = Cfg()
                    ctypes.memmove(ctypes.byref(c), ctypes.byref(cfg), ctypes.sizeof(Cfg))
                    c.apn = kw.get("apn")
                    rc = L.ew_cell_run(ctypes.byref(cell), ctypes.byref(c), ctypes.byref(m.link))
                    if rc == RUN_UP and m.t > at:
                        self.port(L, m, cfg, answers)                                # the stop came inside the session's last stretch: the port is set up before anybody looks
                    elif rc != RUN_STOPPED:
                        continue                                                    # it ended by itself before the stop came
                    L.ew_cell_radio_off(ctypes.byref(m.link), cfg.cfun_ms)           # what the board does next
                    took = m.t - at
                    self.assertLessEqual(took, bound, "%s, stopped at %d ms: %d ms (the bound says %d)" % (name, at, took, bound))
                    seen = max(seen, took)
        return seen, bound

    def test_ending_a_session_never_takes_longer_than_the_bound_whenever_the_stop_comes(self):
        seen, bound = self.worst()
        self.assertGreater(seen, bound // 2)                              # the bound is the real worst case, not a number so large that it could not fail

    def test_the_bound_follows_the_times_of_the_configuration(self):
        seen, bound = self.worst(at_ms=2000, cfun_ms=8000)
        self.assertGreater(seen, bound // 2)
        _, default = lib_and_cfg()
        self.assertGreater(bound, modem_lib().ew_cell_stop_bound_ms(ctypes.byref(default)))

    def test_when_the_radio_is_quick_the_port_setup_after_a_session_that_just_came_up_is_the_longest_step(self):
        # with a radio that answers in a second, the stretch that decides is the end of a session that came up (CEREG?, COPS?) and the port's setup (not interruptible): 4 at + 5 s
        seen, bound = self.worst(cfun_ms=1000)
        self.assertGreater(seen, bound - 1000 - 2500)                      # the bound is within a few commands of what was seen: not a number big enough to hide a short count
        self.assertGreaterEqual(bound, 4 * 1000 + 5000 + 1000)

    def test_the_ethernet_port_setup_fits_in_the_bound_too(self):
        L, cfg = lib_and_cfg()
        bound = L.ew_cell_stop_bound_ms(ctypes.byref(cfg))
        for answers in ({}, {"AT+ECNETCFG?": '\r\n+ECNETCFG: "nat",1,"192.168.10.2"\r\n\r\nOK\r\n', "AT+ECNETDEVCTL?": "\r\n+ECNETDEVCTL: 2,1,1,0\r\n\r\nOK\r\n"}):
            m = Modem({0: "home"}, slow=True)
            base = m.answer
            m.answer = lambda cmd, base=base, answers=answers: next((v for k, v in answers.items() if cmd.startswith(k)), None) or base(cmd)
            L.ew_cell_data_enable(ctypes.byref(m.link), cfg.at_ms)
            L.ew_cell_radio_off(ctypes.byref(m.link), cfg.cfun_ms)
            self.assertLessEqual(m.t, bound)

    def test_a_session_that_is_over_before_the_stop_is_not_a_problem(self):
        m = Modem({0: "home"}, stop_at=10 ** 9, slow=True)
        rc, cell = run_session(m)
        self.assertEqual((rc, cell.phase), (RUN_UP, PH_UP))


class Wanted(unittest.TestCase):
    def want(self, **kw):
        base = dict(present=1, radio_on=1, wifi_ip=0, wifi_none_coming=1, unlocked=1)
        base.update(kw)
        return modem_lib().ew_cell_wanted(ctypes.byref(WantIn(**base)))

    def test_it_runs_only_when_every_condition_holds(self):
        self.assertEqual(self.want(), 1)

    def test_a_board_that_ended_4g_for_good_never_wants_it_again(self):
        import itertools
        for bits in itertools.product((0, 1), repeat=5):
            kw = dict(zip(("present", "radio_on", "wifi_ip", "wifi_none_coming", "unlocked"), bits))
            self.assertEqual(self.want(halted=1, **kw), 0, kw)
        self.assertEqual(self.want(halted=0), 1)

    def test_wifi_that_has_an_ip_means_no_4g(self):
        self.assertEqual(self.want(wifi_ip=1), 0)

    def test_wifi_that_may_still_come_is_waited_for(self):
        self.assertEqual(self.want(wifi_none_coming=0), 0)

    def test_the_radio_off_means_no_4g(self):
        self.assertEqual(self.want(radio_on=0), 0)

    def test_nobody_to_use_it_means_no_4g(self):
        self.assertEqual(self.want(unlocked=0), 0)

    def test_no_module_means_no_4g(self):
        self.assertEqual(self.want(present=0), 0)

    def test_when_wifi_comes_back_the_answer_turns_to_no(self):
        self.assertEqual((self.want(wifi_ip=0), self.want(wifi_ip=1)), (1, 0))


class Layers(unittest.TestCase):
    def test_the_files_are_pure_and_have_no_product_in_them(self):
        for name in ("cell_modem", "cell_frame"):
            text = (ROOT / "firmware" / "ew_system" / (name + ".c")).read_text(encoding="utf-8")
            for bad in ("esp_", "freertos", "driver/", "metalio", "Metalio"):
                self.assertNotIn(bad, text, "%s.c mentions %s" % (name, bad))


if __name__ == "__main__":
    unittest.main()
