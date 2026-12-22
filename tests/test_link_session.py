import asyncio
import struct
import unittest

from link import message as M
from link import session, wire


def run(coro):
    return asyncio.run(asyncio.wait_for(coro, 5))


class Pair:
    """在 127.0.0.1 上開一個回應端，測試對它發起連線。"""

    def __init__(self, **respond_kw):
        self.respond_kw = respond_kw
        self.raws = []
        self.accepted = []
        self.server_session = asyncio.get_running_loop().create_future()
        self.server_error = asyncio.get_running_loop().create_future()

    async def __aenter__(self):
        async def on_conn(r, w):
            self.accepted.append(w)
            try:
                s = await session.respond(r, w, 0xAAAA, **self.respond_kw)
                self.server_session.set_result(s)
            except Exception as e:  # noqa: BLE001
                self.server_error.set_result(e)
        self.server = await asyncio.start_server(on_conn, "127.0.0.1", 0)
        self.port = self.server.sockets[0].getsockname()[1]
        return self

    async def __aexit__(self, *a):
        self.server.close()
        for w in self.accepted + [w for _, w in self.raws]:          # Server.close_clients() needs Python 3.13
            w.close()
        await self.server.wait_closed()

    async def connect(self, **kw):
        r, w = await asyncio.open_connection("127.0.0.1", self.port)
        self.raws.append((r, w))
        return r, w


