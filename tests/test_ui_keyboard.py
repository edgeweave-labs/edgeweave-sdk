"""The on-screen keyboard of weave.ui (runtime/lua/ui.lua): the state machine (pages, Shift, caps lock, delete, space, done), the geometry (every key reachable, nothing overlaps, the sizes the owner asked for),
and the one rule of e-paper typing that lives in the runtime: weave.defer runs after the queued work, once.

The Lua runs in weave-rt (no screen, no capabilities): a fake text source gives every string a mask of the right size."""
import json
import unittest

from tests.support_rt import run_lua

PRELUDE = r'''
local weave = require "weave"
local U = weave.ui
local function jlog(v) weave.log(json_like(v)) end
function json_like(v)
  local t = type(v)
  if t == "table" then
    if #v > 0 or next(v) == nil then
      local out = {}
      for i, x in ipairs(v) do out[i] = json_like(x) end
      return "[" .. table.concat(out, ",") .. "]"
    end
    local keys = {}
    for k in pairs(v) do keys[#keys + 1] = k end
    table.sort(keys)
    local out = {}
    for _, k in ipairs(keys) do out[#out + 1] = string.format("%q:%s", k, json_like(v[k])) end
    return "{" .. table.concat(out, ",") .. "}"
  elseif t == "string" then
    return string.format("%q", v):gsub("\\\n", "\\n")
  end
  return tostring(v)
end
-- a fake screen and a fake text source: every string is a mask of 10 px per character and px high
local shown
local screen = { spec = { width = 480, height = 800 }, show = function(self, sc) shown = sc return { ok = true } end }
local text = { render = function(self, str, px, maxw) local w = #str * 10 return { ok = true, w = w, h = px, bits = string.rep("\0", ((w + 7) // 8) * px) } end }
'''


def lua(body):
    out = run_lua(PRELUDE + body)
    return [json.loads(l) for l in out]


class State(unittest.TestCase):
    def test_every_printable_ascii_character_can_be_typed(self):
        got = lua(r'''
local kb = U.keyboard()
local typed = {}
local function walk()
  for _, row in ipairs(kb.pages[kb.page]) do
    for _, k in ipairs(row) do
      if k.kind == "char" or k.kind == "space" then
        local save = { kb.page, kb.shift }
        local ev = kb:press(k, 0)
        typed[ev.text] = true
        kb.page, kb.shift = save[1], save[2]
      end
    end
  end
end
kb.page, kb.shift = "abc", false walk()
kb.page, kb.shift = "abc", "once" walk()
kb.page, kb.shift = "num", false walk()
kb.page, kb.shift = "sym", false walk()
local out = {}
for ch in pairs(typed) do out[#out + 1] = ch end
table.sort(out)
jlog({ out })
''')
        typed = set(got[0][0])
        printable = {chr(c) for c in range(32, 127)}
        self.assertEqual(printable - typed, set())
        self.assertEqual(typed - printable, set())

    def test_shift_is_one_letter_then_back(self):
        got = lua(r'''
local kb = U.keyboard()
local function key(id) for _, row in ipairs(kb.pages[kb.page]) do for _, k in ipairs(row) do if k.id == id then return k end end end end
local r = {}
r[#r + 1] = kb:press(key("a"), 0).text
kb:press(key("shift"), 1)
r[#r + 1] = kb:press(key("a"), 2).text
r[#r + 1] = kb:press(key("a"), 3).text
jlog({ r, kb.shift })
''')
        self.assertEqual(got[0], [["a", "A", "a"], False])

    def test_two_quick_taps_on_shift_lock_it_and_a_third_releases_it(self):
        got = lua(r'''
local kb = U.keyboard()
local function key(id) for _, row in ipairs(kb.pages[kb.page]) do for _, k in ipairs(row) do if k.id == id then return k end end end end
local r = {}
kb:press(key("shift"), 10.0)
kb:press(key("shift"), 10.3)
r[#r + 1] = kb.shift
r[#r + 1] = kb:press(key("b"), 11).text
r[#r + 1] = kb:press(key("c"), 12).text
r[#r + 1] = kb.shift
kb:press(key("shift"), 20)
r[#r + 1] = kb.shift
r[#r + 1] = kb:press(key("d"), 21).text
jlog({ r })
''')
        self.assertEqual(got[0][0], ["lock", "B", "C", "lock", False, "d"])

    def test_a_slow_second_tap_on_shift_cancels_it(self):
        got = lua(r'''
local kb = U.keyboard()
local function key(id) for _, row in ipairs(kb.pages[kb.page]) do for _, k in ipairs(row) do if k.id == id then return k end end end end
kb:press(key("shift"), 10.0)
local once = kb.shift
kb:press(key("shift"), 11.0)
jlog({ once, kb.shift })
''')
        self.assertEqual(got[0], ["once", False])

    def test_changing_the_page_drops_shift_and_the_pressed_key(self):
        got = lua(r'''
local kb = U.keyboard()
local function key(id) for _, row in ipairs(kb.pages[kb.page]) do for _, k in ipairs(row) do if k.id == id then return k end end end end
kb:press(key("a"), 0)
kb:press(key("shift"), 1)
local before = kb.last
kb:press(key("page_num"), 2)
local on_num = { kb.page, kb.shift, tostring(kb.last) }
kb:press(key("page_sym"), 3)
local on_sym = kb.page
kb:press(key("page_abc"), 4)
jlog({ before == nil, on_num, on_sym, kb.page })
''')
        self.assertEqual(got[0], [True, ["num", False, "nil"], "sym", "abc"])

    def test_delete_space_and_done_are_events_and_the_pressed_key_is_remembered(self):
        got = lua(r'''
local kb = U.keyboard()
local function key(id) for _, row in ipairs(kb.pages[kb.page]) do for _, k in ipairs(row) do if k.id == id then return k end end end end
local d, s, n = kb:press(key("del"), 0), kb:press(key(" "), 0), nil
local last = kb.last
n = kb:press(key("done"), 0)
jlog({ d.del, s.text, last, n.done, tostring(kb.last) })
''')
        self.assertEqual(got[0], [True, " ", " ", True, "nil"])

    def test_the_labels_are_the_apps(self):
        got = lua(r'''
local kb = U.keyboard({ labels = { del = "X", space = "Y", done = "Z" } })
local labels = {}
for _, row in ipairs(kb.pages.abc) do for _, k in ipairs(row) do if k.kind == "del" or k.kind == "space" or k.kind == "done" then labels[#labels + 1] = k.label end end end
jlog({ labels })
''')
        self.assertEqual(got[0][0], ["X", "Y", "Z"])


