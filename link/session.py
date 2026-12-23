"""BorrowLink session：Stream binding（TCP）上的 HELLO／ACCEPT 與 Message 訊息收發。

Stream binding（提案，見 docs/reference/stream-binding.md）：TCP 上每個 frame 前面加
channel(1 byte)＋length(2 bytes, big-endian)。P1 只做 profile=Message、RELIABLE 這條路徑。
"""
import asyncio
import os
import struct

from link import wire

CH_CONTROL, CH_RELIABLE, CH_REALTIME = 0, 1, 2
DEFAULT_MAX_RX = 2048          # 我們願意收的單一 frame payload 上限（不含 3 bytes frame header）
# 單一邏輯訊息（可跨很多 frame）的上限；這是實作的設定，不是 BorrowLink 線格式的限制（協定只規定每個 frame ≤ max_rx_payload，
# 邏輯訊息的上限由各端自己定）。800×480 的 snapshot（idx8、每像素 1 byte）是 384,000 bytes，原本的 256 KiB 會被 RESET：LIMIT_EXCEEDED。
# 1 MiB 夠到約 100 萬像素的 snapshot；再大的螢幕要先改 snapshot 的格式（打包），不要再加大這個數字。
# The limit is not part of the handshake. A receiver can only end the session over it, with everything else that was under way, so the one that keeps to it is the sender:
# both ends of a Message session send no more than this (MessageTooLarge, before a byte leaves).
DEFAULT_MAX_MESSAGE = 1024 * 1024
MAX_RECORD = 0xFFFF            # length 欄位只有 2 bytes
HANDSHAKE_TIMEOUT = 5.0


class LinkClosed(Exception):
    """對方正常結束（DATA_END_STREAM）或連線被關掉。"""


class LinkReset(Exception):
    """收到對方的 RESET，或我們因違規而送出 RESET。reason 是 wire.RESET_*。"""

    def __init__(self, reason, msg="", local=False):
        super().__init__("RESET %s%s%s" % (wire.RESET_NAMES.get(reason, hex(reason)),
                                           "（本端送出）" if local else "（對方送來）", (" " + msg) if msg else ""))
        self.reason = reason
        self.local = local


class MessageTooLarge(Exception):
    """send_message was given more than the other side takes. Nothing was sent and the session goes on: only the one thing that did not fit fails."""

    def __init__(self, size, limit):
        super().__init__("message of %d bytes, the limit is %d" % (size, limit))
        self.size, self.limit = size, limit


def _channel_for(opcode):
    return CH_CONTROL if opcode in wire.CONTROL_OPCODES else CH_RELIABLE


def _reset_reason_for(err):
    if isinstance(err, wire.WireError) and err.code == "UNSUPPORTED_PROFILE":
        return wire.RESET_UNSUPPORTED_PROFILE
    if isinstance(err, wire.WireError) and err.code == "UNSUPPORTED_OPCODE":
        return wire.RESET_UNSUPPORTED_OPCODE
    return wire.RESET_PROTOCOL_ERROR


