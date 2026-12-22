"""HTTP profile 的認證約定（EdgeWeave 的，不是 BorrowLink 的）：一個節點借網路時，怎麼向 Hub 證明「是我、這個 App、這個請求」。

BorrowLink 的 HTTP profile 只搬 request 與 response（PROTOCOL.md §9），不含認證：GATT 的身分來自 bond，TCP 什麼都沒有。
EdgeWeave 的 Hub 從區網監聽收到 HTTP profile 的 session 時，用標準的 HTTP proxy 認證（407）加 HMAC-SHA256 認證節點（docs/reference/borrow-http-auth.md）：
一個節點只要一把 key，和 Message profile 的認證（docs/reference/auth.md）同一把。定義只在這裡（Python），裝置端的 C（firmware/ew_system/borrow_net.c）
照同一份定義實作，tests/test_link_borrow_auth.py 用 ctypes 逐位元組比對。

流程：
  1. 節點送 request，第一行 header 是 `Proxy-Authorization: EdgeWeave node="…"`（沒有 nonce 與 proof）。
  2. Hub 回 407 與 `Proxy-Authenticate: EdgeWeave nonce="<32 hex>"`，什麼都不代送。
  3. 節點用新 session 重送，第一行 header 是 `Proxy-Authorization: EdgeWeave node, app, net, max, timeout, nonce, proof`。proof 涵蓋整個請求。
  4. Hub 驗過、代送，回應帶 `Proxy-Authentication-Info: nextnonce="<32 hex>"`：節點下一個請求可以直接用它，不必再繞一圈。
nonce 是 Hub 發的、一次有效、有期限；proof 綁了兩邊的 node_id、nonce、請求的 method／url／其他 header／body，所以誰也不能重放或改請求。
"""
import hashlib
import hmac
import re
import struct

LABEL = b"edgeweave-http-v1"
SCHEME = "EdgeWeave"
NONCE_LEN = 16
PROOF_LEN = 32
PROBE_URL = "http://edgeweave.invalid/"        # 只為了拿 nonce 的最小請求（任何沒有有效 proof 的請求都會得到 407，URL 不會被代送）
HEADER = "Proxy-Authorization"
CHALLENGE = "Proxy-Authenticate"
INFO = "Proxy-Authentication-Info"
TRUNCATED = "EdgeWeave-Truncated"              # Hub 回覆裡的標頭：內容超過 max，已截斷到 max（裝置端的 truncated）

NAME_RE = re.compile(r"\A[A-Za-z0-9][A-Za-z0-9._-]{0,31}\Z")      # 和 hub/devices.py 的裝置名稱同一個規則。\Z, not $: $ also matches before a line feed that ends the text
APP_RE = re.compile(r"\A[A-Za-z0-9][A-Za-z0-9._-]{0,63}\Z")
NET_MODES = ("auto", "ask", "deny")
_ORDER = ("node", "app", "net", "max", "timeout", "nonce")


class AuthError(ValueError):
    pass


def _check(name, value, rx):
    if not isinstance(value, str) or not rx.match(value):
        raise AuthError("%s 不合格式：%r" % (name, value))


def params_text(node, app, net, max_bytes, timeout_s, nonce):
    """被簽的那段文字（proof 之前的所有參數，原樣）。"""
    _check("node", node, NAME_RE)
    _check("app", app, APP_RE)
    if net not in NET_MODES:
        raise AuthError("net 不合格式：%r" % (net,))
    if not (isinstance(max_bytes, int) and 1 <= max_bytes <= 0xFFFFFF and isinstance(timeout_s, int) and 1 <= timeout_s <= 255):
        raise AuthError("max／timeout 不合格式")
    if len(bytes(nonce)) != NONCE_LEN:
        raise AuthError("nonce 長度不對")
    vals = {"node": node, "app": app, "net": net, "max": str(max_bytes), "timeout": str(timeout_s), "nonce": bytes(nonce).hex()}
    return ", ".join('%s="%s"' % (k, vals[k]) for k in _ORDER)


