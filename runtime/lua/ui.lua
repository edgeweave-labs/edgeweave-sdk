-- weave.ui：給每個 app 用的畫面零件庫（文字、矩形、清單列、按鈕、選項、開關、數字、分頁、空狀態、App 圖示、首頁小工具格子、點擊區域）。
-- 純 Lua，Hub 上的 app、裝置上的系統 app 與 SD 卡來的 app 看到同一份（和 weave.layout 一樣內建在 runtime 裡，不需要 require）；系統 app 也用它，沒有第二份。
-- 只用一般 app 也有的東西：weave.need 拿到的 display.scene 與 raster.text 能力。螢幕大小與色盤都從能力的 spec 讀；文字一律經 raster.text（含中文）點陣化成遮罩。
-- 狀態列與 app 標題列不在這裡：它們是系統的（能力 ui.chrome），app 不畫；座標照舊是整個螢幕的絕對座標，內容從 ui.chrome 回的 rect 開始畫。
--
-- 用法：
--   local ui = weave.ui.new(weave.need("screen"), weave.need("text"))
--   ui:text(20, 110, "標題", 28)
--   local h = ui:row(20, 160, 440, "網路", "Wi-Fi 已連線", { fn = function() ... end })
--   ui:flush()                                   -- 交給螢幕；點擊區域（hotspot）留著，之後 ui:tap(x, y) 找得到
local weave = ...
local nav = weave.nav
local U = {}
U.__index = U

-- o.cache：文字遮罩最多留幾筆（預設 80；超過整批清掉重來）。首頁有三片面板，要放得下三片的字，不然每次換片都重新點陣化。
-- o.body：內文的字級（標題列以外的字：列的說明、選項、標籤、按鈕），預設 BODY_BASE；最大 BODY_MAX（再大，80／52／48 高的列與按鈕就放不下）。給裝置有內嵌的字級，沒有的會取最接近的字型。
-- 版面跟著長：有一行標題的零件（choice、stepper、field、section）各高 ui:body_grow()，先算高度的人要加上它（choice 問 ui:choice_h）；row 80、kv 52、toggle 68 不變。
local BODY_BASE, BODY_MAX = 16, 20

function U.new(screen, text, o)
  local self = setmetatable({}, U)
  self:set_body(o and o.body or BODY_BASE)
  self.screen, self.text_cap = screen, text
  self.W, self.H = screen.spec.width, screen.spec.height
  self.els = {}
  self.hot = {}
  self.cache, self.cache_n = {}, 0
  self.cache_max = (o and o.cache) or 80
  return self
end

-- 換內文的字級（使用者改了文字大小）：下一次畫就用新的；之前排好的頁高度會變，要重排。
function U:set_body(px)
  if math.type(px) ~= "integer" or px < BODY_BASE or px > BODY_MAX then
    error(string.format("weave.ui：body 要是 %d 到 %d 的整數", BODY_BASE, BODY_MAX), 2)
  end
  self.body, self.grow = px, nil
end

-- ================================================================ 文字與基本形狀

-- 文字遮罩（同一段文字不重複向 raster.text 要）。沒有 raster.text 或空字串回 nil。
function U:mask(str, px, maxw)
  if not self.text_cap or str == nil or str == "" then return nil end
  local key = px .. ":" .. (maxw or 0) .. ":" .. str
  local m = self.cache[key]
  if m == nil then
    local r = self.text_cap:render(str, px, maxw or self.W)
    if r.ok and r.w > 0 and r.h > 0 then m = r else m = false end
    self.cache_n = self.cache_n + 1
    if self.cache_n > self.cache_max then self.cache, self.cache_n = {}, 0 end
    self.cache[key] = m
  end
  return m or nil
end

