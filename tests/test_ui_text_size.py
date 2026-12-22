"""The body text size of weave.ui (runtime/lua/ui.lua): weave.ui.new(screen, text, { body = 20 }) and the sizes of ui:pivot_header.

The Lua runs in weave-rt with a fake text source that has the line heights of the embedded fonts (24, 30, 42 px for 16, 20, 28) and wraps like raster.text.
- without the option every widget draws, element by element, what it drew when 16 was a constant (tests/fixtures/ui_default.json, recorded before the option existed);
- with a bigger body the text is really bigger, every widget keeps what it draws inside the height it reports, and a text that only fits its place at the base size is drawn at the base size."""
import json
import unittest
from pathlib import Path

from tests.support_rt import run_lua
from tests.test_ui_keyboard import PRELUDE

GOLDEN = Path(__file__).parent / "fixtures" / "ui_default.json"

SETUP = PRELUDE + r'''
text = { render = function(self, str, px, maxw)
  local lines, w, best = 1, 0, 0
  for ch in str:gmatch("[%z\1-\127\194-\244][\128-\191]*") do
    local adv = #ch > 2 and px or px * 3 // 5
    if w + adv > maxw and w > 0 then lines, w = lines + 1, 0 end
    w = w + adv
    if w > best then best = w end
  end
  local h = lines * (px * 3 // 2)
  return { ok = true, w = best, h = h, bits = string.rep("\0", ((best + 7) // 8) * h) }
end }
-- every widget at y = 1000, alone: { name = { h = the height it reports, els = { { kind, x, y (from the widget's top), w, h, color, filled }, ... }, hot = { { x, y, w, h }, ... } } }
local function none() end
local WIDGETS = {
  row = function(ui) return ui:row(20, 1000, 440, "網路", "Wi-Fi 已連線", { fn = none }) end,
  row_tag = function(ui) return ui:row(20, 1000, 440, "時鐘", "1.2 MB", { fn = none, tag = "內建" }) end,
  row_long = function(ui) return ui:row(20, 1000, 440, "通知", "一二三四五六七八九十一二三四五六七八九十一二", { fn = none }) end,
  choice = function(ui) return ui:choice(20, 1000, 440, "殘影清除", { "少", "平衡", "多" }, 2, none) end,
  choice_long = function(ui) return ui:choice(20, 1000, 440, "同步", { "即時（一直連線）", "每 15 分鐘同步一次", "每小時同步一次" }, 1, none) end,
  toggle = function(ui) return ui:toggle(20, 1000, 440, "震動", true, none) end,
  toggle_long = function(ui) return ui:toggle(20, 1000, 440, "有人要我決定事情的時候要不要用震動提醒我呢", false, none) end,
  stepper = function(ui) return ui:stepper(20, 1000, 440, "音量", 50, "%", 0, 100, 10, none) end,
  field = function(ui) return ui:field(20, 1000, 440, "名稱", "書桌上的那一台") end,
  field_long = function(ui) return ui:field(20, 1000, 440, "名稱", "一二三四五六七八九十一二三四五六七八九十一二三四五") end,
  kv = function(ui) return ui:kv(20, 1000, 440, "目前版本", "v0.3.1") end,
  kv_long = function(ui) return ui:kv(20, 1000, 440, "上次檢查的時間與結果", "11/24 09:12 沒有新的版本可更新", true) end,
  section = function(ui) return ui:section(20, 1000, "省電") end,
  button = function(ui) return ui:button(20, 1000, 200, 52, "清除殘影", { fn = none }) end,
  button_filled = function(ui) return ui:button(20, 1000, 200, 52, "允許", { filled = true, px = 28 }) end,
  button_long = function(ui) return ui:button(20, 1000, 200, 52, "把這一頁的殘影全部清除", {}) end,
  button_dashed = function(ui) return ui:button(20, 1000, 200, 52, "插電後更新", { dashed = true }) end,
  menu = function(ui) return ui:menu(100, 1000, 280, "時鐘", "內建", { { label = "開啟", id = 1 }, { label = "移除", id = 2 } }).h end,
  page_mark = function(ui) ui:page_mark(2, 3, 460, 1000) return 34 end,
  pivot = function(ui) ui.regions = ui:pivot_header({ "通知", "首頁", "App" }, 2, 20, 1000) return 44 end,
}
local function measure(o)
  local res = {}
  for name, draw in pairs(WIDGETS) do
    local ui = U.new(screen, text, o)
    local r = { h = draw(ui), els = {}, hot = {} }
    for i, e in ipairs(ui.els) do r.els[i] = { e.kind, e.x, e.y - 1000, e.w, e.h, e.color, e.filled == true } end
    for i, q in ipairs(ui.regions or ui.hot) do r.hot[i] = { q.x, q.y - 1000, q.w, q.h } end
    res[name] = r
  end
  local ui = U.new(screen, text, o)
  res.choice_h = { ui:choice_h({ "少", "平衡", "多" }, 440), ui:choice_h({ "即時（一直連線）", "每 15 分鐘同步一次", "每小時同步一次" }, 440) }
  return res
end
'''


