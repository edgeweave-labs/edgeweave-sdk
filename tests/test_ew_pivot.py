"""首頁三片面板的滑動手勢（firmware/ew_system/ew_pivot.c，可攜純函式，和 ew_swipe 同一層）：編成 .so 用 ctypes 驗；
接進系統層（只在前景 app 訂閱了 input.touch 的 swipe 時才判斷）的行為在 tests/test_sys_home.py。

事件種類同契約 TouchKind：1 tap、2 down、3 move、4 up。規則：位移至少 100 px 且主軸壓過另一軸 2 倍（|dx| > 2|dy|）才算；
手指往左滑回 LEFT（首頁換到右邊那片）、往右滑回 RIGHT；上下同理（UP＝手指往上，內容往下翻一頁）。
"""
import ctypes
import re
import unittest

from tests.support import ROOT, build

TAP, DOWN, MOVE, UP = 1, 2, 3, 4
NONE, LEFT, RIGHT, UPW, DOWNW = 0, 1, 2, 3, 4


class Pivot(ctypes.Structure):
    _fields_ = [("active", ctypes.c_uint8), ("fired", ctypes.c_uint8), ("x0", ctypes.c_int16), ("y0", ctypes.c_int16)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_pivot.so")))
    L.ew_pivot_init.argtypes = [ctypes.POINTER(Pivot)]
    L.ew_pivot_feed.argtypes = [ctypes.POINTER(Pivot), ctypes.c_int, ctypes.c_int, ctypes.c_int]
    L.ew_pivot_feed.restype = ctypes.c_int
    return L


class Gesture:
    def __init__(self):
        self.L = lib()
        self.s = Pivot()
        self.L.ew_pivot_init(ctypes.byref(self.s))

    def feed(self, kind, x, y):
        return self.L.ew_pivot_feed(ctypes.byref(self.s), kind, x, y)

    def run(self, events):
        return [self.feed(*e) for e in events]

    def result(self, events):
        """整段接觸只該有一個非零結果；回那個結果（沒有＝0）。"""
        got = [r for r in self.run(events) if r]
        assert len(got) <= 1, got
        return got[0] if got else 0


def drag(x0, y0, x1, y1, steps=6, with_down=True, with_up=True):
    ev = []
    if with_down:
        ev.append((DOWN, x0, y0))
    for i in range(1, steps + 1):
        ev.append((MOVE, x0 + (x1 - x0) * i // steps, y0 + (y1 - y0) * i // steps))
    if with_up:
        ev.append((UP, x1, y1))
    return ev


def header_value(name):
    text = (ROOT / "firmware" / "ew_system" / "ew_pivot.h").read_text(encoding="utf-8")
    return int(re.search(r"#define %s (\d+)" % name, text).group(1))


class PivotSwipe(unittest.TestCase):
    def test_constants_are_the_documented_values(self):
        self.assertEqual(header_value("EW_PIVOT_MIN_PX"), 100)
        self.assertEqual(ctypes.c_int.in_dll(lib(), "ew_pivot_dominance").value, 2)

    def test_horizontal_swipes_both_ways(self):
        self.assertEqual(Gesture().result(drag(400, 400, 250, 410)), LEFT)       # 往左 150 px
        self.assertEqual(Gesture().result(drag(100, 400, 300, 380)), RIGHT)      # 往右 200 px、垂直 20

    def test_vertical_swipes_both_ways(self):
        self.assertEqual(Gesture().result(drag(240, 600, 250, 450)), UPW)        # 手指往上 150 px
        self.assertEqual(Gesture().result(drag(240, 300, 230, 480)), DOWNW)

    def test_exactly_the_threshold_counts_and_one_pixel_less_does_not(self):
        self.assertEqual(Gesture().result(drag(300, 400, 200, 400, steps=1)), LEFT)       # 剛好 100
        self.assertEqual(Gesture().result(drag(300, 400, 201, 400, steps=1)), NONE)       # 99

    def test_dominance_is_strict_two_times(self):
        self.assertEqual(Gesture().result(drag(400, 400, 250, 326, steps=1)), LEFT)       # dx 150、dy 74：> 2 倍
        self.assertEqual(Gesture().result(drag(400, 400, 250, 325, steps=1)), NONE)       # dx 150、dy 75：剛好 2 倍，不算
        self.assertEqual(Gesture().result(drag(400, 400, 250, 480, steps=1)), NONE)       # 斜的不算（dx 150、dy 80）

    def test_tap_and_short_drags_are_ignored(self):
        g = Gesture()
        self.assertEqual(g.run([(TAP, 240, 400)]), [0])
        self.assertEqual(Gesture().result(drag(240, 400, 280, 405)), NONE)       # 短拖：長按、點一下前的抖動
        self.assertEqual(Gesture().result([(DOWN, 240, 400), (UP, 240, 400)]), NONE)

    def test_fires_on_the_move_that_crosses_without_waiting_for_release(self):
        g = Gesture()
        res = g.run(drag(400, 400, 200, 400, steps=4))        # down、4 個 move（x＝350、300、250、200）、up
        self.assertEqual(res, [0, 0, LEFT, 0, 0, 0])          # 第 2 個 move 到 x＝300（位移剛好 100）就觸發；之後的 move 與放開不再觸發
        self.assertEqual(g.feed(UP, 100, 400), 0)

    def test_one_contact_fires_once(self):
        g = Gesture()
        self.assertEqual(g.run(drag(450, 400, 50, 400, steps=8)).count(LEFT), 1)
        self.assertEqual([r for r in g.run([(MOVE, 20, 400), (UP, 20, 400)]) if r], [])

    def test_a_big_jump_is_judged_on_release(self):
        self.assertEqual(Gesture().run([(DOWN, 400, 400), (UP, 200, 410)]), [0, LEFT])

    def test_missing_down_uses_the_first_move_as_the_start(self):
        """light sleep 被觸控叫醒時第一個 down 可能沒送出來：第一個 move 就是起點。"""
        self.assertEqual(Gesture().result(drag(400, 400, 200, 400, with_down=False)), LEFT)

    def test_a_late_straightening_still_counts(self):
        g = Gesture()
        res = g.run([(DOWN, 300, 400), (MOVE, 380, 520), (MOVE, 130, 560), (UP, 130, 560)])    # 先斜後變成橫的：dx 170、dy 160 不算
        self.assertEqual(res, [0, 0, 0, 0])
        g2 = Gesture()
        self.assertEqual(g2.run([(DOWN, 300, 400), (MOVE, 280, 460), (MOVE, 100, 450), (UP, 100, 450)]), [0, 0, LEFT, 0])

    def test_new_down_starts_over(self):
        g = Gesture()
        g.run([(DOWN, 400, 400), (MOVE, 330, 400)])
        self.assertEqual(g.run(drag(400, 400, 250, 400)).count(LEFT), 1)       # 第一段沒到門檻就被新的 down 取代

    def test_tap_clears_the_state(self):
        g = Gesture()
        g.run([(DOWN, 400, 400), (MOVE, 380, 400), (TAP, 380, 400)])
        self.assertEqual(g.feed(MOVE, 150, 400), 0)           # tap 之後沒有起點：這個 move 只是新的起點
        self.assertEqual(g.feed(MOVE, 20, 400), LEFT)


if __name__ == "__main__":
    unittest.main()