-- 畫文字，回傳寬、高。o.right＝靠右對齊的右緣 x；o.center＝以 x 為中心；o.color 預設黑；o.max_width 超過就換行。
function U:text(x, y, str, px, o)
  o = o or {}
  local m = self:mask(str, px, o.max_width)
  if not m then return 0, 0 end
  local ex = x
  if o.right then ex = o.right - m.w elseif o.center then ex = x - m.w // 2 end
  self.els[#self.els + 1] = { kind = "mask", x = ex, y = y, w = m.w, h = m.h, color = o.color or "black", bits = m.bits }
  return m.w, m.h
end

-- 文字的高（不畫）
function U:text_h(str, px, maxw)
  local m = self:mask(str, px, maxw)
  return m and m.h or px
end

-- 內文的一行比預設字級高多少（量字型的行高；預設字級就是 0，一次都不量）
function U:body_grow()
  if self.body == BODY_BASE then return 0 end
  if not self.grow then self.grow = self:text_h("國", self.body) - self:text_h("國", BODY_BASE) end
  return self.grow
end

-- 這一段內文用哪個字級：一行放得進 maxw 就用 body，放不下（會換行，擠出固定高度的列）就退回預設字級，所以放大不會讓原本看得到的字變成看不到
function U:body_px(str, maxw)
  if self.body == BODY_BASE then return BODY_BASE end
  local m = self:mask(str, self.body, maxw)
  return (m and m.h > self:text_h("國", self.body)) and BODY_BASE or self.body
end

function U:rect(x, y, w, h, o)
  o = o or {}
  self.els[#self.els + 1] = { kind = "rect", x = x, y = y, w = w, h = h, color = o.color or "black", filled = o.filled, radius = o.radius }
end

-- 圓角外框（2 點粗）
function U:frame(x, y, w, h)
  self:rect(x, y, w, h, { radius = 8 })
  self:rect(x + 1, y + 1, w - 2, h - 2, { radius = 7 })
end

-- 圓角外框（2 點粗、圓角比較小，給分段按鈕與小按鈕）
function U:box(x, y, w, h)
  self:rect(x, y, w, h, { radius = 6 })
  self:rect(x + 1, y + 1, w - 2, h - 2, { radius = 5 })
end

-- 兩點的線
function U:line(x0, y0, x1, y1, stroke)
  self.els[#self.els + 1] = { kind = "polyline", points = { x0, y0, x1, y1 }, stroke = stroke or 2, color = "black" }
end

-- 取走目前畫好的元素（小工具快照用：畫在一個以小工具左上角為原點的場景片段，不上屏）
function U:take()
  local els = self.els
  self.els = {}
  return els
end

function U:flush()
  local r = self.screen:show({ background = "white", elements = self.els })
  self.els = {}
  if not r.ok then weave.log("畫面被拒絕：" .. tostring(r.error)) end
  return r
end

-- 同一時間只畫一張：畫的過程要等 raster.text 與其他能力回覆（讓出），這時另一個回呼（鍵、觸控、計時）進來也想畫，
-- 就會把元素混在同一份清單裡。忙的時候只記一筆「畫完再畫一次」。
function U:redraw(fn)
  if self.busy then self.again = true return end
  self.busy = true
  repeat
    self.again = false
    local ok, err = pcall(fn)
    if not ok then self.busy = false error(err, 0) end
  until not self.again
  self.busy = false
end

-- ================================================================ 時間與日期的文字

-- 「14:05」；沒有時鐘能力或還沒有可信的時間（source 是 none）就是空字串
function U.clock_text(clock)
  if not clock then return "" end
  local c = clock:now()
  if not c.ok or c.source == "none" then return "" end
  return string.format("%d:%02d", c.h, c.mi)
end

-- 大小的字：「2.3 MB」「36 KB」（進位到 KB；1 MB 以上一位小數）
function U.size_text(bytes)
  local kb = math.max(1, (bytes + 1023) // 1024)
  if kb >= 1024 then return string.format("%.1f MB", kb / 1024) end
  return kb .. " KB"
end

-- 進度的字：「1.2 / 2.3 MB」「22 / 36 KB」（收到的、總共的，單位跟著總共的）
function U.progress_text(sent, total)
  if total >= 1048576 then return string.format("%.1f / %.1f MB", sent / 1048576, total / 1048576) end
  return math.min(total, (sent + 1023) // 1024) .. " / " .. math.max(1, (total + 1023) // 1024) .. " KB"
end

-- Unix 秒（UTC）→ 當地的「月/日 時:分」（tz_min：和 UTC 差幾分鐘，預設東八區）；today_epoch 給了而且是同一天就只有「時:分」。兩位數的分與時（「09:12」）。
function U.stamp(at, tz_min, today_epoch)
  local off = (tz_min or 480) * 60
  local t = at + off
  local days, sec = t // 86400, t % 86400
  local hm = string.format("%02d:%02d", sec // 3600, (sec % 3600) // 60)
  if today_epoch and (today_epoch + off) // 86400 == days then return hm end
  local z = days + 719468
  local era = z // 146097
  local doe = z - era * 146097
  local yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
  local doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
  local mp = (5 * doy + 2) // 153
  local d = doy - (153 * mp + 2) // 5 + 1
  local m = mp < 10 and mp + 3 or mp - 9
  return string.format("%d/%d %s", m, d, hm)
end

local WDAY = { [0] = "日", "一", "二", "三", "四", "五", "六" }
-- 「11月24日 星期二」；還沒有可信的時間就回 nil（不要顯示假日期）
function U.date_text(clock)
  if not clock then return nil end
  local c = clock:now()
  if not c.ok or c.source == "none" then return nil end
  return string.format("%d月%d日 星期%s", c.mo, c.d, WDAY[c.wday] or "")
end

-- ================================================================ 圖示

-- 小圖示：用字串畫的 1 bpp 點陣（# 是黑點），轉成一個遮罩元素。同一個圖示不重複轉。
local ICONS = {
  chevron_right = { "##......", "###.....", ".###....", "..###...", "...###..", "....###.", ".....###", "......##",
                    "......##", ".....###", "....###.", "...###..", "..###...", ".###....", "###.....", "##......" },
  lock = { "....####....", "...##..##...", "...#....#...", "...#....#...", "############", "############", "############", "#####..#####",
           "#####..#####", "############", "############", "############" },
  gear = { ".......##.......", "..##...##...##..", ".####.####.####.", "..############..", "...####..####...", ".#####....#####.",
           "..####....####..", "####........####", "####........####", "..####....####..", ".#####....#####.", "...####..####...",
           "..############..", ".####.####.####.", "..##...##...##..", ".......##......." },
}
-- 狀態列的圖示（鈴鐺、Wi-Fi 的各個狀態）只有一份點陣：runtime/icons/*.art（runtime/embed.py 編進 weave.icon_art，系統畫狀態列的 C 用同一份來源）。
-- 名稱：只有一個狀態的圖示（bell）就是圖示名；有好幾個狀態的是 <圖示>_<狀態>（wifi_good、wifi_fair、wifi_weak、wifi_none、wifi_sleep、wifi_borrow），wifi 等於 wifi_good。
for name, states in pairs(weave.icon_art) do
  for state, art in pairs(states) do ICONS[state == "default" and name or (name .. "_" .. state)] = art end
end
ICONS.wifi = ICONS.wifi_good
local function circle_art(d, ring, t)
  local rows = {}
  local c, r = d / 2, d / 2
  local ri = r - (t or 2)
  for y = 0, d - 1 do
    local row = {}
    for x = 0, d - 1 do
      local dx, dy = x + 0.5 - c, y + 0.5 - c
      local q = dx * dx + dy * dy
      local on = q <= r * r and (not ring or q > ri * ri)
      row[#row + 1] = on and "#" or "."
    end
    rows[#rows + 1] = table.concat(row)
  end
  return rows
end
ICONS.dot_on = circle_art(12, false)
ICONS.dot_off = circle_art(12, true)
local icon_cache = {}

local function icon_mask(name)
  local m = icon_cache[name]
  if m then return m end
  local art = ICONS[name]
  local w, h = #art[1], #art
  local bytes = {}
  for y = 1, h do
    local row = art[y]
    for bx = 0, (w + 7) // 8 - 1 do
      local b = 0
      for k = 0, 7 do
        local x = bx * 8 + k + 1
        b = b << 1
        if x <= w and row:sub(x, x) == "#" then b = b | 1 end
      end
      bytes[#bytes + 1] = string.char(b)
    end
  end
  m = { w = w, h = h, bits = table.concat(bytes) }
  icon_cache[name] = m
  return m
end

-- 畫一個小圖示（bell、wifi 與它的 wifi_fair／wifi_weak／wifi_none／wifi_sleep／wifi_borrow、chevron_right、gear、lock），左上角在 x, y；回傳寬、高
function U:icon(name, x, y, color)
  local m = icon_mask(name)
  self.els[#self.els + 1] = { kind = "mask", x = x, y = y, w = m.w, h = m.h, color = color or "black", bits = m.bits }
  return m.w, m.h
end

-- 圓環（直徑 d、t 點粗，預設 2）：左上角在 x, y（一般的圓角矩形放不下太大的圓角，大圓用遮罩畫）。回傳 d。
function U:ring(x, y, d, t)
  local name = "ring" .. d .. "x" .. (t or 2)
  if not ICONS[name] then ICONS[name] = circle_art(d, true, t) end
  self:icon(name, x, y)
  return d
end

-- App 圖示（App 清單的方塊用）：48×48、1 bit。app 是 sys.apps.list 的一項：有 icon（288 位元組的點陣，就是遮罩的 bits）就直接畫；
-- 沒有就畫預設圖示：實心圓角方塊加 app 名稱的第一個字（mark，白字）。左上角在 x, y。回傳 48。
U.ICON_SIZE = 48
function U:app_icon(app, x, y)
  local S = U.ICON_SIZE
  if type(app.icon) == "string" and #app.icon == S * S // 8 then
    self.els[#self.els + 1] = { kind = "mask", x = x, y = y, w = S, h = S, color = "black", bits = app.icon }
  else
    self:rect(x, y, S, S, { filled = true, radius = 8 })
    local mark = app.mark
    if (mark == nil or mark == "") and app.name then mark = app.name:match("^[%z\1-\127\194-\244][\128-\191]*") end
    if mark and mark ~= "" then
      local mm = self:mask(mark, 28)
      self:text(x + S // 2, y + (S - (mm and mm.h or 28)) // 2, mark, 28, { center = true, color = "white" })
    end
  end
  return S
end

-- 電池圖示：外框＋電量條，右緣在 right、垂直置中在 cy；pct 是 0–100（讀不到就只畫外框）。回傳左緣。
function U:battery(right, cy, pct)
  local w, h = 24, 12
  local x, y = right - w - 3, cy - h // 2
  self:rect(x, y, w, h, { radius = 2 })
  self:rect(x + w, y + 3, 3, h - 6, { filled = true })
  if pct and pct >= 0 then
    local fill = math.max(1, (w - 6) * math.min(100, pct) // 100)
    self:rect(x + 3, y + 3, fill, h - 6, { filled = true })
  end
  return x
end

-- 膠囊（兩頭半圓的長條）：外框 1 px；grey＝裡面填 50% 的點（灰色的實體鍵）。給按鍵示意圖用。
local pill_cache = {}
function U:pill(x, y, w, h, grey)
  local key = w .. "x" .. h .. (grey and "g" or "o")
  local m = pill_cache[key]
  if not m then
    local r = h / 2
    local stride = (w + 7) // 8
    local out = {}
    local function inside(px, py, rr)
      local cx = math.min(math.max(px + 0.5, r), w - r)
      local dx, dy = px + 0.5 - cx, py + 0.5 - r
      return dx * dx + dy * dy <= (r - rr) * (r - rr)
    end
    for py = 0, h - 1 do
      for bx = 0, stride - 1 do
        local b = 0
        for k = 0, 7 do
          local px = bx * 8 + k
          b = b << 1
          if px < w and inside(px, py, 0) and (not inside(px, py, 1) or (grey and (px + py) % 2 == 0)) then b = b | 1 end
        end
        out[#out + 1] = string.char(b)
      end
    end
    m = { w = w, h = h, bits = table.concat(out) }
    pill_cache[key] = m
  end
  self.els[#self.els + 1] = { kind = "mask", x = x, y = y, w = m.w, h = m.h, color = "black", bits = m.bits }
end

-- 虛線外框（遠端 app 的快照在主機離線時用）：一個遮罩，8 點一段、4 點空白，2 點粗
local dash_cache = {}
local function dashed_mask(w, h)
  local key = w .. "x" .. h
  if dash_cache[key] then return dash_cache[key] end
  local stride = (w + 7) // 8
  local rows = {}
  for y = 0, h - 1 do rows[y] = {} end
  local function put(x, y) rows[y][x] = true end
  for x = 0, w - 1 do
    if x % 12 < 8 then put(x, 0) put(x, 1) put(x, h - 1) put(x, h - 2) end
  end
  for y = 0, h - 1 do
    if y % 12 < 8 then put(0, y) put(1, y) put(w - 1, y) put(w - 2, y) end
  end
  local out = {}
  for y = 0, h - 1 do
    for bx = 0, stride - 1 do
      local b = 0
      for k = 0, 7 do
        b = b << 1
        if rows[y][bx * 8 + k] then b = b | 1 end
      end
      out[#out + 1] = string.char(b)
    end
  end
  local m = { w = w, h = h, bits = table.concat(out) }
  dash_cache[key] = m
  return m
end

function U:dashed(x, y, w, h)
  local m = dashed_mask(w, h)
  self.els[#self.els + 1] = { kind = "mask", x = x, y = y, w = m.w, h = m.h, color = "black", bits = m.bits }
end

-- ================================================================ 點擊區域與觸控

-- 登記一個可以點的區域（絕對座標）。id 給你自己認；fn 是點到時呼叫的函式（選用，收到這個區域的表）；z 大的在上面。畫的函式（button、row…）會自己登記。
function U:hotspot(x, y, w, h, id, fn, z)
  self.hot[#self.hot + 1] = { x = x, y = y, w = w, h = h, id = id, fn = fn, z = z }
end

function U:clear_hotspots()
  self.hot = {}
end

-- 點到哪一個區域（重疊時 z 大的、同 z 取後登記的）；沒有回 nil
function U:hit(x, y)
  return nav.hit(self.hot, x, y)
end

-- 一次輕點：找到區域就呼叫它的 fn(區域, x, y)（pcall：一個動作出錯不會讓整個回呼死掉；大塊的區域，例如鍵盤，要知道點在哪裡），回傳那個區域；沒有回 nil
function U:tap(x, y)
  local r = self:hit(x, y)
  if r and r.fn then
    local ok, err = pcall(r.fn, r, x, y)
    if not ok then weave.log("點擊處理出錯：" .. tostring(err)) end
  end
  return r
end

-- 接上觸控：touch 是 input.touch 能力。handlers.tap(region 或 nil, x, y)、handlers.long(region 或 nil, x, y)（按住不動超過 long_s 秒，預設 0.6）、
-- handlers.swipe(dir, x, y)（dir＝left／right／up／down；系統層判斷，只有 handlers 有 swipe 才會訂閱）。沒給 handlers.tap 時輕點呼叫區域登記的 fn。
-- 事件的形狀固定：觸控 { kind = tap／down／move／up, x, y }，滑動 { dir, x, y }，軟鍵 { key = 2／3, code = click／long }。
function U:on_touch(touch, handlers)
  if not touch then return end
  handlers = handlers or {}
  local long_s = handlers.long_s or 0.6
  local down
  if handlers.swipe then
    pcall(function()
      touch:on("swipe", function(s)
        down = nil
        handlers.swipe(s.dir, s.x, s.y)
      end)
    end)
  end
  touch:on("event", function(t)
    if t.kind == "down" then
      down = { x = t.x, y = t.y, at = weave.now(), moved = false }
    elseif t.kind == "move" then
      if down and (math.abs(t.x - down.x) > 24 or math.abs(t.y - down.y) > 24) then down.moved = true end
    elseif t.kind == "up" then
      local d = down
      down = nil
      if d and handlers.long and not d.moved and weave.now() - d.at >= long_s then
        handlers.long(self:hit(d.x, d.y), d.x, d.y)
      end
    elseif t.kind == "tap" then
      if handlers.tap then handlers.tap(self:hit(t.x, t.y), t.x, t.y) else self:tap(t.x, t.y) end
    end
  end)
end

-- 軟鍵（實體鍵 2 與 3）：spec 是 { [2] = { "標籤", fn }, [3] = { "標籤", fn } }（也可以只給一顆）。設標籤、接 press 事件（click 或 long 都呼叫 fn(code)），
-- 回傳系統回的可用矩形（要重畫之後才看得到窄帶）。sk 是 sys.softkeys 能力。
function U.softkeys(sk, spec)
  local labels, fns = {}, {}
  for key, s in pairs(spec) do
    labels["k" .. key] = s[1]
    fns[key] = s[2]
  end
  local r = sk:set(labels)
  sk:on("press", function(e)
    local fn = fns[e.key]
    if fn then fn(e.code) end
  end)
  return r.rect
end

-- ================================================================ 清單、按鈕、選項（回傳高度；需要的話自己登記點擊區域）

-- 按鈕：圓角框、置中的字。o.fn＝點下去做的事；o.filled＝實心反白（主要動作）；o.px 字級（預設是內文的字級）。回傳 h。
function U:button(x, y, w, h, label, o)
  o = o or {}
  local px = o.px or self:body_px(label, w - 16)
  if o.dashed then            -- 現在按了沒有用（灰掉）：虛線外框（1 bit 的面板沒有灰）、字照常置中、不登記點擊
    self:dashed(x, y, w, h)
    self:text(x + w // 2, y + (h - self:text_h(label, px)) // 2, label, px, { center = true, max_width = w - 16 })
    return h
  end
  if o.filled then
    self:rect(x, y, w, h, { filled = true, radius = 6 })
    self:text(x + w // 2, y + (h - self:text_h(label, px)) // 2, label, px, { center = true, color = "white", max_width = w - 16 })
  else
    self:box(x, y, w, h)
    self:text(x + w // 2, y + (h - self:text_h(label, px)) // 2, label, px, { center = true, max_width = w - 16 })
  end
  if o.fn then self:hotspot(x, y, w, h, o.id or label, o.fn) end
  return h
end

local SEG_H = 52
U.SEG_H = SEG_H

-- 這一排選項放不放得進一列（放不下就改成直排，一個選項一列）
local function seg_fits(self, labels, w)
  local cell = w // #labels
  for _, l in ipairs(labels) do
    local m = self:mask(l, self.body)
    if m and m.w + 16 > cell then return false end
  end
  return true
end

function U:segmented_h(labels, w)
  return seg_fits(self, labels, w) and SEG_H or #labels * 48
end

-- 分段按鈕（選一個）：labels 是選項的字，sel 是目前選的編號（1 起）；pick(i) 在點下去時呼叫。每個選項平分寬度；字放不下就改成直排。回傳用掉的高度。
function U:segmented(x, y, w, labels, sel, pick)
  local n, body = #labels, self.body
  if seg_fits(self, labels, w) then
    local cell = w // n
    self:box(x, y, w, SEG_H)
    for i, l in ipairs(labels) do
      local cx = x + (i - 1) * cell
      local cw = (i == n) and (w - cell * (n - 1)) or cell
      local ty = y + (SEG_H - self:text_h(l, body)) // 2
      if i == sel then
        self:rect(cx + 2, y + 2, cw - 4, SEG_H - 4, { filled = true })
        self:text(cx + cw // 2, ty, l, body, { center = true, color = "white" })
      else
        self:text(cx + cw // 2, ty, l, body, { center = true })
      end
      if i > 1 then self:rect(cx, y + 2, 1, SEG_H - 4, { filled = true }) end
      self:hotspot(cx, y, cw, SEG_H, i, function() pick(i) end)
    end
    return SEG_H
  end
  local rh = 48
  for i, l in ipairs(labels) do
    local ry = y + (i - 1) * rh
    local px = self:body_px(l, w - 32)
    self:rect(x, ry, w, rh, { radius = 6 })
    if i == sel then
      self:rect(x + 3, ry + 3, w - 6, rh - 6, { filled = true, radius = 4 })
      self:text(x + 16, ry + (rh - self:text_h(l, px)) // 2, l, px, { color = "white", max_width = w - 32 })
    else
      self:text(x + 16, ry + (rh - self:text_h(l, px)) // 2, l, px, { max_width = w - 32 })
    end
    self:hotspot(x, ry, w, rh, i, function() pick(i) end)
  end
  return #labels * 48
end

-- 標題在上、控制項在下的零件（choice、stepper、field）：畫標題那一行（預設字級高 28），回傳控制項的 y
local function draw_label(self, x, y, w, label)
  self:text(x, y + 4, label, self:body_px(label, w))
  return y + 28 + self:body_grow()
end

-- 選一個：標題（內文字級）在上、分段按鈕在下。回傳用掉的高度（標題＋按鈕＋16 的間隔）。
function U:choice(x, y, w, label, labels, sel, pick)
  local by = draw_label(self, x, y, w, label)
  return by - y + self:segmented(x, by, w, labels, sel, pick) + 16
end

function U:choice_h(labels, w)
  return 28 + self:body_grow() + self:segmented_h(labels, w) + 16
end

-- 開／關：標題在左、兩段按鈕在右。pick(on)。回傳 68。
function U:toggle(x, y, w, label, on, pick)
  local px = self:body_px(label, w - 170)
  self:text(x, y + 8 + (SEG_H - self:text_h(label, px, w - 170)) // 2, label, px, { max_width = w - 170 })
  self:segmented(x + w - 160, y + 8, 160, { "開", "關" }, on and 1 or 2, function(i) pick(i == 1) end)
  return 68
end

-- 數字：標題在上、［－］值［＋］在下。pick(新值)。回傳 96＋ui:body_grow()（標題＋52＋16）。
function U:stepper(x, y, w, label, value, unit, lo, hi, step, pick)
  local by, bw = draw_label(self, x, y, w, label), 84
  self:box(x, by, bw, SEG_H)
  self:box(x + w - bw, by, bw, SEG_H)
  self:text(x + bw // 2, by + 6, "－", 28, { center = true })
  self:text(x + w - bw // 2, by + 6, "＋", 28, { center = true })
  local str = tostring(value) .. ((unit and unit ~= "") and (" " .. unit) or "")
  self:text(x + w // 2, by + 10, str, 28, { center = true })
  if value > lo then self:hotspot(x, by, bw, SEG_H, "minus", function() pick(math.max(lo, value - step)) end) end
  if value < hi then self:hotspot(x + w - bw, by, bw, SEG_H, "plus", function() pick(math.min(hi, value + step)) end) end
  return by - y + SEG_H + 16
end

-- 只顯示的文字欄（裝置沒有鍵盤）：標題在上、框裡一行字。回傳 96＋ui:body_grow()（標題＋52＋16）。
function U:field(x, y, w, label, value)
  local shown = value ~= "" and value or "（空的）"
  local by, px = draw_label(self, x, y, w, label), self:body_px(shown, w - 24)
  self:rect(x, by, w, 52, { radius = 6 })
  self:text(x + 12, by + (52 - self:text_h(shown, px)) // 2, shown, px, { max_width = w - 24 })
  return by - y + 52 + 16
end

-- 清單的一列（高 80）：標題（28 px）、說明（內文字級）、下面一條細線；o.fn 有的話整列可以點、右邊畫「›」（o.chevron＝false 不畫）；o.tag 在右邊畫一個反白小標籤。回傳 80。
function U:row(x, y, w, title, sub, o)
  o = o or {}
  local h = o.h or 80
  self:rect(x, y + h - 1, w, 1, { filled = true })
  self:text(x, y + 8, title, 28, { max_width = w - 70 })
  if sub and sub ~= "" then self:text(x, y + 46, sub, self:body_px(sub, w - 70), { max_width = w - 70 }) end
  if o.tag then
    local tw = self:text(0, y + 12, o.tag, self.body, { right = x + w })
    self:rect(x + w - tw - 10, y + 8, tw + 20, 28 + self:body_grow(), { filled = true, radius = 6 })
    self:text(0, y + 14, o.tag, self.body, { right = x + w, color = "white" })
  elseif o.fn and o.chevron ~= false then
    self:text(0, y + 18, "›", 28, { right = x + w })
  end
  if o.fn then self:hotspot(x - 20, y, w + 40, h, o.id or title, o.fn) end
  return h
end

-- 唯讀的一列（高 52）：左邊名字、右邊值、下面一條線（last＝最後一列，線粗一點）。
function U:kv(x, y, w, label, value, last)
  local px = self.body
  if px ~= BODY_BASE then             -- 名字和值放不進同一行就一起退回預設字級（兩邊同一個大小）
    local a, b = self:mask(label, px), self:mask(value, px)
    if (a and a.w or 0) + (b and b.w or 0) + 12 > w then px = BODY_BASE end
  end
  self:text(x, y + 16, label, px)
  self:text(0, y + 16, value, px, { right = x + w })
  self:rect(x, y + 51, w, last and 2 or 1, { filled = true })
  return 52
end

-- 小標題。回傳 34＋ui:body_grow()。
function U:section(x, y, str)
  self:text(x, y + 8, str, self.body)
  return 34 + self:body_grow()
end

-- 空狀態：最多一句短的（畫面上不寫說明）。rect 是 ui.chrome 回的可用矩形。回傳用掉的高度。
function U:empty(rect, str)
  local _, h = self:text(rect.x + 20, rect.y + 20, str, 28, { max_width = rect.w - 40 })
  return h + 20
end

-- 頁碼「2 / 3」：右緣在 right、頂端在 y。只有一頁時什麼都不畫。
function U:page_mark(cur, total, right, y)
  if total and total > 1 then self:text(0, y, cur .. " / " .. total, self.body, { right = right }) end
end

-- 頁點：n 個圓點排成一排、置中在 cx，現在這一個是實心；cy 是圓心的高度
function U:dots(n, cur, cx, cy)
  local step = 24
  local x0 = cx - (n - 1) * step // 2 - 6
  for i = 1, n do self:icon(i == cur and "dot_on" or "dot_off", x0 + (i - 1) * step, cy - 6, "black") end
end

-- 分頁：把一串「積木」（{ h = 高度, draw = function(y) }）依序往下排，這一面放不下（超過 avail 高）就換下一面。回傳 pages（每面是積木的陣列）。
function U.paginate(blocks, avail)
  local pages, cur, used = {}, {}, 0
  for _, b in ipairs(blocks) do
    if used + b.h > avail and #cur > 0 then
      pages[#pages + 1] = cur
      cur, used = {}, 0
    end
    cur[#cur + 1] = b
    used = used + b.h
  end
  pages[#pages + 1] = cur
  return pages
end

-- 首頁樞紐標題列（Windows Phone 的 pivot）：三個標題由左到右排，現在這個又粗又大（疊兩次錯開 1 px 當粗體），其他的小而淡。
-- o（選用）：big、small＝兩種字級（預設 28、16），h＝點擊範圍的高（預設 44）。
-- 回傳每個標題的點擊範圍 { { x, y, w, h }, ... }（點一下就跳過去）和標題列右緣。
function U:pivot_header(titles, cur, x, y, o)
  o = o or {}
  local BIG, SMALL = o.big or 28, o.small or 16
  local regions = {}
  local gap = 22
  for i, t in ipairs(titles) do
    local big = i == cur
    local px = big and BIG or SMALL
    local m = self:mask(t, px)
    local w = m and m.w or 0
    local h = m and m.h or px
    local ty = y + (BIG - h) // 2 + (big and 0 or 4)
    self:text(x, ty, t, px)
    if big then self:text(x + 1, ty, t, px) w = w + 1 end
    regions[i] = { x = x - 8, y = y - 6, w = w + 16, h = o.h or 44 }
    x = x + w + gap
  end
  return regions, x - gap
end

-- ================================================================ 跳出選單與 App 的位置、能做什麼

-- 跳出選單（長按一個 App 之類）：白底的圓角框（3 點粗）疊在畫面上，標題列（名稱，右邊一個標籤）下面一列一個選項。
-- items＝{ { label =, id = }, ... }；回傳框的矩形 { x, y, w, h } 與每個選項的點擊範圍 { { x, y, w, h, id }, ... }（呼叫的人自己登記、自己判斷點到框外＝關掉）。
-- 1 bit 的面板沒有半透明：不淡化背景，只畫這個框，所以刷新只在框那一塊。
local MENU_HEAD, MENU_ROW, MENU_BORDER = 62, 56, 3
function U.menu_h(n) return 2 * MENU_BORDER + MENU_HEAD + n * MENU_ROW end

function U:menu(x, y, w, title, tag, items)
  local h = U.menu_h(#items)
  self:rect(x, y, w, h, { filled = true, color = "white", radius = 8 })
  for k = 0, MENU_BORDER - 1 do self:rect(x + k, y + k, w - 2 * k, h - 2 * k, { radius = 8 - k }) end
  local ix, iw = x + MENU_BORDER, w - 2 * MENU_BORDER
  local tw = 0
  local tm = (tag and tag ~= "") and self:mask(tag, self.body) or nil
  if tm then
    tw = tm.w + 12
    local th = 28 + self:body_grow()
    self:rect(ix + iw - 18 - tw, y + MENU_BORDER + (MENU_HEAD - th) // 2, tw, th, { radius = 4 })
    self:text(ix + iw - 18 - tw + 6, y + MENU_BORDER + (MENU_HEAD - tm.h) // 2, tag, self.body)
  end
  local nm = self:mask(title, 28, iw - 36 - tw - 12)
  local ty = y + MENU_BORDER + (MENU_HEAD - (nm and nm.h or 28)) // 2
  self:text(ix + 18, ty, title, 28, { max_width = iw - 36 - tw - 12 })
  self:text(ix + 19, ty, title, 28, { max_width = iw - 36 - tw - 12 })        -- 疊兩次錯開 1 px：粗體
  self:rect(ix, y + MENU_BORDER + MENU_HEAD - 2, iw, 2, { filled = true })
  local regions = {}
  local ry = y + MENU_BORDER + MENU_HEAD
  for i, it in ipairs(items) do
    local lm = self:mask(it.label, 20)
    local ly = ry + (MENU_ROW - (lm and lm.h or 20)) // 2
    self:text(ix + 18, ly, it.label, 20)
    self:text(ix + 19, ly, it.label, 20)
    if i < #items then self:rect(ix + 8, ry + MENU_ROW - 1, iw - 16, 1, { filled = true }) end
    regions[#regions + 1] = { x = ix, y = ry, w = iw, h = MENU_ROW, id = it.id }
    ry = ry + MENU_ROW
  end
  return { x = x, y = y, w = w, h = h }, regions
end

-- App 清單（sys.apps.list）一筆的位置標籤：內建、SD、內建儲存；遠端項目用它自己的角標。設定 › App 與首頁的長按選單讀同一份。
local STORE_TAG = { builtin = "內建", sd = "SD", internal = "內建儲存" }
function U.location_tag(a)
  if a.id:sub(1, 1) == "~" then return a.tag end
  return STORE_TAG[a.store] or ((a.tag ~= "" and a.tag) or "內建")
end

-- 這個 App 能不能移除（內建的不能）、能不能換回上一版（要有上一版）：設定 › App 與首頁的長按選單讀同一份；真正的規則在系統層（app_remove／app_rollback 會再擋一次）。
function U.can_remove(a) return a ~= nil and a.store ~= nil and a.store ~= "builtin" end
function U.can_rollback(a) return U.can_remove(a) and a.prev == true end

-- ================================================================ 首頁小工具的格子（快照）

local CELL_W = { small = 214, wide = 440 }
local CELL_H = { small = 120, wide = 100 }
U.CELL_W, U.CELL_H = CELL_W, CELL_H
local ROW_GAP, COL_GAP = 12, 12

-- 依序把 entries（{size=, h=, scene=, nelems=}）排進一頁一頁：小格兩欄、整排一欄；放不下（高度或元素數）就換頁。
-- 回傳頁的清單，每頁 { cells = { {entry=, x=, y=, w=, h=}, ... } }。top／bottom 是可用的垂直範圍，elem_budget 是一頁能放的元素數。
function U.pack_cells(entries, left, top, bottom, elem_budget)
  local pages, page = {}, nil
  local y, row_h, open_slot, used = top, 0, false, 0
  local function new_page()
    page = { cells = {} }
    pages[#pages + 1] = page
    y, row_h, open_slot, used = top, 0, false, 0
  end
  for _, e in ipairs(entries) do
    local w = CELL_W[e.size] or CELL_W.small
    local h = e.h or CELL_H[e.size] or CELL_H.small
    local cost = (e.nelems or 8) + 2
    if page == nil then new_page() end
    if e.size == "small" and open_slot and y + 0 >= top and used + cost <= elem_budget then
      local prev = page.cells[#page.cells]
      page.cells[#page.cells + 1] = { entry = e, x = left + w + COL_GAP, y = prev.y, w = w, h = h }
      row_h = math.max(row_h, h)
      open_slot = false
      used = used + cost
    else
      local ny = y + row_h + ((row_h > 0) and ROW_GAP or 0)
      if ny + h > bottom or used + cost > elem_budget then
        if #page.cells > 0 then new_page() ny = top end
      end
      y = ny
      page.cells[#page.cells + 1] = { entry = e, x = left, y = y, w = w, h = h }
      row_h = h
      open_slot = (e.size == "small")
      used = used + cost
    end
  end
  return pages
end

-- 畫一格：外框（2 點粗圓角；remote_off＝遠端 app 而且主機離線 → 虛線）＋快照的元素平移到格子裡（超出格子的元素直接略過）。
-- stamp：右下角的小字（「13:40 的資料」之類），沒有就不畫。回傳畫了幾個元素。
function U:draw_cell(cell, o)
  o = o or {}
  local x0, y0, w, h = cell.x, cell.y, cell.w, cell.h
  local before = #self.els
  if o.remote_off then
    local m = dashed_mask(w, h)
    self.els[#self.els + 1] = { kind = "mask", x = x0, y = y0, w = m.w, h = m.h, color = "black", bits = m.bits }
  else
    self:frame(x0, y0, w, h)
  end
  for _, e in ipairs(cell.entry.scene.elements or {}) do
    local c = {}
    for k, v in pairs(e) do c[k] = v end
    if c.kind == "polyline" then
      local pts = {}
      for i, v in ipairs(c.points) do pts[i] = v + ((i % 2 == 1) and x0 or y0) end
      c.points = pts
      self.els[#self.els + 1] = c
    elseif c.x and c.y and c.x < w and c.y < h and (not c.w or c.x + c.w <= w) and (not c.h or c.y + c.h <= h) then
      c.x, c.y = c.x + x0, c.y + y0
      self.els[#self.els + 1] = c
    end
  end
  if o.stamp and o.stamp ~= "" then
    local m = self:mask(o.stamp, 16)
    if m then self:text(0, y0 + h - m.h - 6, o.stamp, 16, { right = x0 + w - 10 }) end
  end
  return #self.els - before
end

-- 讀出所有放在首頁上、有快照的小工具（含畫面）。回傳 entries（給 pack_cells）；entry.live＝快照說的是使用中的裝置狀態（鎖定畫面不顯示）。
function U.load_widgets(widget)
  local out = {}
  local r = widget:list()
  if not r.ok then return out end
  for _, w in ipairs(r.widgets) do
    if w.shown and w.has then
      local g = widget:get(w.app)
      if g.ok and g.scene then
        out[#out + 1] = { app = w.app, name = w.name, size = g.size, h = g.h, at = g.at, remote = g.remote, live = w.live == true,
                          scene = g.scene, nelems = #(g.scene.elements or {}) }
      end
    end
  end
  return out
end

-- 小工具的「更新時間」小字：超過 30 分鐘沒更新才標（at 是 Unix 秒）；遠端而主機離線一律標。回傳字串或 nil。
function U.stamp_text(entry, now, tz_min, hub_up)
  if not entry.at or entry.at <= 0 then return nil end
  local stale = now and (now - entry.at) > 1800
  if not stale and not (entry.remote and not hub_up) then return nil end
  local t = (entry.at + (tz_min or 0) * 60) % 86400
  return string.format("%d:%02d 的資料", t // 3600, (t % 3600) // 60)
end


-- ================================================================ 螢幕鍵盤與輸入欄（任何 app 都能用，不只密碼）
-- 英文 QWERTY 四排：字母頁（Shift 單次、連按兩下＝大寫鎖定）、數字與符號頁（123）、第二頁符號（#+=），三頁加起來涵蓋 ASCII 可列印字元全部（空白、52 個英文字母、10 個數字、32 個符號）。
-- 鍵盤是一個「狀態」加兩個動作：weave.ui.keyboard() 做狀態（頁、Shift、剛按的鍵；規則都在這裡，沒有畫面，可以單獨測），ui:draw_keyboard(kb, x, y, w) 畫它並登記點擊區域。
-- 電子紙的打字（墨水屏上每一次刷新都要等面板）：一次按鍵只改狀態與文字，畫面交給 weave.defer——刷新進行中排隊的按鍵在同一輪全部處理完，才合併畫一次，一個字都不掉；
-- 重畫時只有真的變了的點才會被局部刷新（輸入欄、剛按的鍵與前一個被按的鍵），鍵盤其他地方不動。剛按的鍵反白一次，下一次重畫還原（kb.last）。
-- 用法：
--   local kb = weave.ui.keyboard()
--   kb.on_event = function(ev) ... end         -- ev.text（一個字元；空白也是）、ev.del、ev.done，或只有 ev.changed（Shift、換頁）；每個事件都帶 ev.key（鍵的 id）
--   -- 畫的時候：local h = ui:draw_keyboard(kb, 0, y, ui.W)   -- 回傳鍵盤的高度（U.KB_H）；ev 發生之後交給 weave.defer 重畫
local KB_GAP, KB_PITCH, KB_KEY_H = 4, 56, 50
local KB_SPECIAL_W, KB_DONE_W = 62, 100
U.KB_H = 4 * KB_PITCH
U.KB_DOUBLE_S = 0.5                 -- 連按兩下 Shift 的最長間隔（秒）

local function kb_chars(str)
  local out = {}
  for c in str:gmatch(".") do out[#out + 1] = { id = c, ch = c, kind = "char" } end
  return out
end

local function kb_row(...)          -- 把幾段（字串＝每個字元一顆鍵；有 kind 的表＝一顆特殊鍵；其他的表＝一串鍵）接成一排
  local row = {}
  for _, part in ipairs({ ... }) do
    if type(part) == "string" then
      for _, k in ipairs(kb_chars(part)) do row[#row + 1] = k end
    elseif part.kind then
      row[#row + 1] = part                                  -- 一顆特殊鍵
    else
      for _, k in ipairs(part) do row[#row + 1] = k end     -- 一串鍵
    end
  end
  return row
end

local function kb_pages(labels)
  local SHIFT = { id = "shift", kind = "shift", w = KB_SPECIAL_W }
  local DEL = { id = "del", kind = "del", label = labels.del, w = KB_SPECIAL_W }
  local SPACE = { id = " ", kind = "space", label = labels.space, w = "fill" }
  local DONE = { id = "done", kind = "done", label = labels.done, w = KB_DONE_W }
  local function page_key(to, label) return { id = "page_" .. to, kind = "page", to = to, label = label, w = KB_SPECIAL_W } end
  local function wide(str)         -- 第三排中間的標點：鍵寬一點（左右各一顆特殊鍵之間的空間平分）
    local row = kb_chars(str)
    for _, k in ipairs(row) do k.w = 64 end
    return row
  end
  return {
    abc = {
      kb_row("qwertyuiop"),
      kb_row("asdfghjkl"),
      kb_row(SHIFT, "zxcvbnm", DEL),
      kb_row(page_key("num", "123"), SPACE, DONE),
    },
    num = {
      kb_row("1234567890"),
      kb_row("-/:;()$&@\""),
      kb_row(page_key("sym", "#+="), wide(".,?!'"), DEL),
      kb_row(page_key("abc", "ABC"), SPACE, DONE),
    },
    sym = {
      kb_row("[]{}#%^*+="),
      kb_row("_\\|~<>`"),
      kb_row(page_key("num", "123"), wide(".,?!'"), DEL),
      kb_row(page_key("abc", "ABC"), SPACE, DONE),
    },
  }
end

-- 鍵盤的狀態。o.labels：特殊鍵的字（預設 刪除、空白、完成）。page：abc、num、sym；shift：false、"once"、"lock"；last：剛按的那顆鍵的 id（畫的時候反白一次，下一個事件換掉）。
function U.keyboard(o)
  o = o or {}
  local labels = o.labels or {}
  local kb = { page = "abc", shift = false, last = nil, geom = nil, shift_at = nil,
               labels = { del = labels.del or "刪除", space = labels.space or "空白", done = labels.done or "完成" } }
  kb.pages = kb_pages(kb.labels)

  -- 這一頁現在每顆鍵印的字（字母頁依 Shift 大小寫）
  function kb:text_of(k)
    if k.kind == "char" and self.page == "abc" and self.shift then return k.ch:upper() end
    return k.label or k.ch
  end

  -- 一顆鍵按下去：回事件表（見檔頭）；Shift 的單次／鎖定、換頁、剛按的鍵都在這裡記。t 是時間（秒，預設 weave.now()），只用在連按兩下 Shift。
  function kb:press(k, t)
    t = t or weave.now()
    local ev = { key = k.id }
    if k.kind == "char" then
      ev.text = self:text_of(k)
      if self.shift == "once" then self.shift = false ev.changed = true end
      self.last = k.id
    elseif k.kind == "space" then
      ev.text = " "
      self.last = k.id
    elseif k.kind == "del" then
      ev.del = true
      self.last = k.id
    elseif k.kind == "shift" then
      if self.shift == "once" and self.shift_at and t - self.shift_at <= U.KB_DOUBLE_S then self.shift = "lock"
      elseif self.shift == false then self.shift = "once"
      else self.shift = false end
      self.shift_at = t
      self.last = nil
      ev.changed = true
    elseif k.kind == "page" then
      self.page, self.shift, self.last = k.to, false, nil
      ev.changed = true
    elseif k.kind == "done" then
      ev.done = true
      self.last = nil
    end
    return ev
  end

  -- 每一排每顆鍵的位置（x、y 是鍵盤左上角、w 是鍵盤寬）：{ { { k = 鍵, x, y, w, h }, … 一排 }, … }。一般的鍵寬 (w - 9 個縫) / 10（480 寬＝44），特殊鍵固定寬，空白鍵填滿那一排，每一排置中。
  function kb:layout(x, y, w)
    local kw = (w - 9 * KB_GAP) // 10
    local rows = {}
    for r, row in ipairs(self.pages[self.page]) do
      local fixed, nfill, n = 0, 0, #row
      for _, k in ipairs(row) do
        if k.w == "fill" then nfill = nfill + 1 else fixed = fixed + (k.w or kw) end
      end
      local gaps = (n - 1) * KB_GAP
      local fill = nfill > 0 and (w - fixed - gaps - 4) // nfill or 0
      local total = fixed + gaps + fill * nfill
      local cx = x + (w - total) // 2
      local out = {}
      for _, k in ipairs(row) do
        local kwid = k.w == "fill" and fill or (k.w or kw)
        out[#out + 1] = { k = k, x = cx, y = y + (r - 1) * KB_PITCH, w = kwid, h = KB_KEY_H }
        cx = cx + kwid + KB_GAP
      end
      rows[#rows + 1] = out
    end
    return rows
  end

  -- 點在哪一顆鍵（用最近一次畫的位置，所以畫面還沒重畫之前連續的點擊也對得準）；縫算在鍵裡（每顆鍵的觸控範圍是整個格子，沒有死角）；沒有鍵回 nil
  function kb:hit(px, py)
    local g = self.geom
    if not g then return nil end
    local r = (py - g.y) // KB_PITCH + 1
    local rows = self:layout(g.x, g.y, g.w)
    if py < g.y or r < 1 or r > #rows then return nil end
    local pad = KB_GAP // 2
    for _, c in ipairs(rows[r]) do
      if px >= c.x - pad and px < c.x + c.w + pad then return c.k end
    end
    return nil
  end

  -- 一次輕點：找到鍵就 press，回事件；沒找到回 nil
  function kb:tap(px, py, t)
    local k = self:hit(px, py)
    if not k then return nil end
    return self:press(k, t)
  end
  return kb
end

-- 畫鍵盤：左上角 x, y、寬 w，回傳高度（U.KB_H）。一個點擊區域蓋住整個鍵盤，點到時呼叫 kb:tap、再呼叫 kb.on_event(ev)。
function U:draw_keyboard(kb, x, y, w)
  kb.geom = { x = x, y = y, w = w }
  for _, row in ipairs(kb:layout(x, y, w)) do
    for _, c in ipairs(row) do
      local k = c.k
      local label = kb:text_of(k)
      local px = (k.kind == "char") and 20 or 16
      local lit = kb.last == k.id and (k.kind == "char" or k.kind == "space" or k.kind == "del")
      local solid = lit or k.kind == "done" or (k.kind == "shift" and kb.shift ~= false)
      if k.kind == "shift" then label = kb.shift == "lock" and "CAPS" or "Shift" end
      if solid then
        self:rect(c.x, c.y, c.w, c.h, { filled = true, radius = 6 })
      else
        self:rect(c.x, c.y, c.w, c.h, { radius = 6 })
      end
      if k.kind == "done" then px = 20 end
      self:text(c.x + c.w // 2, c.y + (c.h - self:text_h(label, px)) // 2, label, px, { center = true, color = solid and "white" or "black" })
    end
  end
  self:hotspot(x, y, w, U.KB_H, "keyboard", function(_, px, py)
    local ev = kb:tap(px, py)
    if ev and kb.on_event then kb.on_event(ev) end
  end)
  return U.KB_H
end

-- 點（密碼欄用）：直徑 12 的實心圓，每個佔 16 點寬（兩邊各留 2 點）；n 個點排成一個遮罩（整排一次畫，不是 n 個元素）。同樣的 n 不重複做。
local dots_cache = {}
local function dots_mask(n)
  if dots_cache[n] then return dots_cache[n] end
  local art = circle_art(12, false)
  local out = {}
  for y = 1, 12 do
    local row = art[y]:gsub("#", "1")
    row = row:gsub("%.", "0")
    local s = "00" .. row .. "00"
    out[y] = string.rep(string.char(tonumber(s:sub(1, 8), 2), tonumber(s:sub(9, 16), 2)), n)
  end
  local m = { w = 16 * n, h = 12, bits = table.concat(out) }
  dots_cache[n] = m
  return m
end

-- 輸入欄（高 h，通常 52–56）：框、裡面的字。o.secret＝每個字畫成一個點（o.reveal＝改畫真正的字）；放不下就只留最後面的（打字的人看的是最後打的）。o.focus＝多一圈框（兩欄輪流輸入時標出現在是哪一欄）。
-- 回傳 true（點擊區域由呼叫端登記）。
function U:text_field(x, y, w, h, text, o)
  o = o or {}
  self:box(x, y, w, h)
  if o.focus then self:rect(x + 2, y + 2, w - 4, h - 4, { radius = 4 }) end
  local avail = w - 28
  if o.secret and not o.reveal then
    local n = #text
    local cap = avail // 16
    if n > cap then n = cap end
    if n > 0 then
      local m = dots_mask(n)
      self.els[#self.els + 1] = { kind = "mask", x = x + 14, y = y + (h - 12) // 2, w = m.w, h = m.h, color = "black", bits = m.bits }
    end
    return true
  end
  local shown = text
  local m = self:mask(shown, 28)
  while m and m.w > avail and #shown > 1 do                -- 只留放得下的最後一段（先照比例估一次，再一個字一個字退）
    local keep = math.max(1, math.floor(#shown * avail / m.w))
    if keep >= #shown then keep = #shown - 1 end
    shown = shown:sub(#shown - keep + 1)
    m = self:mask(shown, 28)
  end
  if m then self:text(x + 14, y + (h - m.h) // 2, shown, 28) end
  return true
end

-- 點選判定與翻頁器：和 weave.layout.hit／weave.layout.pager 同一份（nav.lua），用 weave.ui 的 app 不必為了它們載入整個 weave.layout
U.hit_test = nav.hit
U.pager = nav.pager

weave.ui = U
return U
