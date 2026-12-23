"""Message profile 的 broker 指令編解碼（PROTOCOL.md §11.1）。

每個指令是一個以 DATA_END_MESSAGE 結束的邏輯訊息。多位元組欄位 big-endian。
"""
import struct

CMD_SUBSCRIBE, CMD_UNSUBSCRIBE, CMD_PUBLISH, CMD_DELIVER, CMD_ACK = 0x01, 0x02, 0x03, 0x04, 0x05

QUEUE_ONLINE_ONLY, QUEUE_LATEST, QUEUE_FIFO_BOUNDED = 0x00, 0x01, 0x02
QUEUE_NAMES = {0: "ONLINE_ONLY", 1: "LATEST", 2: "FIFO_BOUNDED"}

ACK_ACCEPTED, ACK_REJECTED, ACK_NO_CAPACITY, ACK_UNKNOWN_SOURCE, ACK_NOT_AUTHORIZED = 0, 1, 2, 3, 4
ACK_NAMES = {0: "ACCEPTED", 1: "REJECTED", 2: "NO_CAPACITY", 3: "UNKNOWN_SOURCE", 4: "NOT_AUTHORIZED"}

_SUB = struct.Struct(">BHQHHB")      # command request_id source topic lease policy  = 16
_UNSUB = struct.Struct(">BHQH")      # = 13
_PUB = struct.Struct(">BHH")         # = 5 + payload
_DELIVER = struct.Struct(">BHQH")    # = 13 + payload
_ACK = struct.Struct(">BHB")         # = 4
DELIVER_HEADER = _DELIVER.size       # what the Hub puts in front of a payload that it passes on (8 more than the PUBLISH it came in)


class MessageError(ValueError):
    pass


def encode_subscribe(request_id, source_node_id, topic, lease_seconds, queue_policy):
    if queue_policy not in QUEUE_NAMES:
        raise MessageError("未知的 queue_policy")
    return _SUB.pack(CMD_SUBSCRIBE, request_id, source_node_id, topic, lease_seconds, queue_policy)


def encode_unsubscribe(request_id, source_node_id, topic):
    return _UNSUB.pack(CMD_UNSUBSCRIBE, request_id, source_node_id, topic)


def encode_publish(message_id, topic, payload):
    return _PUB.pack(CMD_PUBLISH, message_id, topic) + bytes(payload)


def encode_deliver(message_id, source_node_id, topic, payload):
    return _DELIVER.pack(CMD_DELIVER, message_id, source_node_id, topic) + bytes(payload)


def encode_ack(request_id, status):
    if status not in ACK_NAMES:
        raise MessageError("未知的 ACK status")
    return _ACK.pack(CMD_ACK, request_id, status)


def decode(data):
    """回傳 dict，必有 'cmd'（指令名稱）。長度不對、未知指令、未知列舉值都丟 MessageError。"""
    if not data:
        raise MessageError("空訊息")
    cmd = data[0]
    if cmd == CMD_SUBSCRIBE:
        if len(data) != _SUB.size:
            raise MessageError("SUBSCRIBE 長度錯誤")
        _, rid, src, topic, lease, policy = _SUB.unpack(data)
        if policy not in QUEUE_NAMES:
            raise MessageError("未知的 queue_policy")
        return {"cmd": "SUBSCRIBE", "request_id": rid, "source_node_id": src, "topic": topic,
                "lease_seconds": lease, "queue_policy": policy}
    if cmd == CMD_UNSUBSCRIBE:
        if len(data) != _UNSUB.size:
            raise MessageError("UNSUBSCRIBE 長度錯誤")
        _, rid, src, topic = _UNSUB.unpack(data)
        return {"cmd": "UNSUBSCRIBE", "request_id": rid, "source_node_id": src, "topic": topic}
    if cmd == CMD_PUBLISH:
        if len(data) < _PUB.size:
            raise MessageError("PUBLISH 太短")
        _, mid, topic = _PUB.unpack(data[:_PUB.size])
        return {"cmd": "PUBLISH", "message_id": mid, "topic": topic, "payload": bytes(data[_PUB.size:])}
    if cmd == CMD_DELIVER:
        if len(data) < _DELIVER.size:
            raise MessageError("DELIVER 太短")
        _, mid, src, topic = _DELIVER.unpack(data[:_DELIVER.size])
        return {"cmd": "DELIVER", "message_id": mid, "source_node_id": src, "topic": topic,
                "payload": bytes(data[_DELIVER.size:])}
    if cmd == CMD_ACK:
        if len(data) != _ACK.size:
            raise MessageError("ACK 長度錯誤")
        _, rid, status = _ACK.unpack(data)
        if status not in ACK_NAMES:
            raise MessageError("未知的 ACK status")
        return {"cmd": "ACK", "request_id": rid, "status": status}
    raise MessageError("未知的指令 0x%02x" % cmd)
