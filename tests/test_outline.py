"""輪廓模式：被拒絕的場景也要能畫出來，並標出出錯的元素。"""
import unittest

from scene.binding import (OUTLINE_BAD, OUTLINE_GHOST, OUTLINE_OK, OUTLINE_OUTSIDE, OUTLINE_SCREEN,
                           OUTLINE_SCREEN_EDGE, lib)
from tests.test_scene import SPEC4, mask, poly, rect, scene, text


class OutlineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.L = lib()

    def px(self, w, data, x, y):
        return data[y * w + x]

    def test_boxes_flag_exactly_the_bad_element(self):
        sc = scene(text(10, 10, "Hi", "medium"), rect(150, 150, 80, 20), poly([5, 5, 40, 40], 3))
        self.assertEqual(self.L.validate(SPEC4, sc).code, "out_of_bounds")
        boxes = self.L.element_boxes(SPEC4, sc)
        self.assertEqual([b["ok"] for b in boxes], [True, False, True])
        self.assertEqual(boxes[1]["code"], "out_of_bounds")
        self.assertEqual((boxes[0]["x"], boxes[0]["y"], boxes[0]["w"], boxes[0]["h"]), (10, 10, 28, 24))
        self.assertEqual((boxes[1]["x"], boxes[1]["w"]), (150, 80))
        self.assertEqual((boxes[2]["x"], boxes[2]["w"]), (5, 38))      # 折線的框要把線寬算進去

    def test_boxes_report_every_bad_element_not_only_the_first(self):
        sc = scene(rect(0, 0, 10, 10, color="mauve"), rect(190, 0, 20, 10), text(0, 0, "ok", "small"))
        boxes = self.L.element_boxes(SPEC4, sc)
        self.assertEqual([b["code"] for b in boxes], ["unknown_color", "out_of_bounds", "ok"])

    def test_boxes_survive_missing_fields(self):
        sc = scene({"kind": "rect", "color": "black", "x": 1, "y": 1}, {"kind": "text", "color": "black"})
        boxes = self.L.element_boxes(SPEC4, sc)
        self.assertEqual([b["has_box"] for b in boxes], [False, False])
        self.assertEqual([b["code"] for b in boxes], ["missing_field", "missing_field"])

    def test_text_box_uses_font_metrics_even_with_missing_glyph(self):
        boxes = self.L.element_boxes(SPEC4, scene(text(0, 0, "a–b", "small")))
        self.assertEqual(boxes[0]["code"], "glyph_missing")
        self.assertEqual(boxes[0]["w"], 3 * 7)             # 缺字的元素框還是畫得出來

    def test_outline_draws_rejected_scene_with_margin(self):
        sc = scene(rect(0, 0, 20, 20, filled=True), rect(190, 100, 40, 10))
        self.assertEqual(self.L.validate(SPEC4, sc).code, "out_of_bounds")
        m = 50
        w, h, d = self.L.render_outline(SPEC4, sc, m)
        self.assertEqual((w, h), (300, 300))
        self.assertEqual(self.px(w, d, 0, 0), OUTLINE_OUTSIDE)
        self.assertEqual(self.px(w, d, m + 100, m + 50), OUTLINE_SCREEN)
        self.assertEqual(self.px(w, d, m, m + 50), OUTLINE_SCREEN_EDGE)
        self.assertEqual(self.px(w, d, m + 5, m + 5), OUTLINE_GHOST)          # 通過的元素畫出實際內容
        self.assertEqual(self.px(w, d, m, m), OUTLINE_OK)                   # 通過的元素有淡框（蓋在螢幕邊界上）
        # 出錯的元素：框的右邊在螢幕外（x=190+40-1=229 → 畫布 279），粗 2 格
        self.assertEqual(self.px(w, d, m + 229, m + 105), OUTLINE_BAD)
        self.assertEqual(self.px(w, d, m + 228, m + 105), OUTLINE_BAD)
        self.assertEqual(self.px(w, d, m + 190, m + 100), OUTLINE_BAD)

    def test_outline_does_not_draw_content_of_bad_elements(self):
        sc = scene(rect(190, 0, 40, 10, filled=True))
        w, h, d = self.L.render_outline(SPEC4, sc, 50)
        self.assertNotIn(OUTLINE_GHOST, d)
        self.assertIn(OUTLINE_BAD, d)

    def test_outline_mask_content_is_ghosted(self):
        sc = scene(mask(10, 10, 8, 6, bytes([0xFF] * 6)))
        w, h, d = self.L.render_outline(SPEC4, sc, 0)
        self.assertEqual(self.px(w, d, 12, 12), OUTLINE_GHOST)

    def test_outline_is_pure_and_bounded(self):
        sc = scene(rect(-2 ** 30, -2 ** 30, 2 ** 31 - 1, 2 ** 31 - 1))        # 巨大的框不能拖慢或寫出界
        a = self.L.render_outline(SPEC4, sc, 30)
        b = self.L.render_outline(SPEC4, sc, 30)
        self.assertTrue(a == b)

    def test_outline_does_not_change_normal_render(self):
        sc = scene(text(10, 10, "Hi", "medium", "red"), rect(50, 50, 20, 20))
        r, fb = self.L.render(SPEC4, sc)
        self.assertTrue(r.ok)
        r2, fb2 = self.L.render(SPEC4, sc)
        self.assertEqual(fb, fb2)
        self.assertNotIn(255, fb)

    def test_outline_rejects_bad_arguments(self):
        with self.assertRaises(ValueError):
            self.L.render_outline(SPEC4, scene(), 2000)


if __name__ == "__main__":
    unittest.main()