class Session:
    def __init__(self, reader, writer, *, role, xid, profile, delivery, my_node_id, peer_node_id,
                 peer_max_rx, my_max_rx, max_message=DEFAULT_MAX_MESSAGE, max_send=None):
        """max_send: the longest message the other side takes; None = the sender has no limit (the HTTP profile, whose body is a stream to its reader)."""
        self.reader, self.writer = reader, writer
        self.role = role
        self.xid, self.profile, self.delivery = xid, profile, delivery
        self.my_node_id, self.peer_node_id = my_node_id, peer_node_id
        self.peer_max_rx, self.my_max_rx = peer_max_rx, my_max_rx
        self.max_message, self.max_send = max_message, max_send
        self.tx_seq = 1            # HELLO／ACCEPT 已用掉 seq 0
        self.rx_seq = 1
        self._buf = bytearray()
        self._wlock = asyncio.Lock()
        self.closed = False
        self._eof = False
        self._sent_end = False     # 已送出本方向的 DATA_END_STREAM
        self.status_log = []

    # -------------------------------------------------------- 底層 frame 收發

    async def _send_frame(self, opcode, payload=b""):
        data = wire.frame_encode(self.tx_seq, opcode, payload)
        self.tx_seq = (self.tx_seq + 1) & 0xFFFF
        ch = _channel_for(opcode)
        self.writer.write(struct.pack(">BH", ch, len(data)) + data)
        await self.writer.drain()

    async def _read_frame(self):
        try:
            ch, frame = await read_record(self.reader, self.my_max_rx + wire.FRAME_HEADER_SIZE)
        except LinkReset as e:
            if e.local:
                await self.reset(e.reason)
            raise
        try:
            f = wire.frame_decode(frame)
        except wire.WireError as e:
            await self._reset_local(_reset_reason_for(e), str(e))
        if ch == CH_REALTIME:
            await self._reset_local(wire.RESET_PROTOCOL_ERROR, "P1 不支援 Realtime channel")
        if _channel_for(f["opcode"]) != ch:
            await self._reset_local(wire.RESET_PROTOCOL_ERROR, "frame 送錯 channel")
        if f["seq"] != self.rx_seq:
            await self._reset_local(wire.RESET_PROTOCOL_ERROR, "seq 不連續（收到 %d，應為 %d）" % (f["seq"], self.rx_seq))
        self.rx_seq = (self.rx_seq + 1) & 0xFFFF
        if len(f["payload"]) > self.my_max_rx and f["opcode"] in wire.DATA_OPCODES:
            await self._reset_local(wire.RESET_LIMIT_EXCEEDED, "frame payload 超過 max_rx_payload")
        return f

    async def _reset_local(self, reason, msg=""):
        await self.reset(reason)
        raise LinkReset(reason, msg, local=True)

    # -------------------------------------------------------- 邏輯訊息

    async def send_message(self, payload, end_stream=False):
        """把一則邏輯訊息切成 DATA…DATA_END_MESSAGE 送出（每個 frame ≤ 對方的 max_rx_payload）。
        end_stream＝True：最後一個 frame 是 DATA_END_MESSAGE_STREAM，本方向同時結束（HTTP profile 的 request 與 response 都是這樣收尾：
        DATA_END_STREAM 是唯一的結束標記）；之後 close() 不會再送一個 DATA_END_STREAM。
        超過 max_send 丟 MessageTooLarge：一個 byte 都沒送出，session 照常。"""
        if self.closed:
            raise LinkClosed("session 已結束")
        if self.max_send is not None and len(payload) > self.max_send:
            raise MessageTooLarge(len(payload), self.max_send)
        payload = bytes(payload)
        step = self.peer_max_rx
        end_op = wire.OP_DATA_END_MESSAGE_STREAM if end_stream else wire.OP_DATA_END_MESSAGE
        async with self._wlock:
            if not payload:
                await self._send_frame(end_op, b"")
            else:
                for i in range(0, len(payload), step):
                    chunk = payload[i:i + step]
                    last = i + step >= len(payload)
                    await self._send_frame(end_op if last else wire.OP_DATA, chunk)
            if end_stream:
                self._sent_end = True

    async def recv_message(self):
        """回傳下一則完整邏輯訊息；對方正常結束時丟 LinkClosed，被 RESET 時丟 LinkReset。"""
        while True:
            if self._eof:
                raise LinkClosed("對方結束串流")
            try:
                f = await self._read_frame()
            except (asyncio.IncompleteReadError, ConnectionError):
                self.closed = True
                raise LinkClosed("連線中斷") from None
            op = f["opcode"]
            if op in (wire.OP_DATA, wire.OP_DATA_END_MESSAGE, wire.OP_DATA_END_STREAM, wire.OP_DATA_END_MESSAGE_STREAM):
                self._buf += f["payload"]
                if len(self._buf) > self.max_message:
                    await self._reset_local(wire.RESET_LIMIT_EXCEEDED, "邏輯訊息超過上限")
                end_msg = op in (wire.OP_DATA_END_MESSAGE, wire.OP_DATA_END_MESSAGE_STREAM)
                end_stream = op in (wire.OP_DATA_END_STREAM, wire.OP_DATA_END_MESSAGE_STREAM)
                msg = None
                if end_msg:
                    msg = bytes(self._buf)
                    self._buf.clear()
                if end_stream and not end_msg and self._buf:
                    # PROTOCOL.md §8：邏輯訊息只傳到一半就 END_STREAM 是協定錯誤，不是正常關閉
                    await self._reset_local(wire.RESET_PROTOCOL_ERROR, "邏輯訊息傳到一半就結束串流")
                if end_stream:
                    self._eof = True            # 只結束對方那個方向；我們這個方向還能送（PROTOCOL.md：DATA_END_STREAM 只關閉發送方向）
                if msg is not None:
                    return msg
                if end_stream:
                    raise LinkClosed("對方結束串流")
            elif op == wire.OP_STATUS:
                self.status_log.append(f["payload"])
            elif op == wire.OP_RESET:
                self.closed = True
                reason = f["payload"][0] if f["payload"] else wire.RESET_PROTOCOL_ERROR
                raise LinkReset(reason)
            else:  # 連線建立後又收到 HELLO／ACCEPT
                await self._reset_local(wire.RESET_PROTOCOL_ERROR, "session 中途收到 HELLO／ACCEPT")

    # -------------------------------------------------------- 結束

    async def reset(self, reason):
        if self.closed:
            return
        self.closed = True
        try:
            await self._send_frame(wire.OP_RESET, bytes([reason]))
        except (ConnectionError, OSError):
            pass
        await self._close_transport()

    async def close(self):
        """正常結束本方向（DATA_END_STREAM）並關掉連線。對方已先結束它的方向時，我們這個方向也要送 END_STREAM 再關。"""
        if not self._sent_end and not self.closed:
            self.closed = True
            self._sent_end = True
            try:
                async with self._wlock:
                    await self._send_frame(wire.OP_DATA_END_STREAM, b"")
            except (ConnectionError, OSError):
                pass
        await self._close_transport()

    async def _close_transport(self):
        try:
            self.writer.close()
            await self.writer.wait_closed()
        except (ConnectionError, OSError):
            pass