class Geometry(unittest.TestCase):
    def test_every_key_on_every_page_is_reachable_and_nothing_overlaps(self):
        got = lua(r'''
local kb = U.keyboard()
local res = { pages = {}, bad = {} }
for _, page in ipairs({ "abc", "num", "sym" }) do
  kb.page = page
  kb.geom = { x = 0, y = 568, w = 480 }
  local rows = kb:layout(0, 568, 480)
  local n, minw, maxbottom = 0, 999, 0
  for r, row in ipairs(rows) do
    local prev_end = -1
    for _, c in ipairs(row) do
      n = n + 1
      if c.w < minw and c.k.kind == "char" then minw = c.w end
      if c.x < 0 or c.x + c.w > 480 or c.x < prev_end then res.bad[#res.bad + 1] = page .. ":" .. c.k.id .. " out of line" end
      prev_end = c.x + c.w
      local hit = kb:hit(c.x + c.w // 2, c.y + c.h // 2)
      if hit ~= c.k then res.bad[#res.bad + 1] = page .. ":" .. c.k.id .. " not hit at its centre" end
      local gap_hit = kb:hit(c.x + c.w // 2, c.y + c.h + 2)          -- the gap under a key is still this key (no dead zone)
      if gap_hit ~= c.k then res.bad[#res.bad + 1] = page .. ":" .. c.k.id .. " gap under it is dead" end
      if c.y + c.h > maxbottom then maxbottom = c.y + c.h end
    end
  end
  res.pages[page] = { n, minw, maxbottom - 568, #rows }
end
res.outside = { kb.geom ~= nil, kb:hit(10, 100) == nil, kb:hit(10, 568 + 224) == nil }
jlog(res)
''')[0]
        self.assertEqual(got["bad"], [])
        for page, (n, minw, height, rows) in got["pages"].items():
            self.assertEqual(rows, 4, page)                       # four rows
            self.assertGreaterEqual(minw, 44, page)               # a character key is 44 to 46 px wide at 480 px
            self.assertLessEqual(minw, 46, page)
            self.assertLessEqual(height, 224, page)
        self.assertEqual(got["outside"], [True, True, True])

    def test_a_keyboard_is_at_most_a_few_dozen_elements(self):
        got = lua(r'''
local ui = U.new(screen, text, { cache = 240 })
local res = {}
local kb = U.keyboard()
for _, page in ipairs({ "abc", "num", "sym" }) do
  kb.page = page
  ui.els = {}
  ui:draw_keyboard(kb, 0, 568, 480)
  res[page] = #ui.els
end
kb.page, kb.shift, kb.last = "abc", "lock", "e"
ui.els = {}
ui:draw_keyboard(kb, 0, 568, 480)
res.lock = #ui.els
jlog(res)
''')[0]
        for k, v in got.items():
            self.assertLessEqual(v, 70, k)                        # the screen holds 128 elements, the system's chrome and the page take the rest

    def test_a_tap_on_the_drawn_keyboard_types_the_character_under_the_finger(self):
        got = lua(r'''
local ui = U.new(screen, text, { cache = 240 })
local kb = U.keyboard()
local typed = {}
kb.on_event = function(ev) if ev.text then typed[#typed + 1] = ev.text end end
ui:draw_keyboard(kb, 0, 568, 480)
ui:tap(2 + 22, 568 + 25)         -- the first key of the first row: q
ui:tap(230, 568 + 56 * 3 + 25)   -- the space bar
jlog(typed)
''')[0]
        self.assertEqual(got, ["q", " "])


class Defer(unittest.TestCase):
    def test_deferred_work_runs_after_the_current_work_and_only_when_asked(self):
        got = lua(r'''
local order = {}
weave.defer(function() order[#order + 1] = "deferred" end)
order[#order + 1] = "main"
weave.sleep(1)
jlog(order)
''')[0]
        self.assertEqual(got, ["main", "deferred"])


if __name__ == "__main__":
    unittest.main()
