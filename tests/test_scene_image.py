"""image 元素：validator 與渲染器（scene/weave_scene.c，裝置和模擬器同一份）。"""
import unittest

import contract
from scene.binding import lib

SPEC6 = {"width": 40, "height": 20, "palette": ["white", "black", "red", "yellow", "green", "blue"],
         "font_tiers": ["small", "medium", "large"], "max_elements": 40, "max_mask_bytes": 100,
         "max_image_bytes": 400, "refresh": "slow", "sleepy": False}
SPEC_OLD = {k: v for k, v in SPEC6.items() if k != "max_image_bytes"}     # 舊板子：不宣告 max_image_bytes


def scene(*els, bg="white"):
    return {"background": bg, "elements": list(els)}


def pack(rows, bpp):
    """rows：每列一串索引 → 打包（列優先、高位在左、每列補齊到位元組）。獨立於 cli/imageconv.py 再寫一次，兩邊互相對照。"""
    out = bytearray()
    for row in rows:
        bits = "".join(format(v, "0%db" % bpp) for v in row)
        bits += "0" * (-len(bits) % 8)
        out += int(bits, 2).to_bytes(len(bits) // 8, "big") if bits else b""
    return bytes(out)


def image(x, y, w, h, bpp, bits):
    return {"kind": "image", "x": x, "y": y, "w": w, "h": h, "bpp": bpp, "bits": bits}


class ImageSceneTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.L = lib()

    def check(self, sc, code, element=None, spec=SPEC6):
        r = self.L.validate(spec, sc)
        self.assertEqual(r.code, code, r.message)
        if element is not None:
            self.assertEqual(r.element, element)
        rr, fb = self.L.render(spec, sc)             # render 對同一份場景也必須拒絕，而且不給 framebuffer
        self.assertEqual(rr.code, code)
        if code != "ok":
            self.assertIsNone(fb)
        return fb

    # ---- 渲染：每個 bpp 都要逐像素對 ----------------------------------------

    def test_render_exact_pixels_per_bpp(self):
        for bpp, maxv in ((1, 1), (2, 3), (4, 5)):
            rows = [[(x * 3 + y * 5 + 1) % (maxv + 1) for x in range(7)] for y in range(4)]   # 寬 7：每列有補齊的位元
            fb = self.check(scene(image(3, 2, 7, 4, bpp, pack(rows, bpp))), "ok")
            for y in range(20):
                for x in range(40):
                    inside = 3 <= x < 10 and 2 <= y < 6
                    want = rows[y - 2][x - 3] if inside else 0
                    self.assertEqual(fb[y * 40 + x], want, "bpp=%d (%d,%d)" % (bpp, x, y))

    def test_padding_bits_are_not_checked(self):
        # 寬 3、2 bpp：每列 6 個有效位元，後面 2 個是補齊的位元；填 11 也不算錯
        fb = self.check(scene(image(0, 0, 3, 1, 2, bytes([0b01101111]))), "ok")
        self.assertEqual([fb[0], fb[1], fb[2], fb[3]], [1, 2, 3, 0])
        # 寬 1、4 bpp：補齊的半個 byte 是 0xF（超出 6 色的 palette）也不算錯，但有效的那個像素超出就算
        self.check(scene(image(0, 0, 1, 1, 4, bytes([0x1F]))), "ok")
        self.check(scene(image(0, 0, 1, 1, 4, bytes([0xF1]))), "bad_pixel_index", 0)

    def test_image_overwrites_and_is_overwritten_in_order(self):
        base = pack([[2] * 4] * 4, 4)
        sc = scene({"kind": "rect", "x": 0, "y": 0, "w": 40, "h": 20, "color": "black", "filled": True},
                   image(5, 5, 4, 4, 4, base),
                   {"kind": "rect", "x": 6, "y": 6, "w": 1, "h": 1, "color": "yellow", "filled": True})
        fb = self.check(sc, "ok")
        self.assertEqual(fb[4 * 40 + 5], 1)        # 圖外還是 black（索引 1）
        self.assertEqual(fb[5 * 40 + 5], 2)        # 圖蓋掉底下的黑
        self.assertEqual(fb[6 * 40 + 6], 3)        # 後面的元素再蓋過圖

    def test_image_needs_no_color(self):
        self.check(scene(image(0, 0, 2, 2, 1, pack([[1, 0], [0, 1]], 1))), "ok")

    # ---- 拒絕：整份拒絕、不裁切不夾限 ----------------------------------------

    def test_spec_without_max_image_bytes_rejects_image(self):
        self.check(scene(image(0, 0, 2, 2, 1, pack([[1, 0], [0, 1]], 1))), "image_unsupported", 0, spec=SPEC_OLD)
        self.check(scene(image(0, 0, 2, 2, 1, pack([[1, 0], [0, 1]], 1))), "image_unsupported", 0,
                   spec=dict(SPEC6, max_image_bytes=0))

    def test_old_spec_still_renders_old_elements(self):
        sc = scene({"kind": "rect", "x": 0, "y": 0, "w": 4, "h": 4, "color": "black", "filled": True},
                   {"kind": "mask", "x": 8, "y": 0, "w": 8, "h": 1, "color": "red", "bits": b"\xff"})
        self.check(sc, "ok", spec=SPEC_OLD)

    def test_bad_bpp(self):
        for bpp in (0, 3, 5, 8, -1, 16):
            self.check(scene(image(0, 0, 2, 2, bpp, b"\0\0\0\0")), "bad_bpp", 0)
        self.check(scene(image(0, 0, 2, 2, "4", b"\0\0")), "bad_bpp", 0)          # 型別不對：不當成沒寫
        self.check(scene(image(0, 0, 2, 2, 4.0, b"\0\0")), "bad_bpp", 0)

    def test_missing_fields(self):
        good = image(0, 0, 2, 2, 4, bytes(2))
        for k in ("x", "y", "w", "h", "bpp"):
            bad = {a: b for a, b in good.items() if a != k}
            self.check(scene(bad), "missing_field", 0)

    def test_bits_length_must_be_exact(self):
        self.check(scene(image(0, 0, 5, 3, 2, bytes(2 * 3))), "ok")
        self.check(scene(image(0, 0, 5, 3, 2, bytes(2 * 3 - 1))), "image_size_mismatch", 0)
        self.check(scene(image(0, 0, 5, 3, 2, bytes(2 * 3 + 1))), "image_size_mismatch", 0)
        self.check(scene(image(0, 0, 5, 3, 2, b"")), "image_size_mismatch", 0)

    def test_max_image_bytes_is_a_hard_limit(self):
        spec = dict(SPEC6, max_image_bytes=40)                           # 20×4 @4bpp = 40 bytes：剛好
        self.check(scene(image(0, 0, 20, 4, 4, bytes(40))), "ok", spec=spec)
        self.check(scene(image(0, 0, 20, 4, 4, bytes(41))), "image_too_large", 0, spec=spec)
        self.check(scene(image(0, 0, 20, 5, 4, bytes(50))), "image_too_large", 0, spec=spec)
        # 宣告的寬高很大、bits 很短：先被「太大」擋下，不會去讀 bits 以外的記憶體
        self.check(scene(image(0, 0, 4000, 4000, 4, b"\0")), "image_too_large", 0, spec=spec)

    def test_pixel_index_beyond_palette_rejected(self):
        self.check(scene(image(0, 0, 2, 1, 4, bytes([0x55]))), "ok")             # 5＝blue，palette 最後一個
        self.check(scene(image(0, 0, 2, 1, 4, bytes([0x56]))), "bad_pixel_index", 0)   # 6 超出 6 色
        self.check(scene(image(0, 0, 2, 1, 4, bytes([0xF0]))), "bad_pixel_index", 0)
        two = dict(SPEC6, palette=["white", "black"])
        self.check(scene(image(0, 0, 8, 1, 2, bytes([0b00010010, 0b00000000]))), "bad_pixel_index", 0, spec=two)   # 索引 2
        self.check(scene(image(0, 0, 8, 1, 1, bytes([0b10101010]))), "ok", spec=two)

    def test_bounds_and_size(self):
        bits = bytes(2)
        self.check(scene(image(38, 0, 2, 2, 4, bits)), "ok")
        self.check(scene(image(39, 0, 2, 2, 4, bits)), "out_of_bounds", 0)
        self.check(scene(image(-1, 0, 2, 2, 4, bits)), "out_of_bounds", 0)
        self.check(scene(image(0, 19, 2, 2, 4, bits)), "out_of_bounds", 0)
        self.check(scene(image(0, 0, 0, 2, 4, b"")), "non_positive_size", 0)
        self.check(scene(image(0, 0, 2, -1, 4, b"")), "non_positive_size", 0)

    def test_second_bad_element_is_reported_by_index(self):
        good = image(0, 0, 2, 2, 4, bytes(2))
        self.check(scene(good, image(0, 0, 2, 2, 3, bytes(2))), "bad_bpp", 1)

    def test_other_kinds_still_need_a_color(self):
        self.check(scene({"kind": "rect", "x": 0, "y": 0, "w": 4, "h": 4}), "unknown_color", 0)
        self.check(scene({"kind": "mask", "x": 0, "y": 0, "w": 8, "h": 1, "bits": b"\xff"}), "unknown_color", 0)
        self.check(scene({"kind": "text", "x": 0, "y": 0, "text": "a", "tier": "small"}), "unknown_color", 0)

    # ---- 輪廓模式（場景被拒絕時除錯用）也要認得 image ---------------------------

    def test_outline_and_boxes_know_image(self):
        sc = scene(image(2, 3, 6, 4, 4, bytes(12)), image(0, 0, 2, 2, 7, bytes(4)))
        boxes = self.L.element_boxes(SPEC6, sc)
        self.assertEqual((boxes[0]["x"], boxes[0]["y"], boxes[0]["w"], boxes[0]["h"], boxes[0]["ok"]), (2, 3, 6, 4, True))
        self.assertEqual((boxes[1]["code"], boxes[1]["has_box"]), ("bad_bpp", True))
        w, h, px = self.L.render_outline(SPEC6, sc, margin=2)
        self.assertEqual((w, h), (44, 24))
        self.assertIn(3, set(px))                  # 通過驗證的圖畫成淡色的實際內容（GHOST）

    # ---- 契約 ----------------------------------------------------------------

    def test_contract_declares_image(self):
        c = contract.load()
        self.assertEqual(c["enums"]["ElementKind"][:4], ["text", "rect", "polyline", "mask"])   # 舊的編號不動
        self.assertEqual(c["enums"]["ElementKind"][4], "image")
        el = c["types"]["Element"]
        self.assertEqual(el["bpp"], "int?")
        spec = c["capabilities"]["display.scene"]["spec"]
        self.assertEqual(spec["max_image_bytes"], "int?")
        self.assertEqual(spec["panel_rgb"], "map<text>?")
        ck = contract.checker()
        ck.check("Scene", scene(image(0, 0, 2, 2, 4, bytes(2))))
        with self.assertRaises(ValueError):
            ck.fields(spec, dict(SPEC6, panel_rgb={"white": 5}), "spec")


if __name__ == "__main__":
    unittest.main()