async def read_record(reader, max_frame):
    """讀一筆 stream binding 記錄，回傳 (channel, frame bytes)。"""
    try:
        head = await reader.readexactly(3)
        ch, n = struct.unpack(">BH", head)
        if n > max_frame:
            raise LinkReset(wire.RESET_LIMIT_EXCEEDED, "frame 長度 %d 超過上限 %d" % (n, max_frame), local=True)
        body = await reader.readexactly(n)
    except asyncio.IncompleteReadError:
        raise
    if ch > CH_REALTIME:
        raise LinkReset(wire.RESET_PROTOCOL_ERROR, "未知的 channel %d" % ch, local=True)
    return ch, body


def _write_record(writer, seq, opcode, payload):
    data = wire.frame_encode(seq, opcode, payload)
    writer.write(struct.pack(">BH", _channel_for(opcode), len(data)) + data)


async def _read_control(reader, max_frame):
    ch, frame = await read_record(reader, max_frame)
    f = wire.frame_decode(frame)
    if ch != CH_CONTROL:
        raise LinkReset(wire.RESET_PROTOCOL_ERROR, "握手必須走 Control channel", local=True)
    return f


def _max_send(profile):
    return DEFAULT_MAX_MESSAGE if profile == wire.PROFILE_MESSAGE else None