def proof(key, node_id, hub_id, params, method, url, rest_headers, body):
    """HMAC-SHA256(K, LABEL || id_n || id_h || len(params) || params || method || len(url) || url || SHA256(rest_headers) || SHA256(body))。
    node_id（節點）與 hub_id（Hub）是 HELLO／ACCEPT 裡的 node_id；rest_headers 是第一行（Proxy-Authorization）之後的 header 原始位元組（不含那個 CRLF）。"""
    params = params.encode("ascii") if isinstance(params, str) else bytes(params)
    url = url.encode("utf-8") if isinstance(url, str) else bytes(url)
    msg = (LABEL + struct.pack(">QQ", node_id, hub_id) + struct.pack(">H", len(params)) + params + struct.pack(">B", method)
           + struct.pack(">H", len(url)) + url + hashlib.sha256(bytes(rest_headers)).digest() + hashlib.sha256(bytes(body)).digest())
    return hmac.new(bytes(key), msg, hashlib.sha256).digest()


def header_line(params, proof_bytes=None):
    """`Proxy-Authorization: EdgeWeave <params>[, proof="<64 hex>"]`（沒有 proof＝只是來要 nonce）。"""
    line = "%s: %s %s" % (HEADER, SCHEME, params)
    if proof_bytes is not None:
        line += ', proof="%s"' % bytes(proof_bytes).hex()
    return line


def probe_line(node):
    _check("node", node, NAME_RE)
    return '%s: %s node="%s"' % (HEADER, SCHEME, node)


def split_headers(headers):
    """header 區塊 → (第一行, 其餘原始位元組)；沒有任何 header 時 (None, b"")。其餘不含第一個 CRLF。"""
    headers = bytes(headers)
    if not headers:
        return None, b""
    first, sep, rest = headers.partition(b"\r\n")
    return first, rest if sep else b""


def parse_line(first):
    """第一行 header → {"node", 以及（有帶就有）"app", "net", "max", "timeout", "nonce"(bytes), "params"(被簽的文字), "proof"(bytes)}。
    不是 Proxy-Authorization: EdgeWeave 就丟 AuthError。參數必須是 params_text 的標準形（順序、空白、小寫 hex）：不是就拒絕，沒有「解析得不同」的空間。"""
    try:
        text = bytes(first).decode("ascii")
    except UnicodeDecodeError:
        raise AuthError("不是 ASCII") from None
    prefix = "%s: %s " % (HEADER, SCHEME)
    if not text.startswith(prefix):
        raise AuthError("不是 %s: %s" % (HEADER, SCHEME))
    body = text[len(prefix):]
    proof_hex = None
    m = re.search(r', proof="([0-9a-f]{64})"\Z', body)
    if m:
        proof_hex = m.group(1)
        body = body[:m.start()]
    found = re.findall(r'([a-z]+)="([^"]*)"', body)
    keys = [k for k, _ in found]
    vals = dict(found)
    if keys == ["node"]:
        _check("node", vals["node"], NAME_RE)
        if proof_hex is not None:
            raise AuthError("只有 node 的行不該帶 proof")
        if text != probe_line(vals["node"]):
            raise AuthError("參數不是標準形")
        return {"node": vals["node"]}
    if keys != list(_ORDER) or proof_hex is None:
        raise AuthError("參數不全或順序不對")
    try:
        nonce = bytes.fromhex(vals["nonce"])
        mx, to = int(vals["max"]), int(vals["timeout"])
        canon = params_text(vals["node"], vals["app"], vals["net"], mx, to, nonce)
    except (ValueError, AuthError):
        raise AuthError("參數不合格式") from None
    if canon != body:
        raise AuthError("參數不是標準形")
    return {"node": vals["node"], "app": vals["app"], "net": vals["net"], "max": mx, "timeout": to, "nonce": nonce,
            "params": body, "proof": bytes.fromhex(proof_hex)}


def challenge_line(nonce):
    return '%s: %s nonce="%s"' % (CHALLENGE, SCHEME, bytes(nonce).hex())


def next_nonce_line(nonce):
    return '%s: nextnonce="%s"' % (INFO, bytes(nonce).hex())


def find_nonce(headers, name, key):
    """回覆的 header 文字裡 `name: …key="<32 hex>"` 的 nonce（bytes）；沒有就 None。"""
    text = bytes(headers).decode("ascii", "replace") if not isinstance(headers, str) else headers
    for line in re.split(r"\r?\n", text):
        n, sep, v = line.partition(":")
        if sep and n.strip().lower() == name.lower():
            m = re.search(r'%s="([0-9a-f]{%d})"' % (key, NONCE_LEN * 2), v)
            if m:
                return bytes.fromhex(m.group(1))
    return None
