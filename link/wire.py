"""BorrowLink 的位元組編解碼（Beacon、frame、HELLO、ACCEPT）。

格式的唯一事實來源是 deps/borrowlink/docs/PROTOCOL.md；這裡的驗證順序和錯誤類別刻意和
deps/borrowlink/src/wire.c 一致，tests/test_link_wire.py 會用 ctypes 載入 wire.c 逐一比對。
"""
import struct

VERSION = 0x01
BEACON_SIZE = 6
FRAME_HEADER_SIZE = 3
HELLO_SIZE = 15
ACCEPT_SIZE = 14

PROFILE_PRESENCE, PROFILE_HTTP, PROFILE_STREAM, PROFILE_MESSAGE = 0, 1, 2, 3
BEACON_REALTIME, BEACON_ANNOUNCEMENT, BEACON_KEEP_CONNECTED = 0x01, 0x02, 0x04
BEACON_KNOWN_MASK = 0x07

OP_DATA, OP_DATA_END_MESSAGE, OP_DATA_END_STREAM, OP_DATA_END_MESSAGE_STREAM = 0x00, 0x01, 0x02, 0x03
OP_HELLO, OP_ACCEPT, OP_STATUS, OP_RESET = 0x10, 0x11, 0x12, 0x13
DATA_OPCODES = (OP_DATA, OP_DATA_END_MESSAGE, OP_DATA_END_STREAM, OP_DATA_END_MESSAGE_STREAM)
CONTROL_OPCODES = (OP_HELLO, OP_ACCEPT, OP_STATUS, OP_RESET)
KNOWN_OPCODES = DATA_OPCODES + CONTROL_OPCODES

DELIVERY_RELIABLE, DELIVERY_REALTIME = 0x00, 0x01

RESET_NO_NETWORK = 0x10
RESET_UPSTREAM_FAILED = 0x11
RESET_UPSTREAM_TIMEOUT = 0x12
RESET_REJECTED = 0x13
RESET_UNSUPPORTED_PROFILE = 0x14
RESET_PROTOCOL_ERROR = 0x15
RESET_BUSY = 0x16
RESET_SECURITY_ERROR = 0x17
RESET_LIMIT_EXCEEDED = 0x18
RESET_UNSUPPORTED_OPCODE = 0x19
RESET_NAMES = {
    0x10: "NO_NETWORK", 0x11: "UPSTREAM_FAILED", 0x12: "UPSTREAM_TIMEOUT", 0x13: "REJECTED",
    0x14: "UNSUPPORTED_PROFILE", 0x15: "PROTOCOL_ERROR", 0x16: "BUSY", 0x17: "SECURITY_ERROR",
    0x18: "LIMIT_EXCEEDED", 0x19: "UNSUPPORTED_OPCODE",
}


class WireError(ValueError):
    """code 對應 wire.c 的 bl_result 名稱（去掉 BL_ERROR_ 前綴）。"""

    def __init__(self, code, msg=""):
        super().__init__("%s%s" % (code, (": " + msg) if msg else ""))
        self.code = code


# ---------------------------------------------------------------- Beacon

def _beacon_validate(version, profile, xid, attempt, flags, encoding):
    if version != VERSION:
        raise WireError("UNSUPPORTED_VERSION")
    if profile > PROFILE_MESSAGE:
        raise WireError("UNSUPPORTED_PROFILE")
    if profile == PROFILE_PRESENCE:
        if xid != 0 or attempt != 0 or (flags & BEACON_KNOWN_MASK) != 0 or (encoding and flags != 0):
            raise WireError("MALFORMED")
    elif xid == 0:
        raise WireError("MALFORMED")
    if encoding and (flags & ~BEACON_KNOWN_MASK & 0xFF) != 0:
        raise WireError("MALFORMED")


def beacon_encode(version, profile, xid, attempt, flags):
    _check_u8(version, profile, attempt, flags)
    _check_u16(xid)
    _beacon_validate(version, profile, xid, attempt, flags, True)
    return struct.pack(">BBHBB", version, profile, xid, attempt, flags)