async def initiate(reader, writer, node_id, *, profile=wire.PROFILE_MESSAGE, delivery=wire.DELIVERY_RELIABLE,
                   xid=None, max_rx=DEFAULT_MAX_RX, timeout=HANDSHAKE_TIMEOUT, max_message=DEFAULT_MAX_MESSAGE):
    """發起端：送 HELLO，等 ACCEPT，回傳 Session。"""
    if xid is None:
        xid = int.from_bytes(os.urandom(2), "big") or 1
    hello = wire.hello_encode(wire.VERSION, profile, delivery, xid, node_id, max_rx)
    _write_record(writer, 0, wire.OP_HELLO, hello)
    await writer.drain()
    try:
        f = await asyncio.wait_for(_read_control(reader, max_rx + 3), timeout)
    except asyncio.IncompleteReadError:
        raise LinkClosed("握手時連線中斷") from None
    if f["opcode"] == wire.OP_RESET:
        raise LinkReset(f["payload"][0] if f["payload"] else wire.RESET_PROTOCOL_ERROR)
    if f["opcode"] != wire.OP_ACCEPT or f["seq"] != 0:
        _write_record(writer, 1, wire.OP_RESET, bytes([wire.RESET_PROTOCOL_ERROR]))
        raise LinkReset(wire.RESET_PROTOCOL_ERROR, "握手時收到預期外的 frame", local=True)
    try:
        acc = wire.accept_decode(f["payload"])
    except wire.WireError as e:
        _write_record(writer, 1, wire.OP_RESET, bytes([_reset_reason_for(e)]))
        raise LinkReset(_reset_reason_for(e), str(e), local=True)
    if acc["xid"] != xid or acc["delivery"] > delivery:      # 不能升級 delivery
        _write_record(writer, 1, wire.OP_RESET, bytes([wire.RESET_PROTOCOL_ERROR]))
        raise LinkReset(wire.RESET_PROTOCOL_ERROR, "ACCEPT 與 HELLO 不符", local=True)
    return Session(reader, writer, role="initiator", xid=xid, profile=profile, delivery=acc["delivery"],
                   my_node_id=node_id, peer_node_id=acc["node_id"], peer_max_rx=acc["max_rx_payload"],
                   my_max_rx=max_rx, max_message=max_message, max_send=_max_send(profile))


async def respond(reader, writer, node_id, *, profiles=(wire.PROFILE_MESSAGE,), max_rx=DEFAULT_MAX_RX,
                  timeout=HANDSHAKE_TIMEOUT, max_message=DEFAULT_MAX_MESSAGE):
    """回應端：等 HELLO，驗證後送 ACCEPT（REALTIME 降級成 RELIABLE），回傳 Session。
    不支援的 profile 會先送 RESET：UNSUPPORTED_PROFILE 再丟 LinkReset。"""
    async def bail(reason, msg):
        _write_record(writer, 0, wire.OP_RESET, bytes([reason]))
        try:
            await writer.drain()
        except (ConnectionError, OSError):
            pass
        raise LinkReset(reason, msg, local=True)

    try:
        f = await asyncio.wait_for(_read_control(reader, wire.HELLO_SIZE + 3), timeout)
    except asyncio.IncompleteReadError:
        raise LinkClosed("握手時連線中斷") from None
    except wire.WireError as e:
        await bail(_reset_reason_for(e), str(e))
    if f["opcode"] != wire.OP_HELLO or f["seq"] != 0:
        await bail(wire.RESET_PROTOCOL_ERROR, "第一個 frame 必須是 HELLO（seq 0）")
    try:
        hello = wire.hello_decode(f["payload"])
    except wire.WireError as e:
        await bail(_reset_reason_for(e), str(e))
    if hello["profile"] not in profiles:
        await bail(wire.RESET_UNSUPPORTED_PROFILE, "profile 0x%02x" % hello["profile"])
    delivery = wire.DELIVERY_RELIABLE            # 只做 RELIABLE；REALTIME 降級
    acc = wire.accept_encode(wire.VERSION, delivery, hello["xid"], node_id, max_rx)
    _write_record(writer, 0, wire.OP_ACCEPT, acc)
    await writer.drain()
    return Session(reader, writer, role="responder", xid=hello["xid"], profile=hello["profile"], delivery=delivery,
                   my_node_id=node_id, peer_node_id=hello["node_id"], peer_max_rx=hello["max_rx_payload"],
                   my_max_rx=max_rx, max_message=max_message, max_send=_max_send(hello["profile"]))
