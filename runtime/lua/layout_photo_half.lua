-- weave.layout 的「半照片＋資訊」整頁版面（大螢幕、白天相框、晚上 dashboard 共用一個畫面）：
--   photo_cards  照片 ＋ 一排／一疊卡片。edge="left"（預設）：左半照片、右半 2×2 大卡；edge="top"：上方照片條、下方一排卡。
--   photo_list   左半偏大的照片（約 3/5）＋ 右側直排清單（日期、再來每列一個項目）。
--   photo_hero   左半照片 ＋ 右側狀態摘要（一個大數字加幾列狀態），給 host 之類的「幾件事」畫面。
--   photo_overlay 整頁照片 ＋ 一個實心白底黑框的小浮窗（角落或底部窄條）：日期、今天預報、低電量小標；浮窗是獨立矩形，info.box 給確切位置，方便只刷新這一塊。
-- 規則（owner 2026-11-23）：字大（最小約 20 px）；顏色只有中性黑白加一個強調色（紅），強調色只給資料狀態
-- （level 是 warn／bad 才用，正常的就是黑字）；照片和資訊之間有一條黑色粗分界線；放不下的尾端項目丟掉，不縮到看不見。
-- 接在 layout_panels.lua 後面載入；文字由呼叫端給字串，版面自己決定字高（render 沒有就退回 ASCII）；時間不讀時鐘。
-- 卡片、清單項目的欄位沿用 home-panel／status board 現成的資料形狀：
--   卡片 { title, value, unit, level, word }（card_grid 同一份）；hero_list 的 { title, hero = { title, value, unit, level, word, lines }, rows = { { label, state, level } } }。
-- 照片先用 weave.layout.photo_half_area(spec, kind) 取得大小（kind 是 "cards_left"、"cards_top"、"list"、"hero"）再向 photo.library 要。
-- 螢幕太小（寬 < 640 或高 < 400）時退回 photo_full（照片滿版，右下角一條資訊列），info.degraded = "photo_full"。
local weave = ...
local L = weave.layout
local I = L._internal
local X = I.panels
local floor, max, min = math.floor, math.max, math.min

local function round(x) return floor(x + 0.5) end
local function clamp(v, lo, hi) return max(lo, min(hi, v)) end

local SPLIT = { cards_left = 0.5, list = 0.6, hero = 0.5 }     -- 左半照片佔寬度的比例（800 寬：400、480、400）
local TOP_RATIO = 0.54                                         -- 上方照片條佔高度的比例（480 高：259）

-- 版面的幾何：照片區、分界線、資訊區（panel：x0、y0、x1、y1，墨跡可用的範圍）
local function geometry(spec, kind, o)
  local W, H = spec.width, spec.height
  local s = min(W / 800, H / 480)
  local m = I.margin(spec)
  local sep = max(2, round(4 * s))
  local g = { s = s, m = m, sep = sep, kind = kind, fits = W >= 640 and H >= 400 }
  if not g.fits then return g end
  if kind == "cards_top" then
    local ph = clamp(round(o and o.photo_h or H * TOP_RATIO), 120, H - 160)
    g.photo = { x = 0, y = 0, w = W, h = ph }
    g.rule = { x = 0, y = ph, w = W, h = sep }
    g.panel = { x0 = m, y0 = ph + sep + max(8, round(14 * s)), x1 = W - m, y1 = H - max(8, round(m * 0.7)) }
  else
    local pw = round(W * ((o and o.split) or SPLIT[kind] or 0.5))
    g.photo = { x = 0, y = 0, w = pw, h = H }
    g.rule = { x = pw, y = 0, w = sep, h = H }
    g.panel = { x0 = pw + sep + max(10, round(18 * s)), y0 = m, x1 = W - m, y1 = H - m }
  end
  return g
end

function L.photo_half_area(spec, kind, o)
  if kind == "cards_left" or kind == "cards_top" or kind == "list" or kind == "hero" then
    local g = geometry(spec, kind, o)
    if g.fits then return g.photo end
  end
  return { x = 0, y = 0, w = spec.width, h = spec.height }
end