def lua(body):
    return [json.loads(l) for l in run_lua(SETUP + body)]


def masks(w):
    return [e for e in w["els"] if e[0] == "mask"]


class Defaults(unittest.TestCase):
    def test_without_the_option_every_widget_is_what_it_was(self):
        want = json.loads(GOLDEN.read_text(encoding="utf-8"))
        for o in ("nil", "{ cache = 200 }", "{ body = 16 }"):
            got = lua("for n, w in pairs(measure(%s)) do jlog({ n, w }) end" % o)
            self.assertEqual({n: w for n, w in got}, want, o)


class WhenTheDataIsFrom(unittest.TestCase):
    def test_data_of_another_day_says_the_day(self):
        """A widget said "23:40" the whole next day (and the day after) as if it were today's."""
        day = 1795500000 // 86400 * 86400                         # midnight UTC; the device is 8 hours ahead
        at = lambda d, h, m: day + d * 86400 + (h - 8) * 3600 + m * 60
        cases = [((at(0, 3, 5), at(0, 9, 0)), "3:05 的資料"), ((at(-1, 23, 40), at(0, 0, 30)), "11/23 23:40 的資料"), ((at(-30, 3, 5), at(0, 9, 0)), "10/25 03:05 的資料"), ((at(0, 3, 5), at(0, 3, 30)), "nil")]
        got = lua("".join("jlog({ tostring(U.stamp_text({ at = %d }, %d, 480, true)) }) " % c for c, _ in cases) + "jlog({ tostring(U.stamp_text({ at = %d, remote = true }, nil, 480, false)) })" % at(0, 3, 5))
        self.assertEqual([g[0] for g in got], [w for _, w in cases] + ["11/24 03:05 的資料"])


