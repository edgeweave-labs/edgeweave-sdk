"""最小 CBOR（RFC 8949）子集。

編碼：整數（含 64 位元無號）、bytes、text、array、map、bool、null、float64。
解碼：上面這些，另外讀得懂 float16／float32（RFC 附錄 A 的例子有）。
不支援：tag、不定長度、undefined、其他 simple value；遇到就丟 CborError。
解碼是嚴格的：多餘位元組、截斷、巢狀太深都算錯。
"""
import struct

MAX_DEPTH = 32


class CborError(ValueError):
    pass


def _head(major, n):
    if n < 24:
        return bytes([(major << 5) | n])
    if n < 0x100:
        return bytes([(major << 5) | 24, n])
    if n < 0x10000:
        return bytes([(major << 5) | 25]) + struct.pack(">H", n)
    if n < 0x100000000:
        return bytes([(major << 5) | 26]) + struct.pack(">I", n)
    if n < 0x10000000000000000:
        return bytes([(major << 5) | 27]) + struct.pack(">Q", n)
    raise CborError("整數超出 64 位元")


def _enc(v, out, depth):
    if depth > MAX_DEPTH:
        raise CborError("巢狀太深")
    if v is None:
        out.append(b"\xf6")
    elif v is True:
        out.append(b"\xf5")
    elif v is False:
        out.append(b"\xf4")
    elif isinstance(v, int):
        if v >= 0:
            out.append(_head(0, v))
        else:
            out.append(_head(1, -1 - v))
    elif isinstance(v, float):
        out.append(b"\xfb" + struct.pack(">d", v))
    elif isinstance(v, (bytes, bytearray, memoryview)):
        b = bytes(v)
        out.append(_head(2, len(b)))
        out.append(b)
    elif isinstance(v, str):
        b = v.encode("utf-8")
        out.append(_head(3, len(b)))
        out.append(b)
    elif isinstance(v, (list, tuple)):
        out.append(_head(4, len(v)))
        for x in v:
            _enc(x, out, depth + 1)
    elif isinstance(v, dict):
        out.append(_head(5, len(v)))
        for k, x in v.items():
            if not isinstance(k, (str, int)) or isinstance(k, bool):
                raise CborError("map 的 key 只能是 text 或整數")
            _enc(k, out, depth + 1)
            _enc(x, out, depth + 1)
    else:
        raise CborError("不能編碼的型別：%s" % type(v).__name__)


def dumps(v):
    out = []
    _enc(v, out, 0)
    return b"".join(out)


class _Reader:
    def __init__(self, data):
        self.d = bytes(data)
        self.i = 0

    def take(self, n):
        if self.i + n > len(self.d):
            raise CborError("資料被截斷")
        b = self.d[self.i:self.i + n]
        self.i += n
        return b

    def arg(self, info):
        if info < 24:
            return info
        if info == 24:
            return self.take(1)[0]
        if info == 25:
            return struct.unpack(">H", self.take(2))[0]
        if info == 26:
            return struct.unpack(">I", self.take(4))[0]
        if info == 27:
            return struct.unpack(">Q", self.take(8))[0]
        raise CborError("不支援的長度編碼（不定長度或保留值）")

    def item(self, depth):
        if depth > MAX_DEPTH:
            raise CborError("巢狀太深")
        ib = self.take(1)[0]
        major, info = ib >> 5, ib & 0x1F
        if major == 0:
            return self.arg(info)
        if major == 1:
            return -1 - self.arg(info)
        if major == 2:
            return self.take(self.arg(info))
        if major == 3:
            raw = self.take(self.arg(info))
            try:
                return raw.decode("utf-8")
            except UnicodeDecodeError as e:
                raise CborError("text 不是合法 UTF-8") from e
        if major == 4:
            n = self.arg(info)
            if n > len(self.d) - self.i:
                raise CborError("array 長度超過剩餘資料")
            return [self.item(depth + 1) for _ in range(n)]
        if major == 5:
            n = self.arg(info)
            if n > len(self.d) - self.i:
                raise CborError("map 長度超過剩餘資料")
            m = {}
            for _ in range(n):
                k = self.item(depth + 1)
                if not isinstance(k, (str, int)) or isinstance(k, bool):
                    raise CborError("map 的 key 只能是 text 或整數")
                if k in m:
                    raise CborError("map 有重複的 key")
                m[k] = self.item(depth + 1)
            return m
        if major == 6:
            raise CborError("不支援 tag")
        # major 7
        if info == 20:
            return False
        if info == 21:
            return True
        if info == 22:
            return None
        if info == 25:
            return _half(self.take(2))
        if info == 26:
            return struct.unpack(">f", self.take(4))[0]
        if info == 27:
            return struct.unpack(">d", self.take(8))[0]
        raise CborError("不支援的 simple value 或 break")


def _half(b):
    return struct.unpack(">e", b)[0]


def loads(data):
    r = _Reader(data)
    v = r.item(0)
    if r.i != len(r.d):
        raise CborError("後面還有多餘的位元組")
    return v