class SessionTests(unittest.TestCase):
    def test_handshake_and_messages(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=0x1234)
                s = await p.server_session
                self.assertEqual((c.peer_node_id, s.peer_node_id), (0xAAAA, 0xBBBB))
                self.assertEqual((c.xid, s.xid), (0x1234, 0x1234))
                self.assertEqual(c.profile, wire.PROFILE_MESSAGE)
                await c.send_message(M.encode_publish(7, 0x0100, b"hi"))
                got = M.decode(await s.recv_message())
                self.assertEqual(got, {"cmd": "PUBLISH", "message_id": 7, "topic": 0x100, "payload": b"hi"})
                await s.send_message(b"\x00")
                self.assertEqual(await c.recv_message(), b"\x00")
                await c.send_message(b"")          # 空訊息合法
                self.assertEqual(await s.recv_message(), b"")
                await c.close()
        run(go())

    def test_fragmentation_respects_peer_max_rx(self):
        async def go():
            async with Pair(max_rx=10) as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5, max_rx=64)
                s = await p.server_session
                self.assertEqual(c.peer_max_rx, 10)
                big = bytes(range(256)) * 3
                # 偷看線上實際送出的 frame：每個 payload ≤ 10，最後一個是 DATA_END_MESSAGE
                sent = []
                orig = c.writer.write
                c.writer.write = lambda b: (sent.append(bytes(b)), orig(b))[1]
                await c.send_message(big)
                self.assertEqual(await s.recv_message(), big)
                frames = [wire.frame_decode(b[3:]) for b in sent]
                self.assertTrue(all(len(f["payload"]) <= 10 for f in frames))
                self.assertEqual([f["opcode"] for f in frames[:-1]], [wire.OP_DATA] * (len(frames) - 1))
                self.assertEqual(frames[-1]["opcode"], wire.OP_DATA_END_MESSAGE)
                self.assertEqual([f["seq"] for f in frames], list(range(1, 1 + len(frames))))
                # 另一個方向：伺服端要遵守 client 的 64
                await s.send_message(big)
                self.assertEqual(await c.recv_message(), big)
        run(go())

    def test_http_profile_message_ends_the_stream_with_its_last_frame(self):
        """HTTP profile (PROTOCOL.md 9): DATA_END_STREAM is the only end marker, so the last frame is DATA_END_MESSAGE_STREAM and close() adds nothing."""
        async def go():
            async with Pair(profiles=(wire.PROFILE_MESSAGE, wire.PROFILE_HTTP)) as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5, profile=wire.PROFILE_HTTP, max_rx=14)
                s = await p.server_session
                self.assertEqual((c.profile, s.profile), (wire.PROFILE_HTTP, wire.PROFILE_HTTP))
                sent = []
                orig = s.writer.write
                s.writer.write = lambda b: (sent.append(bytes(b)), orig(b))[1]
                body = bytes(range(40))
                await c.send_message(b"request", end_stream=True)
                self.assertEqual(await s.recv_message(), b"request")
                await s.send_message(body, end_stream=True)
                await s.close()
                self.assertEqual(await c.recv_message(), body)
                frames = [wire.frame_decode(b[3:]) for b in sent]
                self.assertEqual([f["opcode"] for f in frames], [wire.OP_DATA, wire.OP_DATA, wire.OP_DATA_END_MESSAGE_STREAM])
                with self.assertRaises(session.LinkClosed):       # the peer's direction is over
                    await c.recv_message()
                await c.close()
        run(go())

    def test_realtime_is_downgraded(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5, delivery=wire.DELIVERY_REALTIME)
                s = await p.server_session
                self.assertEqual((c.delivery, s.delivery), (wire.DELIVERY_RELIABLE, wire.DELIVERY_RELIABLE))
        run(go())

    def test_unsupported_profile_gets_reset(self):
        async def go():
            for profile in (wire.PROFILE_HTTP, wire.PROFILE_STREAM):
                async with Pair() as p:
                    r, w = await p.connect()
                    with self.assertRaises(session.LinkReset) as cm:
                        await session.initiate(r, w, 0xBBBB, xid=5, profile=profile)
                    self.assertEqual(cm.exception.reason, wire.RESET_UNSUPPORTED_PROFILE)
                    self.assertIsInstance(await p.server_error, session.LinkReset)
        run(go())

    def test_garbage_hello_gets_protocol_error(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                frame = wire.frame_encode(0, wire.OP_HELLO, b"\x01\x03\x00")   # 太短
                w.write(struct.pack(">BH", 0, len(frame)) + frame)
                await w.drain()
                head = await r.readexactly(3)
                f = wire.frame_decode(await r.readexactly(struct.unpack(">BH", head)[1]))
                self.assertEqual((f["opcode"], f["payload"]), (wire.OP_RESET, bytes([wire.RESET_PROTOCOL_ERROR])))
        run(go())

    def _after_handshake(self, mutate):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                mutate(c)
                await c.send_message(b"x")
                with self.assertRaises(session.LinkReset) as cm:
                    await s.recv_message()
                self.assertTrue(cm.exception.local)
                # client 這邊也會收到 RESET
                with self.assertRaises(session.LinkReset) as cm2:
                    await c.recv_message()
                self.assertFalse(cm2.exception.local)
                return cm.exception.reason, cm2.exception.reason
        return run(go())

    def test_seq_gap_resets(self):
        def skip(c):
            c.tx_seq = 5
        self.assertEqual(self._after_handshake(skip), (wire.RESET_PROTOCOL_ERROR, wire.RESET_PROTOCOL_ERROR))

    def test_repeated_seq_resets(self):
        def back(c):
            c.tx_seq = 0
        self.assertEqual(self._after_handshake(back)[0], wire.RESET_PROTOCOL_ERROR)

    def test_data_frame_on_control_channel_resets(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                frame = wire.frame_encode(1, wire.OP_DATA_END_MESSAGE, b"x")
                w.write(struct.pack(">BH", session.CH_CONTROL, len(frame)) + frame)
                await w.drain()
                with self.assertRaises(session.LinkReset) as cm:
                    await s.recv_message()
                self.assertEqual(cm.exception.reason, wire.RESET_PROTOCOL_ERROR)
        run(go())

    def test_oversize_frame_and_message_limits(self):
        async def go():
            async with Pair(max_rx=16, max_message=100) as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5, max_rx=16)
                s = await p.server_session
                c.peer_max_rx = 16
                await c.send_message(bytes(200))   # 切成 16 byte 的 frame，累積超過 100
                with self.assertRaises(session.LinkReset) as cm:
                    await s.recv_message()
                self.assertEqual(cm.exception.reason, wire.RESET_LIMIT_EXCEEDED)
            async with Pair(max_rx=16) as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                c.peer_max_rx = 1000               # 無視對方宣告的上限
                await c.send_message(bytes(100))
                with self.assertRaises(session.LinkReset) as cm:
                    await s.recv_message()
                self.assertEqual(cm.exception.reason, wire.RESET_LIMIT_EXCEEDED)
        run(go())

    def test_a_message_over_the_limit_is_refused_before_a_byte_leaves_and_the_session_goes_on(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                for one, other in ((c, s), (s, c)):
                    seq = one.tx_seq
                    with self.assertRaises(session.MessageTooLarge) as cm:
                        await one.send_message(bytes(session.DEFAULT_MAX_MESSAGE + 1))
                    self.assertEqual((cm.exception.size, cm.exception.limit), (session.DEFAULT_MAX_MESSAGE + 1, session.DEFAULT_MAX_MESSAGE))
                    self.assertEqual(one.tx_seq, seq)
                    await one.send_message(b"next")
                    self.assertEqual(await other.recv_message(), b"next")
        run(go())

    def test_the_http_profile_has_no_message_limit_for_the_sender(self):
        """A body of the HTTP profile is a stream to the one who reads it: how much a device takes is its own business."""
        async def go():
            async with Pair(profiles=(wire.PROFILE_HTTP,)) as p:
                r, w = await p.connect()
                await session.initiate(r, w, 0xBBBB, xid=5, profile=wire.PROFILE_HTTP)
                self.assertIsNone((await p.server_session).max_send)
        run(go())

    def test_clean_close_and_abrupt_close(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                await c.close()
                with self.assertRaises(session.LinkClosed):
                    await s.recv_message()
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                w.close()
                with self.assertRaises(session.LinkClosed):
                    await s.recv_message()
        run(go())

    def test_end_stream_in_the_middle_of_a_message_is_a_protocol_error(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                await c._send_frame(wire.OP_DATA, b"half")          # 一則訊息還沒結束
                await c._send_frame(wire.OP_DATA_END_STREAM, b"")
                with self.assertRaises(session.LinkReset) as cm:
                    await s.recv_message()
                self.assertEqual(cm.exception.reason, wire.RESET_PROTOCOL_ERROR)
                with self.assertRaises(session.LinkReset) as cm2:     # 對方收到的是 RESET，不是安靜地被關掉
                    await c.recv_message()
                self.assertEqual(cm2.exception.reason, wire.RESET_PROTOCOL_ERROR)
        run(go())

    def test_end_stream_with_payload_but_no_end_message_is_also_partial(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                await c._send_frame(wire.OP_DATA_END_STREAM, b"x")
                with self.assertRaises(session.LinkReset):
                    await s.recv_message()
        run(go())

    def test_end_stream_after_complete_messages_is_still_a_clean_close(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                await c.send_message(b"whole")
                await c._send_frame(wire.OP_DATA_END_STREAM, b"")
                self.assertEqual(await s.recv_message(), b"whole")
                with self.assertRaises(session.LinkClosed):
                    await s.recv_message()
        run(go())

    def test_close_after_peer_ended_sends_our_own_end_stream(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                await c._send_frame(wire.OP_DATA_END_STREAM, b"")      # 對方先結束它的方向
                with self.assertRaises(session.LinkClosed):
                    await s.recv_message()
                await s.close()                                        # 我們再結束自己這個方向
                with self.assertRaises(session.LinkClosed):
                    await asyncio.wait_for(c.recv_message(), 3)
                self.assertTrue(c._eof)                                # 是收到 END_STREAM，不是連線突然斷掉
        run(go())

    def test_realtime_channel_not_supported(self):
        async def go():
            async with Pair() as p:
                r, w = await p.connect()
                c = await session.initiate(r, w, 0xBBBB, xid=5)
                s = await p.server_session
                frame = wire.frame_encode(1, wire.OP_DATA_END_MESSAGE, b"x")
                w.write(struct.pack(">BH", session.CH_REALTIME, len(frame)) + frame)
                await w.drain()
                with self.assertRaises(session.LinkReset):
                    await s.recv_message()
        run(go())


class MessageCodecTests(unittest.TestCase):
    # PROTOCOL.md §11.1 沒有給 golden vector，這裡的位元組是照欄位表手算的（見回報）。
    def test_vectors(self):
        sub = M.encode_subscribe(0x0102, 0x1112131415161718, 0x0100, 60, M.QUEUE_LATEST)
        self.assertEqual(sub.hex(), "01" "0102" "1112131415161718" "0100" "003c" "01")
        self.assertEqual(M.encode_unsubscribe(0x0102, 0x1112131415161718, 0x0100).hex(),
                         "02" "0102" "1112131415161718" "0100")
        self.assertEqual(M.encode_publish(0xABCD, 0x0001, b"\xf6").hex(), "03" "abcd" "0001" "f6")
        self.assertEqual(M.encode_deliver(0xABCD, 0x1112131415161718, 0x0001, b"\xf6").hex(),
                         "04" "abcd" "1112131415161718" "0001" "f6")
        self.assertEqual(M.encode_ack(0x0102, M.ACK_NO_CAPACITY).hex(), "05" "0102" "02")

    def test_round_trip(self):
        for raw in (M.encode_subscribe(1, 2, 3, 4, 2), M.encode_unsubscribe(1, 2, 3), M.encode_publish(1, 2, b""),
                    M.encode_deliver(1, 2, 3, b"abc"), M.encode_ack(9, 4)):
            self.assertIn(M.decode(raw)["cmd"], ("SUBSCRIBE", "UNSUBSCRIBE", "PUBLISH", "DELIVER", "ACK"))
        d = M.decode(M.encode_deliver(5, 0x77, 0x0100, b"abc"))
        self.assertEqual(d, {"cmd": "DELIVER", "message_id": 5, "source_node_id": 0x77, "topic": 0x100,
                             "payload": b"abc"})

    def test_rejects(self):
        good = M.encode_subscribe(1, 2, 3, 4, 1)
        for bad in (b"", b"\x09", good[:-1], good + b"\0", good[:-1] + b"\x07", b"\x02\x00", b"\x03\x00\x01",
                    b"\x04" + bytes(10), b"\x05\x00\x01", b"\x05\x00\x01\x09"):
            with self.assertRaises(M.MessageError, msg=bad.hex()):
                M.decode(bad)


if __name__ == "__main__":
    unittest.main()