class Bigger(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.old = json.loads(GOLDEN.read_text(encoding="utf-8"))
        cls.new = dict(lua("for n, w in pairs(measure({ body = 20 })) do jlog({ n, w }) end"))

    def test_the_body_text_of_every_widget_is_bigger(self):
        for n in ("row", "row_tag", "choice", "toggle", "stepper", "field", "kv", "section", "button", "button_dashed", "menu", "page_mark"):
            self.assertIn(24, [e[4] for e in masks(self.old[n])], n)
            self.assertNotIn(24, [e[4] for e in masks(self.new[n])], n)
            self.assertIn(30, [e[4] for e in masks(self.new[n])], n)

    def test_every_widget_stays_inside_the_height_it_reports(self):
        for n, w in self.new.items():
            if n in ("choice_h", "pivot"):
                continue
            for e in w["els"]:
                self.assertGreaterEqual(e[2], 0, (n, e))
                self.assertLessEqual(e[2] + e[4], w["h"] + (1 if n.startswith("kv") else 0), (n, e))       # the last kv's rule is 2 px: one below, as before
                self.assertTrue(0 <= e[1] and e[1] + e[3] <= 480, (n, e))

    def test_a_label_does_not_touch_the_control_under_it(self):
        for n in ("choice", "stepper", "field"):
            label, box = masks(self.new[n])[0], next(e for e in self.new[n]["els"] if e[0] == "rect")
            self.assertLessEqual(label[2] + label[4], box[2], n)

    def test_texts_do_not_run_into_each_other(self):
        for n in ("kv", "kv_long", "row", "row_long"):
            a, b = masks(self.new[n])[:2]
            apart = a[1] + a[3] <= b[1] or b[1] + b[3] <= a[1] or a[2] + a[4] <= b[2] + 10                 # the line of a 28 px title ends in empty descender space
            self.assertTrue(apart, (n, a, b))

    def test_a_text_that_would_wrap_keeps_the_base_size(self):
        for n, which in (("row_long", 1), ("field_long", 1), ("kv_long", 0), ("kv_long", 1), ("button_long", 0)):
            self.assertEqual(masks(self.new[n])[which], masks(self.old[n])[which][:2] + [masks(self.new[n])[which][2]] + masks(self.old[n])[which][3:], n)
            self.assertEqual(masks(self.new[n])[which][4], 24, n)                                           # one line of the 16 px font

    def test_the_height_asked_for_beforehand_is_the_height_drawn(self):
        self.assertEqual(self.new["choice_h"], [self.new["choice"]["h"], self.new["choice_long"]["h"]])
        got = lua(r'''
for _, b in ipairs({ 16, 20 }) do
  local ui = U.new(screen, text, { body = b })
  local g = ui:body_grow()
  jlog({ 34 + g, ui:section(20, 0, "省電"), 96 + g, ui:stepper(20, 0, 440, "音量", 5, "", 0, 9, 1, print), 96 + g, ui:field(20, 0, 440, "名稱", "") })
end
''')
        self.assertEqual(got[0], [34, 34, 96, 96, 96, 96])
        self.assertEqual(got[1], [40, 40, 102, 102, 102, 102])

    def test_the_size_can_change_while_the_app_runs(self):
        got = lua(r'''
local ui = U.new(screen, text)
local h = { ui:body_grow() }
ui:set_body(20) h[2] = ui:body_grow()
ui:set_body(16) h[3] = ui:body_grow()
h[4] = pcall(ui.set_body, ui, 28)
h[5] = ui.body
jlog(h)
''')
        self.assertEqual(got[0], [0, 6, 0, False, 16])

    def test_a_size_the_fixed_heights_cannot_hold_is_refused(self):
        got = lua(r'''
local r = {}
for _, b in ipairs({ 15, 21, 28, 16.5, "20" }) do r[#r + 1] = pcall(U.new, screen, text, { body = b }) end
jlog(r)
''')
        self.assertEqual(got[0], [False] * 5)


class Pivot(unittest.TestCase):
    def test_the_header_takes_its_sizes(self):
        got = lua(r'''
local ui = U.new(screen, text)
local regions, right = ui:pivot_header({ "通知", "首頁" }, 2, 20, 54, { small = 20, h = 48 })
local els = {}
for i, e in ipairs(ui.els) do els[i] = { e.x, e.y, e.w, e.h } end
jlog({ regions, right, els })
''')[0]
        regions, right, els = got
        self.assertEqual([[r["x"], r["y"], r["w"], r["h"]] for r in regions], [[12, 48, 56, 48], [74, 48, 73, 48]])
        self.assertEqual(els, [[20, 57, 40, 30], [82, 47, 56, 42], [83, 47, 56, 42]])
        self.assertEqual(right, 139)


if __name__ == "__main__":
    unittest.main()
