"""契約型別的解析與檢查。型別字串的寫法見 capabilities.toml 開頭。"""
import logging
import re

PRIMS = {"bool", "int", "float", "text", "bytes", "any"}


class TypeSyntaxError(ValueError):
    pass


def split_optional(t):
    t = t.strip()
    if t.endswith("?"):
        return t[:-1].strip(), True
    return t, False


def parse(t):
    """回傳 ('prim', name) | ('list', inner) | ('map', inner) | ('ref', name)。"""
    t, _ = split_optional(t)
    m = re.fullmatch(r"(list|map)<(.+)>", t)
    if m:
        inner, opt = split_optional(m.group(2))
        if opt:
            raise TypeSyntaxError("容器內不能用 ?：%s" % t)
        return (m.group(1), inner)
    if t in PRIMS:
        return ("prim", t)
    if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", t):
        return ("ref", t)
    raise TypeSyntaxError("看不懂的型別：%r" % t)


def refs(t):
    """型別字串用到的所有具名型別。"""
    kind, x = parse(t)
    if kind == "ref":
        return {x}
    if kind in ("list", "map"):
        return refs(x)
    return set()


log = logging.getLogger("edgeweave.contract")

# Unknown fields already reported: (peer, type, field). One log line per node and kind of field, however many messages carry it.
_SEEN = set()
_SEEN_MAX = 4096


def forget_unknown_fields():
    """Tests and long-running hosts: start reporting unknown fields again."""
    _SEEN.clear()


def _is_int(v):
    return isinstance(v, int) and not isinstance(v, bool)


def is_version(v):
    return isinstance(v, int) and not isinstance(v, bool) and v >= 0


