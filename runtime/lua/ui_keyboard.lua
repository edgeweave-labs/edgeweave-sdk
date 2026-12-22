-- weave.ui 的螢幕鍵盤與輸入欄（任何 app 都能用，不只密碼）。自己一個檔案：第一次用到 weave.ui 上這裡定義的名稱才載入（runtime/rt_core.c 的 LAZY_UI；加名稱要兩邊一起加，tests/test_rt_libraries.py 會比對）。
--
-- 英文 QWERTY 四排：字母頁（Shift 單次、連按兩下＝大寫鎖定）、數字與符號頁（123）、第二頁符號（#+=），三頁加起來涵蓋 ASCII 可列印字元全部（空白、52 個英文字母、10 個數字、32 個符號）。
-- 鍵盤是一個「狀態」加兩個動作：weave.ui.keyboard() 做狀態（頁、Shift、剛按的鍵；規則都在這裡，沒有畫面，可以單獨測），ui:draw_keyboard(kb, x, y, w) 畫它並登記點擊區域。
-- 電子紙的打字（墨水屏上每一次刷新都要等面板）：一次按鍵只改狀態與文字，畫面交給 weave.defer——刷新進行中排隊的按鍵在同一輪全部處理完，才合併畫一次，一個字都不掉；
-- 重畫時只有真的變了的點才會被局部刷新（輸入欄、剛按的鍵與前一個被按的鍵），鍵盤其他地方不動。剛按的鍵反白一次，下一次重畫還原（kb.last）。
-- 用法：
--   local kb = weave.ui.keyboard()
--   kb.on_event = function(ev) ... end         -- ev.text（一個字元；空白也是）、ev.del、ev.done，或只有 ev.changed（Shift、換頁）；每個事件都帶 ev.key（鍵的 id）
--   -- 畫的時候：local h = ui:draw_keyboard(kb, 0, y, ui.W)   -- 回傳鍵盤的高度（U.KB_H）；ev 發生之後交給 weave.defer 重畫
local weave = ...
local U = weave.ui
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
  local art = U.circle_art(12, false)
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
