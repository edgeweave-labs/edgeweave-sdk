"""libweave_scene.so 的 Python 包裝（ctypes）。

Python 這一側只做資料轉換：把 dict 形式的場景與規格填進 C 的結構，C 回報結果。
驗證與渲染的規則全在 C（裝置和模擬器是同一份）。
"""
import ctypes
import os
from pathlib import Path

import contract

ROOT = Path(__file__).resolve().parent.parent
LIB_PATH = Path(os.environ.get("EDGEWEAVE_BUILD") or ROOT / "build") / "libweave_scene.so"

INT32_MAX, INT32_MIN = 2 ** 31 - 1, -2 ** 31

HAS = {"x": 0x01, "y": 0x02, "w": 0x04, "h": 0x08, "stroke": 0x10}
HAS_RADIUS = 0x20
HAS_BPP = 0x40
KIND_UNKNOWN = 255

OUTLINE_OUTSIDE, OUTLINE_SCREEN, OUTLINE_SCREEN_EDGE, OUTLINE_GHOST, OUTLINE_OK, OUTLINE_BAD = range(6)

ZH = {
    "ok": "通過",
    "bad_spec": "螢幕規格本身不合理",
    "too_many_elements": "元素數超過上限",
    "bad_background": "背景色不在調色盤內",
    "unknown_kind": "未知的元素種類",
    "missing_field": "缺少這種元素必要的欄位",
    "unknown_color": "顏色不在調色盤內",
    "unknown_tier": "字級不在這個螢幕的字級清單內",
    "bad_utf8": "文字不是合法的 UTF-8",
    "glyph_missing": "字符不在該字級的度量表內（缺字）",
    "non_positive_size": "寬或高不是正數（或文字是空的）",
    "out_of_bounds": "超出螢幕邊界",
    "too_few_points": "折線的點數不足或座標個數是奇數",
    "too_many_points": "折線的點太多",
    "bad_stroke": "線寬不合法",
    "mask_too_large": "遮罩超過 max_mask_bytes",
    "mask_size_mismatch": "遮罩 bits 的長度和 w×h 對不上",
    "fb_too_small": "framebuffer 太小",
    "bad_radius": "圓角半徑不合法（要 0–8，而且不能大於短邊的一半）",
    "image_unsupported": "這塊螢幕不收圖片（spec 沒有 max_image_bytes）",
    "bad_bpp": "圖片的 bpp 要是 1、2 或 4",
    "image_too_large": "圖片超過 max_image_bytes",
    "image_size_mismatch": "圖片 bits 的長度和 w、h、bpp 對不上",
    "bad_pixel_index": "圖片有像素的索引超出調色盤",
}


class Element(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_uint8), ("has", ctypes.c_uint8), ("filled", ctypes.c_uint8),
                ("x", ctypes.c_int32), ("y", ctypes.c_int32), ("w", ctypes.c_int32), ("h", ctypes.c_int32),
                ("stroke", ctypes.c_int32), ("radius", ctypes.c_int32), ("bpp", ctypes.c_int32),
                ("color", ctypes.c_char_p), ("text", ctypes.c_char_p), ("text_len", ctypes.c_uint32),
                ("tier", ctypes.c_char_p), ("points", ctypes.POINTER(ctypes.c_int32)),
                ("point_ints", ctypes.c_uint32), ("bits", ctypes.POINTER(ctypes.c_uint8)),
                ("bits_len", ctypes.c_uint32)]


class SceneStruct(ctypes.Structure):
    _fields_ = [("background", ctypes.c_char_p), ("elements", ctypes.POINTER(Element)), ("count", ctypes.c_uint32)]


class SpecStruct(ctypes.Structure):
    _fields_ = [("width", ctypes.c_int32), ("height", ctypes.c_int32),
                ("palette", ctypes.POINTER(ctypes.c_char_p)), ("palette_count", ctypes.c_uint32),
                ("tiers", ctypes.POINTER(ctypes.c_char_p)), ("tier_count", ctypes.c_uint32),
                ("max_elements", ctypes.c_uint32), ("max_mask_bytes", ctypes.c_uint32),
                ("max_image_bytes", ctypes.c_uint32)]


class BoxStruct(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int32), ("y", ctypes.c_int32), ("w", ctypes.c_int32), ("h", ctypes.c_int32),
                ("code", ctypes.c_int32), ("has_box", ctypes.c_uint8)]


class StatusStruct(ctypes.Structure):
    _fields_ = [("code", ctypes.c_int32), ("element", ctypes.c_int32)]


class Result:
    def __init__(self, code, element):
        self.code = code            # 名稱，例如 "glyph_missing"
        self.element = element      # -1＝整份場景層級
        self.ok = code == "ok"

    @property
    def message(self):
        if self.ok:
            return ""
        where = "元素 #%d" % self.element if self.element >= 0 else "整份場景"
        return "%s：%s（%s）" % (where, self.code, ZH.get(self.code, "?"))

    def __repr__(self):
        return "Result(%s, element=%d)" % (self.code, self.element)