class Checker:
    """用契約字典檢查值。檢查失敗丟 ValueError，訊息帶路徑。

    演進規則（docs/capability-contract.md「Evolution rule」）：已知欄位的型別、必填、列舉一律嚴格。不認得的欄位：
    只有 `peer_version`（對方宣告的 contract_version）比這份契約的版本新時才收下並忽略（不放進回傳值），
    每個 `peer`、每種欄位只記一次 log，不判失敗；版本相同或更舊、或對方沒宣告，照舊拒絕（那是寫錯了）。
    不帶 peer_version 就是全嚴格（app test、CI 與所有不是對方送來的檢查都用這個）。

    lenient=True 只給 app 的輸入用：Lua 沒有 text／bytes、整數／浮點、list／map（空 table）的區分，
    所以放寬成：text 可以收 bytes（要是合法 UTF-8）、int 可以收整數值的 float、
    空的 map 可以當 list、空的 list 可以當 map。其他規則不變。
    """

    def __init__(self, contract, lenient=False, peer=None, peer_version=None):
        self.c = contract
        self.lenient = lenient
        self.peer = peer
        self.peer_version = peer_version if is_version(peer_version) else None
        self.tolerant = self.peer_version is not None and self.peer_version > int(contract.get("version", 0))

    def for_peer(self, peer, peer_version):
        """The same contract, checking what one peer sent: tolerant only when that peer declared a newer contract_version."""
        return Checker(self.c, self.lenient, peer, peer_version)

    def limits(self, kind, spec):
        """What of a declared spec is outside the limits of its kind ([capability."<kind>".limits] in capabilities.toml): [(field, code, params)], codes min, max, min_items, max_items.
        For a list the limits count its entries; `pixels` is width × height. A field that is missing or of another type is not looked at (check says that)."""
        out = []
        for field, (lo, hi) in self.c["capabilities"].get(kind, {}).get("limits", {}).items():
            v = spec.get(field)
            if field == "pixels":
                w, h = spec.get("width"), spec.get("height")
                v = w * h if _is_int(w) and _is_int(h) and w > 0 and h > 0 else None
            many = isinstance(v, list)
            n = len(v) if many else v
            if not many and not _is_int(n):
                continue
            if n < lo:
                out.append((field, "min_items" if many else "min", {"min": lo, "got": n}))
            elif n > hi:
                out.append((field, "max_items" if many else "max", {"max": hi, "got": n}))
        return out

    def _unknown(self, tname, field, path):
        key = (self.peer or "", tname or _shape(path), field)
        if key in _SEEN:
            return
        if len(_SEEN) >= _SEEN_MAX:
            _SEEN.clear()
        _SEEN.add(key)
        log.info("peer %s (contract_version %s, ours %s) sent a field this contract does not define: %s.%s; ignored",
                 self.peer or "?", self.peer_version, self.c.get("version", 0), key[1], field)

    def check(self, typ, value, path="$"):
        """檢查並回傳正規化後的值（int 給 float 欄位會轉成 float）。"""
        typ, _ = split_optional(typ)
        kind, x = parse(typ)
        if kind == "prim":
            return self._prim(x, value, path)
        if kind == "list":
            if self.lenient and value == {}:
                value = []
            if not isinstance(value, list):
                raise ValueError("%s：應為 list" % path)
            return [self.check(x, v, "%s[%d]" % (path, i)) for i, v in enumerate(value)]
        if kind == "map":
            if self.lenient and value == []:
                value = {}
            if not isinstance(value, dict):
                raise ValueError("%s：應為 map" % path)
            out = {}
            for k, v in value.items():
                if not isinstance(k, str):
                    raise ValueError("%s：map 的 key 應為 text" % path)
                out[k] = self.check(x, v, "%s.%s" % (path, k))
            return out
        return self._ref(x, value, path)

    def _prim(self, name, v, path):
        if name == "any":
            return v
        if name == "bool":
            if not isinstance(v, bool):
                raise ValueError("%s：應為 bool" % path)
        elif name == "int":
            if self.lenient and isinstance(v, float) and v.is_integer():
                return int(v)
            if isinstance(v, bool) or not isinstance(v, int):
                raise ValueError("%s：應為 int" % path)
        elif name == "float":
            if isinstance(v, bool) or not isinstance(v, (int, float)):
                raise ValueError("%s：應為 float" % path)
            return float(v)
        elif name == "text":
            if self.lenient and isinstance(v, (bytes, bytearray)):
                try:
                    return bytes(v).decode("utf-8")
                except UnicodeDecodeError:
                    raise ValueError("%s：text 不是合法的 UTF-8" % path) from None
            if not isinstance(v, str):
                raise ValueError("%s：應為 text" % path)
        elif name == "bytes":
            if not isinstance(v, (bytes, bytearray)):
                raise ValueError("%s：應為 bytes" % path)
            return bytes(v)
        return v

    def _ref(self, name, v, path):
        enums = self.c["enums"]
        if self.lenient and isinstance(v, (bytes, bytearray)) and (name == "Color" or name in enums):
            v = self._prim("text", v, path)
        if name == "Color":
            if not isinstance(v, str) or v not in self.c["colors"]:       # a list or a map is not a key: the lookup itself would raise TypeError, which nobody who catches ValueError catches
                raise ValueError("%s：未知的顏色 %r" % (path, v))
            return v
        if name in enums:
            if not isinstance(v, str) or v not in enums[name]:
                raise ValueError("%s：%r 不在列舉 %s 內（%s）" % (path, v, name, "/".join(enums[name])))
            return v
        if name in self.c["types"]:
            return self.fields(self.c["types"][name], v, path, name)
        raise ValueError("%s：契約裡沒有型別 %s" % (path, name))

    def fields(self, spec, value, path="$", tname=None):
        """spec：欄位名 → 型別字串（可帶 ?）。嚴格：多餘的欄位算錯（對方宣告了更新的契約版本時例外：收下並忽略，見類別說明）。"""
        if self.lenient and value == []:
            value = {}
        if not isinstance(value, dict):
            raise ValueError("%s：應為 map" % path)
        out = {}
        for k in value:
            if k not in spec:
                if self.tolerant:
                    self._unknown(tname, k, path)
                    continue
                raise ValueError("%s：多出未定義的欄位 %s" % (path, k))
        for k, t in spec.items():
            _, opt = split_optional(t)
            if k not in value or value[k] is None:
                if opt:
                    continue
                raise ValueError("%s：缺少欄位 %s" % (path, k))
            out[k] = self.check(t, value[k], "%s.%s" % (path, k))
        return out


def _shape(path):
    """A path without list indexes, to name a kind of field when the type has no name: `$.caps[3].spec` -> `$.caps[].spec`."""
    return re.sub(r"\[\d+\]", "[]", path)