-- 共同的起手：畫照片、分界線；回傳畫家、幾何、有沒有真的照片。太小的螢幕回 nil（呼叫端退回 photo_full）
local function start(spec, kind, o)
  local g = geometry(spec, kind, o)
  if not g.fits then return nil, g end
  local P = X.new_painter(spec, o)
  local got = X.draw_photo(P, g.photo, o.image)
  local list = {}
  P.rect(list, g.rule.x, g.rule.y, g.rule.w, g.rule.h, P.fg, true)
  P.commit(list)
  P.accent = P.lc.bad
  return P, g, got
end

local function degrade(spec, o, texts)
  local info = o.info or {}
  if #info == 0 then for _, v in ipairs(texts) do if v then info[#info + 1] = v end end end
  local scene, i = L.photo_full(spec, { image = o.image, info = info, render = o.render })
  i.degraded = "photo_full"
  return scene, i
end

local function flagged(level) return level == "warn" or level == "bad" end

-- 數字加單位排成一串（可有好幾組），太寬就一起縮小；回傳 { { v, u, color }... }、總寬、最後的字高
local function fit_run(P, parts, vpx, maxw, gap, sepgap, upx_min)
  local fitted, total
  for _ = 1, 6 do
    fitted, total = {}, 0
    for i, p in ipairs(parts) do
      local v = P.fit(p.value, vpx, 100000)
      local u = p.unit and p.unit ~= "" and P.fit(p.unit, max(upx_min, vpx * 0.5), 100000) or nil
      if v then
        fitted[#fitted + 1] = { v = v, u = u, color = p.color }
        total = total + v.w + (u and (gap + u.w) or 0) + (#fitted > 1 and sepgap or 0)
      end
    end
    if total <= maxw or #fitted == 0 then break end
    vpx = vpx * maxw / total * 0.97
  end
  return fitted, total, vpx
end

local function draw_run(P, list, fitted, x, gap, sepgap, at)
  local cx = x
  for i, f in ipairs(fitted) do
    if i > 1 then cx = cx + sepgap end
    local box = P.put(list, f.v, f.color or P.fg, { x = cx, mid = at.mid, top = at.top })
    cx = box.x1
    if f.u then cx = P.put(list, f.u, f.color or P.fg, { x = cx + gap, bottom = box.y1 }).x1 end
  end
  return cx
end

-- ================================================================ A／C：照片＋卡片

-- 一張卡：標題、大數字加單位、底部一行狀態字（warn／bad 變成強調色塊，其他是黑字）
local function draw_card(P, list, x, y, w, h, c)
  local s = P.s
  local pad = max(8, round(h * 0.07))
  local iw = w - 2 * pad
  P.frame(list, x, y, w, h, max(2, round(2 * s)), true)
  local title = c.title and P.fit(c.title, clamp(h * 0.11, 20, 28), iw)
  local wpx = clamp(h * 0.115, 20, 26)
  local chip = flagged(c.level)
  local padx = round(wpx * 0.5)
  local word = c.word and c.word ~= "" and P.fit(c.word, wpx, iw - (chip and 2 * padx or 0)) or nil
  local chip_h = word and (word.h + 2 * max(4, round(wpx * 0.3))) or 0
  local gv = max(4, round(h * 0.03))
  local top_r = y + pad + (title and title.h or 0) + gv
  local bot_r = y + h - pad - (word and (chip_h + gv) or 0)
  local gap = max(3, round(h * 0.03))
  local fitted, _, vpx = fit_run(P, { { value = c.value, unit = c.unit } }, h * 0.36, iw, gap, 0, 20)
  if title then P.put(list, title, P.fg, { x = x + pad, top = y + pad }) end
  if fitted[1] then
    local mid = (top_r + bot_r) // 2
    draw_run(P, list, fitted, x + pad, gap, 0, { mid = mid })
  end
  if word then
    local top = y + h - pad - chip_h
    if chip then
      local cw = word.w + 2 * padx
      P.rect(list, x + pad, top, cw, chip_h, P.accent, true, P.radius())
      P.put(list, word, P.on(P.accent), { cx = x + pad + cw // 2, mid = top + chip_h // 2 })
    else
      P.put(list, word, P.fg, { x = x + pad, mid = top + chip_h // 2 })
    end
  end
end

-- opts：image（大小等於 photo_half_area）、cards（{ title, value, unit, level, word }…）、edge（"left"｜"top"）、cols（預設：left 兩欄、top 全排一列）、photo_h、split、render
function L.photo_cards(spec, o)
  o = o or {}
  local edge = o.edge == "top" and "top" or "left"
  local kind = edge == "top" and "cards_top" or "cards_left"
  local cards = o.cards or {}
  local P, g, got = start(spec, kind, o)
  if not P then return degrade(spec, o, { cards[1] and cards[1].value, cards[2] and cards[2].value }) end
  local cols = o.cols or (edge == "top" and clamp(#cards, 1, 4) or 2)
  local gap = max(6, round(12 * g.s))
  local pw, ph = g.panel.x1 - g.panel.x0, g.panel.y1 - g.panel.y0
  local rows_max = max(1, (ph + gap) // (max(56, round(120 * g.s)) + gap))      -- 每張卡不低於約 120 px 高，卡多了就丟尾端
  local rows = clamp(math.ceil(#cards / cols), 1, rows_max)
  local cw = (pw - (cols - 1) * gap) // cols
  local ch = (ph - (rows - 1) * gap) // rows
  local shown = 0
  for i, c in ipairs(cards) do
    if i > cols * rows then break end
    local x = g.panel.x0 + ((i - 1) % cols) * (cw + gap)
    local y = g.panel.y0 + ((i - 1) // cols) * (ch + gap)
    local list = {}
    draw_card(P, list, x, y, cw, ch, c)
    if not P.commit(list) then break end
    shown = i
  end
  return P.scene(), { shown = shown, cols = cols, rows = rows, photo = got and "image" or "placeholder" }
end

function L.photo_cards_capacity(spec, o)
  o = o or {}
  local cards = {}
  for i = 1, 8 do cards[i] = { title = "00", value = "00", unit = "00", level = "bad", word = "00" } end
  local _, info = L.photo_cards(spec, { render = o.render, edge = o.edge, cards = cards })
  return info.shown
end

-- ================================================================ B：照片＋直排清單

-- 清單的一列：小標籤、大數字加單位（可有第二組，例如室溫和濕度）、右邊一個黑字說明。
-- 列的欄位：{ label, value, unit, level, value2, unit2, level2, word }；level／level2 是 warn／bad 時那組數字變強調色。
local function list_rows(P, o, g, f)
  local s = P.s * f
  local W = g.panel.x1 - g.panel.x0
  local out = {}
  local gap, sepgap = max(3, round(5 * s)), max(8, round(16 * s))
  for _, r in ipairs(o.rows or {}) do
    local label = r.label and P.fit(r.label, max(20, 22 * s), W)
    local parts = { { value = r.value, unit = r.unit, color = flagged(r.level) and P.accent or nil } }
    if r.value2 then parts[2] = { value = r.value2, unit = r.unit2, color = flagged(r.level2) and P.accent or nil } end
    local word = r.word and P.fit(r.word, max(20, 24 * s), W)
    local run_w = W - (word and (word.w + sepgap) or 0)
    local fitted, _, vpx = fit_run(P, parts, 42 * s, run_w, gap, sepgap, 20)
    if #fitted > 0 then
      local vh = 0
      for _, p in ipairs(fitted) do vh = max(vh, p.v.h) end
      out[#out + 1] = { label = label, fitted = fitted, word = word, vh = vh, gap = gap, sepgap = sepgap,
                        h = (label and (label.h + max(4, round(6 * s))) or 0) + vh }
    end
  end
  return out, s
end

function L.photo_list(spec, o)
  o = o or {}
  local P, g, got = start(spec, "list", o)
  if not P then return degrade(spec, o, { o.rows and o.rows[1] and o.rows[1].value, o.date }) end
  local x0, x1, y0, y1 = g.panel.x0, g.panel.x1, g.panel.y0, g.panel.y1
  local W, avail = x1 - x0, y1 - y0
  local best
  for _, f in ipairs({ 1, 0.92, 0.85, 0.78 }) do
    local s = P.s * f
    local date = o.date and P.fit(o.date, 46 * s, W)
    local wk = o.weekday and P.fit(o.weekday, max(20, 26 * s), W)
    local rows = list_rows(P, o, g, f)
    local hh = (date and date.h or 0) + (wk and (wk.h + max(4, round(8 * s))) or 0)
    local rule_t, pad = max(2, round(2 * P.s)), max(6, round(10 * s))
    local function total(n)
      local t = hh + (hh > 0 and (rule_t + 2 * pad) or 0)
      for i = 1, n do
        t = t + rows[i].h + (i < n and (2 * pad + rule_t) or 0)
      end
      return t
    end
    local n = #rows
    best = { date = date, wk = wk, rows = rows, hh = hh, rule_t = rule_t, pad = pad, s = s, n = n }
    while best.n > 0 and total(best.n) > avail do best.n = best.n - 1 end
    best.total = total
    if best.n == #rows then break end
  end
  local n = best.n
  local used = best.total(n)
  -- 有多的空間就平均加在分隔線上下（每邊最多再加一點）
  local seps = n + (best.hh > 0 and 1 or 0) - (n > 0 and 0 or 1)
  local extra = seps > 0 and clamp((avail - used) // (2 * max(1, seps)), 0, round(12 * best.s)) or 0
  local y = y0
  local list = {}
  if best.hh > 0 then
    if best.date then P.put(list, best.date, P.fg, { x = x0, top = y }); y = y + best.date.h end
    if best.wk then y = y + max(4, round(8 * best.s)); P.put(list, best.wk, P.fg, { x = x0, top = y }); y = y + best.wk.h end
    y = y + best.pad + extra
    P.rule(list, x0, y, W, best.rule_t)
    y = y + best.rule_t + best.pad + extra
  end
  local shown = 0
  for i = 1, n do
    local r = best.rows[i]
    local ry = y
    if r.label then
      local box = P.put(list, r.label, P.fg, { x = x0, top = ry })
      ry = box.y1 + max(4, round(6 * best.s))
    end
    local by_mid = ry + r.vh // 2
    draw_run(P, list, r.fitted, x0, r.gap, r.sepgap, { mid = by_mid })
    if r.word then P.put(list, r.word, P.fg, { right = x1, bottom = ry + r.vh }) end
    y = ry + r.vh
    if i < n then
      y = y + best.pad + extra
      P.rule(list, x0, y, W, best.rule_t)
      y = y + best.rule_t + best.pad + extra
    end
    shown = shown + 1
  end
  if not P.commit(list) then shown = 0 end
  return P.scene(), { shown = shown, photo = got and "image" or "placeholder" }
end

function L.photo_list_capacity(spec, o)
  o = o or {}
  local rows = {}
  for i = 1, 8 do rows[i] = { label = "00", value = "00", unit = "00", word = "00" } end
  local _, info = L.photo_list(spec, { render = o.render, date = "00", weekday = "00", rows = rows })
  return info.shown
end

-- ================================================================ D：照片＋狀態摘要

-- opts：image、title（例如「host 現況」）、hero = { title, value, unit, level, word, lines }、rows = { { label, state, level } }、render
-- hero.level 是 warn／bad 時，主標題（hero.word 或 hero.title）畫成強調色塊；列的 level 是 warn／bad 時，前面的點和狀態字是強調色。
function L.photo_hero(spec, o)
  o = o or {}
  local hero = o.hero or {}
  local P, g, got = start(spec, "hero", o)
  if not P then return degrade(spec, o, { hero.value, o.title }) end
  local x0, x1, y0, y1 = g.panel.x0, g.panel.x1, g.panel.y0, g.panel.y1
  local W, avail = x1 - x0, y1 - y0
  local best
  for _, f in ipairs({ 1, 0.92, 0.85, 0.78 }) do
    local s = P.s * f
    local gl = max(4, round(8 * s))
    local title = o.title and P.fit(o.title, max(20, 26 * s), W)
    local ht = hero.title and P.fit(hero.word or hero.title, max(20, 28 * s), W)
    local chip = flagged(hero.level)
    local padx = round(14 * s)
    local chip_h = ht and (ht.h + 2 * max(4, round(8 * s))) or 0
    local fitted, _, vpx = fit_run(P, { { value = hero.value, unit = hero.unit } }, 120 * s, W, max(4, round(8 * s)), 0, max(20, 36 * s))
    local vh = fitted[1] and fitted[1].v.h or 0
    local lines = {}
    for _, l in ipairs(hero.lines or {}) do
      local it = P.fit(l, max(20, 22 * s), W)
      if it then lines[#lines + 1] = it end
    end
    local rule_t, pad = max(2, round(2 * P.s)), max(6, round(12 * s))
    local rows = {}
    for _, r in ipairs(o.rows or {}) do
      local lab = P.fit(r.label, max(20, 24 * s), W)
      local st = P.fit(r.state, max(20, 26 * s), W - (lab and lab.w or 0) - round(20 * s))
      if lab then rows[#rows + 1] = { lab = lab, st = st, level = r.level } end
    end
    local row_h = max(round(40 * s), 20 + round(16 * s))
    local head_h = (title and (title.h + pad) or 0)
    local hero_h = (ht and (chip_h + gl) or 0) + vh
    for _, l in ipairs(lines) do hero_h = hero_h + gl + l.h end
    local function total(n)
      return head_h + (title and (rule_t + pad) or 0) + hero_h + (n > 0 and (pad + rule_t + pad + n * row_h) or 0)
    end
    local n = #rows
    best = { title = title, ht = ht, chip = chip, padx = padx, chip_h = chip_h, fitted = fitted, vh = vh, lines = lines, rows = rows,
             rule_t = rule_t, pad = pad, gl = gl, row_h = row_h, s = s, n = n, total = total }
    while best.n > 0 and total(best.n) > avail do best.n = best.n - 1 end
    if best.n == #rows then break end
  end
  local b = best
  local list = {}
  local used = b.total(b.n)
  local extra = clamp((avail - used) // 5, 0, round(14 * b.s))
  local y = y0
  if b.title then
    local box = P.put(list, b.title, P.fg, { x = x0, top = y })
    y = box.y1 + b.pad + extra
    P.rule(list, x0, y, W, b.rule_t)
    y = y + b.rule_t + b.pad
  end
  if b.ht then
    local cw = b.ht.w + (b.chip and 2 * b.padx or 0)
    if b.chip then
      P.rect(list, x0, y, cw, b.chip_h, P.accent, true, P.radius())
      P.put(list, b.ht, P.on(P.accent), { cx = x0 + cw // 2, mid = y + b.chip_h // 2 })
    else
      P.put(list, b.ht, P.fg, { x = x0, mid = y + b.chip_h // 2 })
    end
    y = y + b.chip_h + b.gl + extra
  end
  if b.fitted[1] then
    draw_run(P, list, b.fitted, x0, max(4, round(8 * b.s)), 0, { top = y })
    y = y + b.vh
  end
  for _, l in ipairs(b.lines) do
    y = y + b.gl
    P.put(list, l, P.fg, { x = x0, top = y })
    y = y + l.h
  end
  local shown = 0
  if b.n > 0 then
    y = y + b.pad + extra
    P.rule(list, x0, y, W, b.rule_t)
    y = y + b.rule_t + b.pad
    local dot = max(10, round(14 * b.s))
    for i = 1, b.n do
      local r = b.rows[i]
      local mid = y + b.row_h // 2
      local bad = flagged(r.level)
      local color = bad and P.accent or P.fg
      P.dot(list, x0, mid - dot // 2, dot, color, r.level ~= nil and r.level ~= "unknown")
      P.put(list, r.lab, P.fg, { x = x0 + dot + max(8, round(12 * b.s)), mid = mid })
      if r.st then P.put(list, r.st, color, { right = x1, mid = mid }) end
      y = y + b.row_h
      shown = shown + 1
    end
  end
  if not P.commit(list) then shown = 0 end
  return P.scene(), { shown = shown, photo = got and "image" or "placeholder" }
end

function L.photo_hero_capacity(spec, o)
  o = o or {}
  local rows = {}
  for i = 1, 8 do rows[i] = { label = "00", state = "00", level = "ok" } end
  local _, info = L.photo_hero(spec, { render = o.render, title = "00", hero = { title = "00", value = "0", unit = "0", level = "ok", lines = { "00" } }, rows = rows })
  return info.shown
end

-- ================================================================ 整頁照片＋資訊小浮窗

-- 浮窗的位置（corner）與預設大小（800×480 基準，其他尺寸照比例）；"bottom" 是貼底、貼左右的窄條
local OVERLAY = {
  br = { w = 230, h = 120, stack = true },       -- 右下角
  tl = { w = 260, h = 140, stack = true },       -- 左上角
  bottom = { w = 0, h = 56, stack = false },     -- 底部窄條（w = 0：整個螢幕寬）
}

-- 浮窗的確切位置（呼叫端想只刷新這一塊時用）；螢幕太小回 nil
function L.photo_overlay_box(spec, corner, o)
  local d = OVERLAY[corner]
  if not d or spec.width < 640 or spec.height < 400 then return nil end
  local s = min(spec.width / 800, spec.height / 480)
  local edge = max(8, round(16 * s))
  local w = (o and o.box_w) or (d.w == 0 and spec.width or round(d.w * s))
  local h = (o and o.box_h) or round(d.h * s)
  if corner == "br" then return { x = spec.width - edge - w, y = spec.height - edge - h, w = w, h = h } end
  if corner == "tl" then return { x = edge, y = edge, w = w, h = h } end
  return { x = (spec.width - w) // 2, y = spec.height - h, w = w, h = h }
end

-- 把一串 { str, px, color } 排成一行（底緣對齊），太寬就一起縮小字（下限 20 px）；回傳 { items, w, h }
local function fit_row(P, parts, maxw, gap, strict)
  local f, row = 1, nil
  for _ = 1, 6 do
    local items, total, h = {}, 0, 0
    for _, p in ipairs(parts) do
      local it = p.str and P.fit(p.str, max(p.min or 20, p.px * f), strict and 100000 or maxw)
      if it then
        items[#items + 1] = { it = it, color = p.color, gap = p.gap or gap, glue = p.glue }
        total = total + it.w + (#items > 1 and (p.gap or gap) or 0)
        h = max(h, it.h)
      end
    end
    row = { items = items, w = total, h = h, over = total > maxw }
    if total <= maxw or f < 0.55 then break end
    f = f * maxw / total * 0.97
  end
  return row
end

local function draw_row(P, list, row, x, bottom)
  local cx = x
  for i, e in ipairs(row.items) do
    if i > 1 then cx = cx + e.gap end
    cx = P.put(list, e.it, e.color or P.fg, { x = cx, bottom = bottom }).x1
  end
end

-- 浮窗的內容（每個欄位都由呼叫端給字串，沒給就不畫）。E1002 是慢刷螢幕，只放幾小時到一天內都成立的東西，所以沒有時鐘、沒有「現在」的溫度：
--   date（"11月23日"）、weekday（"星期一"）、cond（今天預報的狀況，"多雲"）、high／low（今天預報的高低溫，"26°"、"19°"）、
--   rain（今天預報的雨量，"降雨 4 mm"，沒雨就不給）、alert（"電量 15%"，低電量才給，紅色小標）
-- 排法：stack（角落）＝日期列、天氣列、其他列（rain、alert）上下排；bar（底部窄條）＝全部排成一行，用細直線隔開。
local function overlay_groups(P, o, big, small, no_rain)
  local dg = { { str = o.date, px = big * 0.62 }, { str = o.weekday, px = small, gap = max(6, round(8 * P.s)) } }
  local wg = { { str = o.cond, px = small * 1.1 }, { str = o.high, px = big, min = 28, gap = max(8, round(10 * P.s)) },
               { str = o.low and ("/" .. o.low), px = big * 0.62, min = 20, gap = max(2, round(3 * P.s)) } }
  local xg = {}
  if o.rain and not no_rain then xg[#xg + 1] = { str = o.rain, px = small } end
  return dg, wg, xg
end

-- opts：image（大小等於 photo_area(spec,"full")）、corner（"br"｜"tl"｜"bottom"）、上面那些內容欄位、box_w／box_h（改浮窗大小）、render
-- info.box ＝ 浮窗的實心矩形 { x, y, w, h }（白底＋黑框，整塊蓋住照片，抖動點透不進來）；浮窗大小固定，內容有沒有那一行都不變。
function L.photo_overlay(spec, o)
  o = o or {}
  local corner = OVERLAY[o.corner] and o.corner or "br"
  local box = L.photo_overlay_box(spec, corner, o)
  if not box then
    return degrade(spec, o, { o.high, o.date })
  end
  local P = X.new_painter(spec, o)
  local got = X.draw_photo(P, L.photo_area(spec, "full"), o.image)
  P.accent = P.lc.bad
  local d, s = OVERLAY[corner], P.s
  local list = {}
  local line = max(2, round(3 * s))
  -- 實心：外層黑、內層白，兩個矩形都在 box 內（貼著螢幕邊的窄條不做圓角，免得角落露出照片）
  local r = corner == "bottom" and 0 or P.radius()
  P.rect(list, box.x, box.y, box.w, box.h, P.fg, true, r)
  P.rect(list, box.x + line, box.y + line, box.w - 2 * line, box.h - 2 * line, P.bg, true, max(0, r - line))
  local pad = max(6, round(9 * s))
  local ix, iy, iw, ih = box.x + line + pad, box.y + line + pad, box.w - 2 * (line + pad), box.h - 2 * (line + pad)
  local gap = max(3, round(6 * s))
  local chip
  if o.alert then
    local it = P.fit(o.alert, max(20, 20 * s), 100000)
    if it and it.w > iw then it = nil end
    if it then chip = { it = it, padx = max(6, round(8 * s)), h = it.h + 2 * max(3, round(4 * s)) } end
  end
  local function draw_chip(x_right, mid)
    local cw = chip.it.w + 2 * chip.padx
    P.rect(list, x_right - cw, mid - chip.h // 2, cw, chip.h, P.accent, true, P.radius())
    P.put(list, chip.it, P.on(P.accent), { cx = x_right - cw // 2, mid = mid })
    return cw
  end

  if d.stack then
    local big = corner == "tl" and 54 * s or 42 * s
    local small = 22 * s
    local dg, wg, xg = overlay_groups(P, o, big, small)
    local rows = { fit_row(P, dg, iw, gap), fit_row(P, wg, iw, gap) }
    local extra = fit_row(P, xg, chip and (iw - chip.it.w - 2 * chip.padx - gap) or iw, gap, true)
    if extra.over then extra = { items = {}, w = 0, h = 0 } end        -- 放不下 20 px 的小字就丟（紅色小標優先）
    if #extra.items > 0 or chip then rows[3] = extra end
    if chip then rows[3].h = max(rows[3].h, chip.h) end
    local function total(sp)
      local t = 0
      for i, r in ipairs(rows) do t = t + r.h + (i > 1 and sp or 0) end
      return t
    end
    while total(gap) > ih and #rows > 2 do rows[#rows] = nil chip = nil end
    local sp = gap + (#rows > 1 and clamp((ih - total(gap)) // (#rows - 1), 0, gap) or 0)
    local y = iy + max(0, (ih - total(sp)) // 2)
    for i, r in ipairs(rows) do
      draw_row(P, list, r, ix, y + r.h)
      if i == 3 and chip then draw_chip(ix + iw, y + r.h // 2) end
      y = y + r.h + sp
    end
  else
    local big, small = 38 * s, 24 * s
    local sepgap = max(14, round(20 * s))
    local avail = iw - (chip and (chip.it.w + 2 * chip.padx + sepgap) or 0)
    local function width(groups)
      local t = 0
      for i, r in ipairs(groups) do t = t + r.w + (i > 1 and (2 * sepgap + max(2, round(2 * s))) or 0) end
      return t
    end
    local groups
    for _, no_rain in ipairs({ false, true }) do          -- 太寬時先丟雨量
      local dg2, wg2, xg2 = overlay_groups(P, o, big, small, no_rain)
      groups = { fit_row(P, dg2, avail, gap), fit_row(P, wg2, avail, gap) }
      local ex = fit_row(P, xg2, avail, gap, true)
      if ex and #ex.items > 0 and not ex.over then groups[3] = ex end
      if width(groups) <= avail then break end
    end
    while width(groups) > avail and #groups > 2 do groups[#groups] = nil end
    local mid = box.y + box.h // 2
    local x = ix
    for i, r in ipairs(groups) do
      if i > 1 then
        x = x + sepgap
        local sh = max(24, round(box.h * 0.5))
        P.rect(list, x, mid - sh // 2, max(2, round(2 * s)), sh, P.fg, true)
        x = x + max(2, round(2 * s)) + sepgap
      end
      draw_row(P, list, r, x, mid + r.h // 2)
      x = x + r.w
    end
    if chip then draw_chip(ix + iw, mid) end
  end
  local ok = P.commit(list)
  return P.scene(), { shown = ok and 1 or 0, photo = got and "image" or "placeholder", box = box }
end