def beacon_decode(data):
    if len(data) != BEACON_SIZE:
        raise WireError("MALFORMED")
    version, profile, xid, attempt, flags = struct.unpack(">BBHBB", data)
    _beacon_validate(version, profile, xid, attempt, flags, False)
    return {"version": version, "profile": profile, "xid": xid, "attempt": attempt, "flags": flags}


# ---------------------------------------------------------------- frame

def frame_encode(seq, opcode, payload=b""):
    _check_u16(seq)
    _check_u8(opcode)
    if opcode not in KNOWN_OPCODES:
        raise WireError("UNSUPPORTED_OPCODE")
    return struct.pack(">HB", seq, opcode) + bytes(payload)


def frame_decode(data):
    if len(data) < FRAME_HEADER_SIZE:
        raise WireError("MALFORMED")
    seq, opcode = struct.unpack(">HB", data[:3])
    if opcode not in KNOWN_OPCODES:
        raise WireError("UNSUPPORTED_OPCODE")
    return {"seq": seq, "opcode": opcode, "payload": bytes(data[3:])}


# ---------------------------------------------------------------- HELLO / ACCEPT

def _handshake_common(version, delivery, xid, node_id, max_rx):
    if version != VERSION:
        raise WireError("UNSUPPORTED_VERSION")
    if delivery not in (DELIVERY_RELIABLE, DELIVERY_REALTIME):
        raise WireError("UNSUPPORTED_DELIVERY")
    if xid == 0 or node_id == 0 or max_rx == 0:
        raise WireError("MALFORMED")


def _hello_validate(version, profile, delivery, xid, node_id, max_rx):
    _handshake_common(version, delivery, xid, node_id, max_rx)
    if profile == PROFILE_PRESENCE or profile > PROFILE_MESSAGE:
        raise WireError("UNSUPPORTED_PROFILE")
    if profile == PROFILE_HTTP and delivery != DELIVERY_RELIABLE:
        raise WireError("MALFORMED")


def hello_encode(version, profile, delivery, xid, node_id, max_rx):
    _check_u8(version, profile, delivery)
    _check_u16(xid, max_rx)
    _check_u64(node_id)
    _hello_validate(version, profile, delivery, xid, node_id, max_rx)
    return struct.pack(">BBBHQH", version, profile, delivery, xid, node_id, max_rx)


def hello_decode(data):
    if len(data) != HELLO_SIZE:
        raise WireError("MALFORMED")
    version, profile, delivery, xid, node_id, max_rx = struct.unpack(">BBBHQH", data)
    _hello_validate(version, profile, delivery, xid, node_id, max_rx)
    return {"version": version, "profile": profile, "delivery": delivery,
            "xid": xid, "node_id": node_id, "max_rx_payload": max_rx}


def accept_encode(version, delivery, xid, node_id, max_rx):
    _check_u8(version, delivery)
    _check_u16(xid, max_rx)
    _check_u64(node_id)
    _handshake_common(version, delivery, xid, node_id, max_rx)
    return struct.pack(">BBHQH", version, delivery, xid, node_id, max_rx)


def accept_decode(data):
    if len(data) != ACCEPT_SIZE:
        raise WireError("MALFORMED")
    version, delivery, xid, node_id, max_rx = struct.unpack(">BBHQH", data)
    _handshake_common(version, delivery, xid, node_id, max_rx)
    return {"version": version, "delivery": delivery, "xid": xid,
            "node_id": node_id, "max_rx_payload": max_rx}


# ---------------------------------------------------------------- helpers

def _check_u8(*vals):
    for v in vals:
        if not 0 <= v <= 0xFF:
            raise WireError("ARGUMENT", "超出 u8")


def _check_u16(*vals):
    for v in vals:
        if not 0 <= v <= 0xFFFF:
            raise WireError("ARGUMENT", "超出 u16")


def _check_u64(*vals):
    for v in vals:
        if not 0 <= v <= 0xFFFFFFFFFFFFFFFF:
            raise WireError("ARGUMENT", "超出 u64")
