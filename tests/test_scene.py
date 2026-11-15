import ctypes
import random
import unittest

import contract
from scene.binding import SceneLib, lib

SPEC4 = {"width": 200, "height": 200, "palette": ["white", "black", "red", "yellow"],
         "font_tiers": ["small", "medium", "large"], "max_elements": 40, "max_mask_bytes": 5000,
         "refresh": "slow", "sleepy": False}


def scene(*els, bg="white"):
    return {"background": bg, "elements": list(els)}


def text(x, y, t, tier="small", color="black"):
    return {"kind": "text", "x": x, "y": y, "text": t, "tier": tier, "color": color}


def rect(x, y, w, h, color="black", filled=True):
    return {"kind": "rect", "x": x, "y": y, "w": w, "h": h, "color": color, "filled": filled}


def poly(points, stroke=2, color="black"):
    return {"kind": "polyline", "points": points, "stroke": stroke, "color": color}


def mask(x, y, w, h, bits, color="black"):
    return {"kind": "mask", "x": x, "y": y, "w": w, "h": h, "bits": bits, "color": color}


class SceneTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.L = lib()

    def check(self, sc, code, element=None, spec=SPEC4):
        r = self.L.validate(spec, sc)
        self.assertEqual(r.code, code, r.message)
        if element is not None:
            self.assertEqual(r.element, element)
        # render 對同一份場景也必須拒絕，而且不給 framebuffer
        rr, fb = self.L.render(spec, sc)
        self.assertEqual(rr.code, code)
        if code != "ok":
            self.assertIsNone(fb)
        return r

    # ---- SPEC 指定的五項 -------------------------------------------------

    def test_out_of_bounds_rejected(self):
        self.check(scene(rect(0, 0, 200, 200)), "ok")
        self.check(scene(rect(0, 0, 201, 200)), "out_of_bounds", 0)
        self.check(scene(rect(-1, 0, 10, 10)), "out_of_bounds", 0)
        self.check(scene(rect(0, 0, 10, 10), rect(195, 195, 6, 6)), "out_of_bounds", 1)

    def test_unknown_color_rejected(self):
        self.check(scene(rect(0, 0, 10, 10, color="green")), "unknown_color", 0)   # 契約有，但這個 palette 沒有
        self.check(scene(rect(0, 0, 10, 10, color="mauve")), "unknown_color", 0)
        self.check(scene(rect(0, 0, 10, 10), bg="blue"), "bad_background", -1)

    def test_missing_glyph_rejected(self):
        self.check(scene(text(0, 0, "ok")), "ok")
        self.check(scene(text(0, 0, "a–b")), "glyph_missing", 0)       # U+2013 en dash
        self.check(scene(text(0, 0, "室內")), "glyph_missing", 0)   # 中文不進裝置字型
        self.check(scene(text(0, 0, "a\nb")), "glyph_missing", 0)
        self.check(scene(text(0, 0, "a\x7fb")), "glyph_missing", 0)         # DEL

    def test_polyline_stroke_overflow_at_bottom_rejected(self):
        self.check(scene(poly([10, 10, 100, 198], 2)), "ok")                # 198+2 = 200，剛好
        self.check(scene(poly([10, 10, 100, 199], 2)), "out_of_bounds", 0)  # 底部線寬溢出
        self.check(scene(poly([10, 10, 199, 20], 2)), "out_of_bounds", 0)   # 右側
        self.check(scene(poly([10, 10, 100, 199], 1)), "ok")

    def test_same_scene_renders_bit_identical(self):
        sc = scene(rect(5, 5, 50, 20, "red"), text(10, 40, "Hello 123", "medium"), poly([0, 0, 196, 196], 3, "black"),
                   mask(20, 100, 16, 2, b"\xff\x00\xaa\x55", "yellow"), rect(60, 60, 30, 30, "black", False))
        a = self.L.render(SPEC4, sc)
        b = self.L.render(SPEC4, sc)
        self.assertTrue(a[0].ok)
        self.assertEqual(a[1], b[1])
        self.assertEqual(len(a[1]), 200 * 200)
        # 新建一份 Python 物件結構完全相同的場景，結果也要一樣（不依賴指標位址）
        import copy
        c = self.L.render(SPEC4, copy.deepcopy(sc))
        self.assertEqual(a[1], c[1])

    # ---- 其他規則 ---------------------------------------------------------

    def test_text_bounds_use_metrics(self):
        w, h = self.L.tier_metrics("medium")
        n = 200 // w
        self.check(scene(text(0, 0, "A" * n, "medium")), "ok")
        self.check(scene(text(0, 0, "A" * (n + 1), "medium")), "out_of_bounds", 0)
        self.check(scene(text(0, 200 - h, "A", "medium")), "ok")
        self.check(scene(text(0, 200 - h + 1, "A", "medium")), "out_of_bounds", 0)
        self.check(scene(text(0, 0, "")), "non_positive_size", 0)

    def test_tier_must_be_in_spec(self):
        spec = dict(SPEC4, font_tiers=["small"])
        self.check(scene(text(0, 0, "x", "large")), "unknown_tier", 0, spec)
        self.check(scene(text(0, 0, "x", "huge")), "unknown_tier", 0)
        el = text(0, 0, "x")
        del el["tier"]
        self.check(scene(el), "missing_field", 0)

    def test_malformed_utf8_rejected(self):
        e = text(0, 0, "x")
        for raw in (b"\xc3", b"\xff", b"\xc0\x80", b"\xed\xa0\x80", b"a\xe2\x80"):
            with self.subTest(raw=raw):
                e["text"] = raw.decode("utf-8", "surrogateescape")
                # binding 會把 surrogate 轉回原位元組
                r = self.L.validate(SPEC4, scene(e))
                self.assertIn(r.code, ("bad_utf8", "glyph_missing"))
                self.assertFalse(r.ok)

    def test_embedded_nul_rejected(self):
        self.check(scene(text(0, 0, "a\x00b")), "glyph_missing", 0)

    def test_mask_rules(self):
        self.check(scene(mask(0, 0, 8, 1, b"\xff")), "ok")
        self.check(scene(mask(0, 0, 9, 1, b"\xff")), "mask_size_mismatch", 0)       # 該有 2 bytes
        self.check(scene(mask(0, 0, 8, 2, b"\xff")), "mask_size_mismatch", 0)
        self.check(scene(mask(0, 0, 200, 200, bytes(5000))), "ok")
        spec = dict(SPEC4, max_mask_bytes=4999)
        self.check(scene(mask(0, 0, 200, 200, bytes(5000))), "mask_too_large", 0, spec)
        # 信任檢查先於邊界檢查：超大又越界，報的是 too_large
        self.check(scene(mask(100, 100, 400, 400, bytes(20000))), "mask_too_large", 0)
        self.check(scene(mask(100, 100, 200, 100, bytes(2500))), "out_of_bounds", 0)
        self.check(scene(mask(0, 0, 0, 5, b"")), "non_positive_size", 0)

    def test_mask_pixels(self):
        sc = scene(mask(3, 4, 10, 2, bytes([0b10100000, 0b01000000, 0b00000000, 0b11000000]), "red"))
        r, fb = self.L.render(SPEC4, sc)
        self.assertTrue(r.ok)
        px = lambda x, y: fb[y * 200 + x]  # noqa: E731
        red = 2
        self.assertEqual([px(3 + i, 4) for i in range(10)], [red, 0, red, 0, 0, 0, 0, 0, 0, red])
        self.assertEqual([px(3 + i, 5) for i in range(10)], [0, 0, 0, 0, 0, 0, 0, 0, red, red])
        self.assertEqual(sum(1 for v in fb if v), 5)

    def test_polyline_rules(self):
        self.check(scene(poly([1, 1], 1)), "too_few_points", 0)
        self.check(scene(poly([1, 1, 2], 1)), "too_few_points", 0)
        self.check(scene(poly([1, 1, 2, 2], 0)), "bad_stroke", 0)
        self.check(scene(poly([1, 1, 2, 2], 17)), "bad_stroke", 0)
        self.check(scene(poly([1, 1, 2, 2], 16)), "ok")
        self.check(scene(poly([0, 0] * 600, 1)), "too_many_points", 0)
        self.check(scene(poly([-1, 1, 2, 2], 1)), "out_of_bounds", 0)

    def test_too_many_elements_and_bad_kind(self):
        spec = dict(SPEC4, max_elements=2)
        self.check(scene(rect(0, 0, 1, 1), rect(1, 1, 1, 1)), "ok", None, spec)
        self.check(scene(rect(0, 0, 1, 1), rect(1, 1, 1, 1), rect(2, 2, 1, 1)), "too_many_elements", -1, spec)
        self.check(scene({"kind": "circle", "color": "black"}), "unknown_kind", 0)
        self.check(scene({"kind": "rect", "x": 0, "y": 0, "w": 5, "color": "black"}), "missing_field", 0)

    def test_first_bad_element_is_reported(self):
        self.check(scene(rect(0, 0, 5, 5), rect(0, 0, 5, 5, "mauve"), rect(300, 0, 5, 5)), "unknown_color", 1)

    def test_huge_integers_do_not_wrap(self):
        # 2**32 + 5 若被截成 int32 會變成 5 而通過
        self.check(scene(rect(2 ** 32 + 5, 0, 10, 10)), "out_of_bounds", 0)
        self.check(scene(rect(0, 0, 2 ** 32 + 10, 10)), "out_of_bounds", 0)
        self.check(scene(poly([2 ** 40, 0, 1, 1], 1)), "out_of_bounds", 0)
        self.check(scene(poly([0, 0, 1, 1], 2 ** 32 + 1)), "bad_stroke", 0)

    def test_bad_spec(self):
        self.check(scene(), "bad_spec", -1, dict(SPEC4, width=0))
        self.check(scene(), "bad_spec", -1, dict(SPEC4, palette=[]))
        self.check(scene(), "ok", -1, dict(SPEC4, width=1, height=1))

    def test_render_paints_in_order_with_palette_indices(self):
        sc = scene(rect(0, 0, 10, 10, "black"), rect(5, 5, 10, 10, "red"), bg="yellow")
        r, fb = self.L.render(SPEC4, sc)
        px = lambda x, y: fb[y * 200 + x]  # noqa: E731
        self.assertEqual((px(100, 100), px(2, 2), px(7, 7), px(12, 12)), (3, 1, 2, 2))   # yellow black red red

    def test_rect_outline_vs_filled(self):
        r, fb = self.L.render(SPEC4, scene(rect(10, 10, 5, 5, "black", False)))
        n = sum(1 for v in fb if v == 1)
        self.assertEqual(n, 16)                 # 5x5 外框 = 16
        r, fb = self.L.render(SPEC4, scene(rect(10, 10, 5, 5, "black", True)))
        self.assertEqual(sum(1 for v in fb if v == 1), 25)

    def test_polyline_brush_covers_stroke_square(self):
        r, fb = self.L.render(SPEC4, scene(poly([10, 10, 10, 10], 3, "red")))
        self.assertEqual(sorted({(i % 200, i // 200) for i, v in enumerate(fb) if v == 2}),
                         sorted((10 + dx, 10 + dy) for dx in range(3) for dy in range(3)))
        # 斜線的端點都畫到
        r, fb = self.L.render(SPEC4, scene(poly([0, 0, 50, 30], 1)))
        self.assertEqual((fb[0], fb[30 * 200 + 50]), (1, 1))

    def test_metrics_agree_with_contract_and_render(self):
        c = contract.load()
        self.assertEqual(list(self.L.all_metrics()), c["enums"]["Tier"])
        for tier in c["enums"]["Tier"]:
            w, h = self.L.tier_metrics(tier)
            for ch in "AgjW@~ ":
                r, fb = self.L.render(SPEC4, scene(text(7, 9, ch * 3, tier)))
                self.assertTrue(r.ok)
                ink = [(i % 200, i // 200) for i, v in enumerate(fb) if v]
                for x, y in ink:                        # 墨跡不能跑出 validate 算出來的格子
                    self.assertTrue(7 <= x < 7 + 3 * w and 9 <= y < 9 + h, (tier, ch, x, y))

    def test_every_printable_ascii_glyph_has_ink_except_space(self):
        for tier in ("small", "medium", "large"):
            for cp in range(0x21, 0x7F):
                r, fb = self.L.render(SPEC4, scene(text(0, 0, chr(cp), tier)))
                self.assertTrue(any(fb), (tier, chr(cp)))
            r, fb = self.L.render(SPEC4, scene(text(0, 0, " ", tier)))
            self.assertFalse(any(fb))

    def test_distinct_glyphs_look_different(self):
        seen = {}
        for cp in range(0x21, 0x7F):
            r, fb = self.L.render(SPEC4, scene(text(0, 0, chr(cp), "medium")))
            self.assertNotIn(fb, seen, "%r 和 %r 的字形一樣" % (chr(cp), seen.get(fb)))
            seen[fb] = chr(cp)

    def test_fuzz_random_scenes_never_crash_and_valid_ones_render(self):
        rnd = random.Random(7)
        kinds = ["text", "rect", "polyline", "mask", "weird"]
        colors = ["white", "black", "red", "yellow", "green", None]
        valid = 0
        for _ in range(1500):
            els = []
            for _ in range(rnd.randrange(0, 5)):
                k = rnd.choice(kinds)
                e = {"kind": k, "color": rnd.choice(colors)}
                for f in ("x", "y", "w", "h", "stroke"):
                    if rnd.random() < 0.8:
                        e[f] = rnd.choice([-3, 0, 1, 7, 50, 199, 200, 201, 2 ** 31, -2 ** 31 - 5])
                if k == "text":
                    e["text"] = rnd.choice(["", "hi", "–", "Hello World 123456"])
                    e["tier"] = rnd.choice(["small", "medium", "large", "x"])
                if k == "polyline":
                    e["points"] = [rnd.choice([0, 1, 100, 199, 200, -1]) for _ in range(rnd.choice([0, 2, 4, 6, 7]))]
                if k == "mask":
                    e["bits"] = bytes(rnd.randrange(256) for _ in range(rnd.choice([0, 1, 4, 100])))
                if rnd.random() < 0.5:
                    e["filled"] = rnd.choice([True, False])
                els.append(e)
            sc = scene(*els, bg=rnd.choice(["white", "pink"]))
            r = self.L.validate(SPEC4, sc)
            rr, fb = self.L.render(SPEC4, sc)
            self.assertEqual(r.code, rr.code)
            self.assertEqual(fb is not None, r.ok)
            if r.ok:
                valid += 1
                self.assertTrue(all(v < 4 for v in fb))
        self.assertGreater(valid, 20)

    def test_render_refuses_small_framebuffer_and_leaves_it_alone(self):
        lib_ = self.L.lib
        keep = []
        s = self.L._spec(SPEC4, keep)
        sc = self.L._scene(scene(rect(0, 0, 5, 5)), keep)
        fb = (ctypes.c_uint8 * 100)(*([9] * 100))
        st = lib_.weave_render(ctypes.byref(s), ctypes.byref(sc), fb, 100)
        self.assertEqual(lib_.weave_code_name(st.code).decode(), "fb_too_small")
        self.assertTrue(all(v == 9 for v in fb))

    def test_invalid_scene_leaves_framebuffer_untouched(self):
        keep = []
        s = self.L._spec(SPEC4, keep)
        sc = self.L._scene(scene(rect(0, 0, 5, 5), rect(0, 0, 500, 5)), keep)
        fb = (ctypes.c_uint8 * 40000)(*([9] * 40000))
        st = self.L.lib.weave_render(ctypes.byref(s), ctypes.byref(sc), fb, 40000)
        self.assertEqual(st.code, 11)
        self.assertTrue(all(v == 9 for v in fb))


if __name__ == "__main__":
    unittest.main()
