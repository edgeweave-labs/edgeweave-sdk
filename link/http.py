"""BorrowLink HTTP profile：request／response 的 head 編解碼（PROTOCOL.md §9）。

格式的唯一事實來源是 deps/borrowlink/docs/PROTOCOL.md；驗證的內容與順序刻意和 deps/borrowlink/profiles/http.c 一致，
tests/test_link_http.py 用 ctypes 載入 http.c 逐一比對（golden vectors 與隨機輸入）。

Request 的第一個邏輯訊息：method(1) url_len(2) headers_len(2) url headers body…；response：status(2) headers_len(2) headers body…。
body 長度不放進 head：DATA_END_STREAM 是唯一結束標記。整數 big-endian。
"""
import struct
from collections import namedtuple

REQUEST_FIXED_SIZE = 5
RESPONSE_FIXED_SIZE = 4
FIELD_MAX = 0xFFFF

METHODS = {0x01: "GET", 0x02: "POST", 0x03: "PUT", 0x04: "PATCH", 0x05: "DELETE", 0x06: "HEAD", 0x07: "OPTIONS"}
METHOD_CODES = {v: k for k, v in METHODS.items()}

Limits = namedtuple("Limits", "max_url max_headers max_body")


class HttpError(ValueError):
    """code 對應 http.c 的 bl_result 名稱（去掉 BL_ERROR_ 前綴）：MALFORMED、LIMIT_EXCEEDED、ARGUMENT。"""

    def __init__(self, code, msg=""):
        super().__init__("%s%s" % (code, (": " + msg) if msg else ""))
        self.code = code


def _utf8_valid(b):
    try:
        bytes(b).decode("utf-8", "strict")          # RFC 3629：不接受過長編碼、代理對、超過 U+10FFFF
        return True
    except UnicodeDecodeError:
        return False


def url_valid(b):
    """非空的 UTF-8，沒有 C0 控制字元（NUL、CR、LF…）與 DEL。"""
    b = bytes(b)
    if not b or any(c < 0x20 or c == 0x7F for c in b):
        return False
    return _utf8_valid(b)


_TOKEN = frozenset(b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~")


def headers_valid(b):
    """「Name: value」行以 CRLF 分隔，最後一行後面可以多一個 CRLF；Name 是 RFC 9110 token；CR、LF 只能是那個 CRLF；沒有 NUL；沒有空行。"""
    b = bytes(b)
    n = len(b)
    if n == 0:
        return True
    if not _utf8_valid(b):
        return False
    pos = 0
    while pos < n:
        i = pos
        name_end = 0
        while i < n and b[i] not in (0x0D, 0x0A):
            if b[i] == 0:
                return False
            if name_end == 0 and b[i] == 0x3A:
                name_end = i
            i += 1
        if name_end == 0 or name_end == pos:
            return False
        if any(c not in _TOKEN for c in b[pos:name_end]):
            return False
        if i == n:
            return True
        if b[i] != 0x0D or i + 1 >= n or b[i + 1] != 0x0A:
            return False
        pos = i + 2
    return True


def _fit(url_len, headers_len, lim):
    if url_len > lim.max_url or url_len > FIELD_MAX or headers_len > lim.max_headers or headers_len > FIELD_MAX:
        raise HttpError("LIMIT_EXCEEDED")


def _bytes(x):
    return x.encode("utf-8") if isinstance(x, str) else bytes(x)


def encode_request(method, url, headers, lim):
    """request head（5 + url + headers bytes）。method 是代碼（METHODS 的鍵）。"""
    url, headers = _bytes(url), _bytes(headers)
    if method not in METHODS:
        raise HttpError("MALFORMED")
    _fit(len(url), len(headers), lim)
    if not url_valid(url) or not headers_valid(headers):
        raise HttpError("MALFORMED")
    return struct.pack(">BHH", method, len(url), len(headers)) + url + headers


def request_head_size(data, lim):
    """前 5 bytes 宣告的 head 總長（先過 method 與上限檢查）。"""
    if len(data) < REQUEST_FIXED_SIZE or data[0] not in METHODS:
        raise HttpError("MALFORMED")
    url_len, headers_len = struct.unpack_from(">HH", data, 1)
    _fit(url_len, headers_len, Limits(lim.max_url, lim.max_headers, 0))
    return REQUEST_FIXED_SIZE + url_len + headers_len


def decode_request(data, lim):
    """回傳 {"method": 代碼, "url": bytes, "headers": bytes, "body": bytes}；head 後面的 bytes 都算 body（要不超過 lim.max_body）。"""
    data = bytes(data)
    head = request_head_size(data, lim)
    if len(data) < head:
        raise HttpError("MALFORMED")
    url_len, headers_len = struct.unpack_from(">HH", data, 1)
    url = data[REQUEST_FIXED_SIZE:REQUEST_FIXED_SIZE + url_len]
    headers = data[REQUEST_FIXED_SIZE + url_len:head]
    body = data[head:]
    if len(body) > lim.max_body:
        raise HttpError("LIMIT_EXCEEDED")
    if not url_valid(url) or not headers_valid(headers):
        raise HttpError("MALFORMED")
    return {"method": data[0], "url": url, "headers": headers, "body": body}


def encode_response(status, headers):
    """response head（4 + headers bytes）。4xx、5xx 是正常的回覆。"""
    headers = _bytes(headers)
    if not 100 <= status <= 599:
        raise HttpError("MALFORMED")
    if len(headers) > FIELD_MAX:
        raise HttpError("LIMIT_EXCEEDED")
    if not headers_valid(headers):
        raise HttpError("MALFORMED")
    return struct.pack(">HH", status, len(headers)) + headers


def response_head_size(data, lim):
    if len(data) < RESPONSE_FIXED_SIZE:
        raise HttpError("MALFORMED")
    status, headers_len = struct.unpack_from(">HH", data, 0)
    if not 100 <= status <= 599:
        raise HttpError("MALFORMED")
    if headers_len > lim.max_headers:
        raise HttpError("LIMIT_EXCEEDED")
    return RESPONSE_FIXED_SIZE + headers_len


def decode_response(data, lim):
    """回傳 {"status": int, "headers": bytes, "body": bytes}（lim.max_url 不用）。"""
    data = bytes(data)
    head = response_head_size(data, lim)
    if len(data) < head:
        raise HttpError("MALFORMED")
    status = struct.unpack_from(">H", data, 0)[0]
    headers = data[RESPONSE_FIXED_SIZE:head]
    body = data[head:]
    if len(body) > lim.max_body:
        raise HttpError("LIMIT_EXCEEDED")
    if not headers_valid(headers):
        raise HttpError("MALFORMED")
    return {"status": status, "headers": headers, "body": body}