def _sat(v):
    if isinstance(v, bool) or not isinstance(v, int):
        return 0
    return max(INT32_MIN, min(INT32_MAX, v))


class SceneLib:
    def __init__(self, path=LIB_PATH):
        self.lib = ctypes.CDLL(str(path))
        L = self.lib
        L.weave_validate.argtypes = [ctypes.POINTER(SpecStruct), ctypes.POINTER(SceneStruct)]
        L.weave_validate.restype = StatusStruct
        L.weave_render.argtypes = [ctypes.POINTER(SpecStruct), ctypes.POINTER(SceneStruct),
                                   ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]
        L.weave_render.restype = StatusStruct
        L.weave_render_rows.argtypes = [ctypes.POINTER(SpecStruct), ctypes.POINTER(SceneStruct), ctypes.c_int32, ctypes.c_int32,
                                        ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]
        L.weave_render_rows.restype = StatusStruct
        L.weave_element_boxes.argtypes = [ctypes.POINTER(SpecStruct), ctypes.POINTER(SceneStruct),
                                          ctypes.POINTER(BoxStruct), ctypes.c_uint32]
        L.weave_element_boxes.restype = ctypes.c_uint32
        L.weave_render_outline.argtypes = [ctypes.POINTER(SpecStruct), ctypes.POINTER(SceneStruct), ctypes.c_int32,
                                           ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]
        L.weave_render_outline.restype = StatusStruct
        L.weave_code_name.argtypes = [ctypes.c_int32]
        L.weave_code_name.restype = ctypes.c_char_p
        L.weave_tier_metrics.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int32), ctypes.POINTER(ctypes.c_int32)]
        L.weave_tier_metrics.restype = ctypes.c_int
        L.weave_glyph_supported.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
        L.weave_glyph_supported.restype = ctypes.c_int
        c = contract.load()
        self.kinds = list(c["enums"]["ElementKind"])

    # -------------------------------------------------------- 資料轉換

    def _spec(self, spec, keep):
        pal = [p.encode() for p in spec["palette"]]
        tiers = [t.encode() for t in spec["font_tiers"]]
        keep += pal + tiers
        pal_a = (ctypes.c_char_p * max(len(pal), 1))(*pal)
        tier_a = (ctypes.c_char_p * max(len(tiers), 1))(*tiers)
        keep += [pal_a, tier_a]
        return SpecStruct(_sat(spec["width"]), _sat(spec["height"]), ctypes.cast(pal_a, ctypes.POINTER(ctypes.c_char_p)),
                          len(pal), ctypes.cast(tier_a, ctypes.POINTER(ctypes.c_char_p)), len(tiers),
                          min(spec["max_elements"], 2 ** 32 - 1), min(spec["max_mask_bytes"], 2 ** 32 - 1),
                          min(spec.get("max_image_bytes") or 0, 2 ** 32 - 1))

    def _scene(self, scene, keep):
        els = scene.get("elements", [])
        arr = (Element * max(len(els), 1))()
        keep.append(arr)
        for i, e in enumerate(els):
            ce = arr[i]
            kind = e.get("kind")
            ce.kind = self.kinds.index(kind) if kind in self.kinds else KIND_UNKNOWN
            has = 0
            for name, bit in HAS.items():
                if isinstance(e.get(name), int) and not isinstance(e.get(name), bool):
                    has |= bit
                    setattr(ce, name, _sat(e[name]))
            if e.get("radius") is not None:       # 寫了就算數：型別不對（字串、浮點、布林）當成不合法的半徑，不當成沒寫
                r = e["radius"]
                has |= HAS_RADIUS
                ce.radius = _sat(r) if isinstance(r, int) and not isinstance(r, bool) else -1
            if e.get("bpp") is not None:          # 同 radius：寫了就算數，型別不對當成不合法的 bpp
                b = e["bpp"]
                has |= HAS_BPP
                ce.bpp = _sat(b) if isinstance(b, int) and not isinstance(b, bool) else -1
            ce.has = has
            ce.filled = 1 if e.get("filled") is True else 0
            if isinstance(e.get("color"), str):
                raw = e["color"].encode("utf-8", "surrogatepass")
                keep.append(raw)
                ce.color = raw
            if isinstance(e.get("text"), str):
                raw = e["text"].encode("utf-8", "surrogatepass")
                keep.append(raw)
                ce.text = raw
                ce.text_len = len(raw)
            if isinstance(e.get("tier"), str):
                raw = e["tier"].encode("utf-8", "surrogatepass")
                keep.append(raw)
                ce.tier = raw
            pts = e.get("points")
            if isinstance(pts, list):
                pa = (ctypes.c_int32 * max(len(pts), 1))(*[_sat(p) for p in pts])
                keep.append(pa)
                ce.points = ctypes.cast(pa, ctypes.POINTER(ctypes.c_int32))
                ce.point_ints = len(pts)
            bits = e.get("bits")
            if isinstance(bits, (bytes, bytearray)):
                ba = (ctypes.c_uint8 * max(len(bits), 1)).from_buffer_copy(bytes(bits) + (b"\0" if not bits else b""))
                keep.append(ba)
                ce.bits = ctypes.cast(ba, ctypes.POINTER(ctypes.c_uint8))
                ce.bits_len = len(bits)
        bg = scene.get("background")
        bg = bg.encode("utf-8", "surrogatepass") if isinstance(bg, str) else None
        keep.append(bg)
        return SceneStruct(bg,
                           ctypes.cast(arr, ctypes.POINTER(Element)), len(els))

    def _result(self, st):
        return Result(self.lib.weave_code_name(st.code).decode(), st.element)

    # -------------------------------------------------------- API

    def validate(self, spec, scene):
        keep = []
        s, sc = self._spec(spec, keep), self._scene(scene, keep)
        return self._result(self.lib.weave_validate(ctypes.byref(s), ctypes.byref(sc)))

    def render(self, spec, scene):
        """回傳 (Result, framebuffer bytes 或 None)。驗證沒過就不畫。"""
        keep = []
        s, sc = self._spec(spec, keep), self._scene(scene, keep)
        n = max(0, spec["width"]) * max(0, spec["height"])
        fb = (ctypes.c_uint8 * max(n, 1))()
        r = self._result(self.lib.weave_render(ctypes.byref(s), ctypes.byref(sc), fb, n))
        return r, (bytes(fb[:n]) if r.ok else None)

    def render_rows(self, spec, scene, y, rows, room=None):
        """整張畫面的第 y 列起 rows 列（場景要先通過 validate）；參數不對回傳 None。"""
        keep = []
        s, sc = self._spec(spec, keep), self._scene(scene, keep)
        n = spec["width"] * max(rows, 1)
        fb = (ctypes.c_uint8 * n)()
        r = self._result(self.lib.weave_render_rows(ctypes.byref(s), ctypes.byref(sc), y, rows, fb, n if room is None else room))
        return bytes(fb) if r.ok else None

    def element_boxes(self, spec, scene):
        """每個元素的矩形與單獨驗證的結果（不經整份驗證的閘門，被拒絕的場景也能用）。
        回傳 list of {index, kind, x, y, w, h, code, ok, has_box}。"""
        keep = []
        s, sc = self._spec(spec, keep), self._scene(scene, keep)
        n = len(scene.get("elements", []))
        arr = (BoxStruct * max(n, 1))()
        self.lib.weave_element_boxes(ctypes.byref(s), ctypes.byref(sc), arr, n)
        out = []
        for i in range(n):
            b = arr[i]
            code = self.lib.weave_code_name(b.code).decode()
            kind = scene["elements"][i].get("kind")
            out.append({"index": i, "kind": kind if isinstance(kind, str) else None, "x": b.x, "y": b.y,
                        "w": b.w, "h": b.h, "code": code, "ok": code == "ok", "has_box": bool(b.has_box)})
        return out

    def render_outline(self, spec, scene, margin=0):
        """輪廓模式：回傳 (寬, 高, 像素)。像素值是 OUTLINE_*（不是 palette 索引）；寬高含留邊。"""
        keep = []
        s, sc = self._spec(spec, keep), self._scene(scene, keep)
        w, h = spec["width"] + 2 * margin, spec["height"] + 2 * margin
        fb = (ctypes.c_uint8 * max(w * h, 1))()
        r = self._result(self.lib.weave_render_outline(ctypes.byref(s), ctypes.byref(sc), margin, fb, w * h))
        if not r.ok:
            raise ValueError("輪廓畫不出來：" + r.message)
        return w, h, bytes(fb[:w * h])

    def tier_metrics(self, tier):
        w, h = ctypes.c_int32(), ctypes.c_int32()
        if not self.lib.weave_tier_metrics(tier.encode(), ctypes.byref(w), ctypes.byref(h)):
            return None
        return (w.value, h.value)

    def glyph_supported(self, tier, codepoint):
        return bool(self.lib.weave_glyph_supported(tier.encode(), codepoint))

    def all_metrics(self):
        return {t: {"w": self.tier_metrics(t)[0], "h": self.tier_metrics(t)[1]}
                for t in contract.load()["enums"]["Tier"]}


_lib = None


def lib():
    """行程內共用一個載入好的函式庫（會依需要呼叫 make 建置）。"""
    global _lib
    if _lib is None:
        import subprocess
        subprocess.run(["make", "-s", str(LIB_PATH)], cwd=ROOT, check=True)
        _lib = SceneLib()
    return _lib
