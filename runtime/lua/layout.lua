-- weave.layout：依螢幕規格（spec）排出合法場景。純 Lua、不碰任何板子名稱或寫死的尺寸。
-- 度量表（各字級的字寬字高）由 Hub 在 init 時給，來源是渲染器本身。
local weave = ...
local L = {}

local function has(spec, color)
  for _, c in ipairs(spec.palette) do
    if c == color then return true end
  end
  return false
end

-- 背景、前景、強調色。四色螢幕沒有 blue，所以強調色是 red；彩色螢幕用 blue。
local function colors(spec)
  local bg = has(spec, "white") and "white" or spec.palette[1]
  local fg
  if has(spec, "black") and bg ~= "black" then
    fg = "black"
  else
    for _, c in ipairs(spec.palette) do
      if c ~= bg then fg = c break end
    end
  end
  fg = fg or bg
  local accent = (has(spec, "blue") and "blue") or (has(spec, "red") and "red") or fg
  return bg, fg, accent
end

-- 配色主題：app 要自己配色（不走下面現成的排版函式）時用這個，不要自己判斷螢幕種類。
-- spec.emissive 是 true（LCD／OLED 自己發光，白底刺眼）而且 palette 有黑有白 → 深色：黑底、白字、灰色當次要色；
-- 否則（電子紙等反射式、沒寫 emissive 的舊節點、palette 湊不出深色）→ 和 colors() 一樣的白底黑字，次要色就是前景色。
-- 回傳 { dark, bg, fg, dim, accent }：bg 底色；fg 主要文字與主要框線；dim 次要文字／框線（時鐘、狀態列、未選取的框）；
-- accent 強調色（藍，沒有就紅，再沒有就 fg）。選取（反白）用 dim 當底、bg 當字：淺色主題 dim 就是 fg（黑底白字），
-- 深色主題是灰底黑字——發光螢幕上不要出現一大塊白。
function L.theme(spec)
  local bg, fg, accent = colors(spec)
  local dark = spec.emissive == true and has(spec, "black") and has(spec, "white")
  if dark then bg, fg = "black", "white" end
  local dim = fg
  if dark and has(spec, "gray") then dim = "gray" end
  return { dark = dark, bg = bg, fg = fg, dim = dim, accent = accent }
end

local function margin(spec)
  return math.max(2, math.min(spec.width, spec.height) // 20)
end

-- 這個螢幕可用的字級，由大到小
local function tier_list(spec)
  local out = {}
  for _, name in ipairs(spec.font_tiers) do
    local m = weave.metrics[name]
    if m then out[#out + 1] = { name = name, w = m.w, h = m.h } end
  end
  table.sort(out, function(a, b) return a.h > b.h end)
  return out
end

local function largest_fit(tiers, fits)
  for _, t in ipairs(tiers) do
    if fits(t) then return t end
  end
  return nil
end

-- 向 raster.text 要標題遮罩時該用的大小
function L.title_size(spec)
  local m = margin(spec)
  local px = math.max(12, math.min(32, spec.height // 9))
  return { px = px, max_width = spec.width - 2 * m }
end

local function mask_ok(spec, mask, max_w)
  if type(mask) ~= "table" or type(mask.bits) ~= "string" then return false end
  if mask.w > max_w then return false end
  return #mask.bits <= spec.max_mask_bytes
end

-- 標題＋大數字＋單位（＋頁尾）
-- opts: title（英文字串）、title_mask（{w,h,bits}，優先使用，放不下就退回 title）、
--       value、unit、footer
function L.big_number(spec, o)
  local W, H = spec.width, spec.height
  local m = margin(spec)
  local gap = math.max(2, m // 2)
  local bg, fg, accent = colors(spec)
  local tiers = tier_list(spec)
  local smallest = tiers[#tiers]
  local els = {}
  local y = m

  -- 標題
  local title_h = 0
  if o.title_mask and mask_ok(spec, o.title_mask, W - 2 * m) then
    local mk = o.title_mask
    els[#els + 1] = { kind = "mask", x = (W - mk.w) // 2, y = y, w = mk.w, h = mk.h, color = fg, bits = mk.bits }
    title_h = mk.h
  elseif o.title then
    local n = #o.title
    local t = largest_fit(tiers, function(t) return t.h <= H // 6 and n * t.w <= W - 2 * m end)
        or largest_fit(tiers, function(t) return n * t.w <= W - 2 * m end) or smallest
    els[#els + 1] = { kind = "text", x = (W - n * t.w) // 2, y = y, text = o.title, tier = t.name, color = fg }
    title_h = t.h
  end
  y = y + title_h

  -- 標題下的強調線（螢幕夠高才畫）
  if title_h > 0 and H >= 100 then
    y = y + gap
    local bar = math.max(1, H // 100)
    els[#els + 1] = { kind = "rect", x = m, y = y, w = W - 2 * m, h = bar, color = accent, filled = true }
    y = y + bar
  end
  local top = y + gap

  -- 頁尾
  local bottom = H - m
  if o.footer then
    local n = #o.footer
    els[#els + 1] = { kind = "text", x = (W - n * smallest.w) // 2, y = H - m - smallest.h, text = o.footer,
      tier = smallest.name, color = fg }
    bottom = H - m - smallest.h - gap
  end

  -- 大數字：找最大的字級，使「數字＋單位」放得進寬度、數字放得進高度
  local s
  if type(o.value) == "number" then s = string.format("%.1f", o.value) else s = tostring(o.value or "--") end
  local unit = o.unit or ""
  local avail = bottom - top
  local pick, upick
  for i, t in ipairs(tiers) do
    local u = tiers[i + 1] or t
    local w = #s * t.w + (#unit > 0 and (gap + #unit * u.w) or 0)
    if w <= W - 2 * m and t.h <= avail then pick, upick = t, u break end
  end
  if not pick then pick, upick = smallest, smallest end   -- 放不下就用最小的；交給 validator 判定
  local total = #s * pick.w + (#unit > 0 and (gap + #unit * upick.w) or 0)
  local x = (W - total) // 2
  local vy = top + math.max(0, (avail - pick.h) // 2)
  els[#els + 1] = { kind = "text", x = x, y = vy, text = s, tier = pick.name, color = accent }
  if #unit > 0 then
    els[#els + 1] = { kind = "text", x = x + #s * pick.w + gap, y = vy + pick.h - upick.h, text = unit,
      tier = upick.name, color = fg }
  end
  return { background = bg, elements = els }
end

-- ================================================================ 橫條清單

-- 每個層級（ok／warn／bad／unknown）用的顏色，只取螢幕 palette 裡有的：
-- ok＝綠（沒有綠就用前景色）、warn＝黃、bad＝紅、unknown＝前景色（空框）。
local function level_colors(spec)
  local bg, fg = colors(spec)
  local function pick(name)
    return (has(spec, name) and name ~= bg) and name or fg
  end
  return { ok = pick("green"), warn = pick("yellow"), bad = pick("red"), unknown = fg }, bg, fg
end

local function bl_margin(spec)
  return math.max(2, math.min(spec.width, spec.height) // 50)
end

-- 標題列是否畫（太矮的螢幕不畫）
local function has_header(spec)
  return spec.height >= 100
end

-- 大字（約螢幕高的 1/8 以內最大的字級）與小字（最小的字級）
local function mid_small(spec)
  local tiers = tier_list(spec)
  local small = tiers[#tiers]
  local mid
  for _, t in ipairs(tiers) do
    if t.h * 8 <= spec.height then mid = t break end
  end
  return mid or small, small
end

-- 向 raster.text 要標題列遮罩時該用的大小（比 title_size 小，標題列只佔一行）
function L.header_size(spec)
  local m = bl_margin(spec)
  return { px = math.max(10, math.min(20, spec.height // 12)), max_width = spec.width - 2 * m }
end

local function header_total(hh)
  return hh + 2 + 2 + 3      -- 標題列＋間距＋分隔線＋下方留白
end

-- 三種列的樣式，由高到低：tall（兩行：標籤與數字大、條與說明在下）、compact（標籤與說明疊在左邊、條在中間、數字在右）、
-- mini（一行小字）。row_h 是一列需要的高度，fits 檢查寬度夠不夠。
local function make_styles(spec, mid, small, m, gap, rows)
  local W = spec.width
  local avail_w = W - 2 * m
  local maxlabel, maxvalue, maxdetail, anysoon = 0, 0, 0, false
  for _, r in ipairs(rows) do
    maxlabel = math.max(maxlabel, #(r.label or ""))
    maxvalue = math.max(maxvalue, #(r.value_text or ""))
    maxdetail = math.max(maxdetail, #(r.detail or ""))
    if r.soon then anysoon = true end
  end
  -- mini 沒有 detail 欄：soon 的列在數字後面多一個 !（例如 66%!、X!），所以 mini 驗寬度時要多留一個字
  local maxvalue_mini = maxvalue + (anysoon and 1 or 0)
  return {
    { name = "tall", h = mid.h + 3 + small.h,
      ok = function()
        return maxlabel * mid.w + gap + maxvalue * mid.w <= avail_w
            and avail_w - maxdetail * small.w - gap >= 40
      end },
    { name = "compact", h = mid.h + 8,
      ok = function()
        return avail_w - math.max(maxlabel, maxdetail) * small.w - maxvalue * mid.w - 2 * gap >= 30
      end },
    { name = "mini", h = small.h + 2,
      ok = function()
        return avail_w - maxlabel * small.w - maxvalue_mini * small.w - 2 * gap >= 16
      end },
  }
end

-- 標題列：左 title／title_mask，右 right／right_mask（遮罩優先；放不下就退回文字），下面一條分隔線。
-- 太矮的螢幕或沒有任何標題內容就不畫。回傳標題列之後的 y。
local function header(spec, o, els, m, gap, fg, mid, small, y)
  local W, H = spec.width, spec.height
  if not (has_header(spec) and (o.title or o.title_mask or o.right or o.right_mask)) then return y end
  local function item(mask, txt)
    if mask and mask_ok(spec, mask, W - 2 * m) then return { w = mask.w, h = mask.h, mask = mask } end
    if txt then return { w = #txt * small.w, h = small.h, text = txt, tier = small } end
  end
  local right = item(o.right_mask, o.right)
  local room = W - 2 * m - (right and (right.w + gap) or 0)
  local left = item(o.title_mask, nil)
  if left and left.w > room then left = nil end
  if not left and o.title then
    local t = (#o.title * mid.w <= room) and mid or small
    left = { w = #o.title * t.w, h = t.h, text = o.title, tier = t }
  end
  local hh = math.max(left and left.h or 0, right and right.h or 0)
  local function put(it, x, yy)
    if it.mask then
      els[#els + 1] = { kind = "mask", x = x, y = yy, w = it.mask.w, h = it.mask.h, color = fg, bits = it.mask.bits }
    else
      els[#els + 1] = { kind = "text", x = x, y = yy, text = it.text, tier = it.tier.name, color = fg }
    end
  end
  if left then put(left, m, y + hh - left.h) end
  if right then put(right, W - m - right.w, y + hh - right.h) end
  y = y + hh + 2
  local bar = H >= 160 and 2 or 1
  els[#els + 1] = { kind = "rect", x = m, y = y, w = W - 2 * m, h = bar, color = fg, filled = true }
  return y + bar + 3
end

-- 這個螢幕最多放得下幾列「看得清楚」的橫條（用 compact；放不下才用 mini）。
-- opts.label_chars（預設 9）、opts.value_chars（預設 4，例如 "100%"）是最長的字數；只給規格不給列數時是保守估計。
-- 有實際列數時多給 opts.rows（列數）、opts.detail_chars（說明最長字數）：照 bar_list 選樣式的同一套規則
--（tall→compact→mini，寬度夠而且全部列放得下才選），回傳版面實際會畫出的列數；真的太多就跟 bar_list 一樣用 mini 硬塞。
function L.bar_list_capacity(spec, o)
  o = o or {}
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local mid, small = mid_small(spec)
  local probe = { { label = string.rep("X", o.label_chars or 9), value_text = string.rep("9", o.value_chars or 4),
                    detail = string.rep("D", o.detail_chars or 0) } }
  local styles = make_styles(spec, mid, small, m, gap, probe)
  local top = has_header(spec) and (m + header_total(mid.h)) or m
  local avail = spec.height - top - m
  if o.rows == nil then
    local st = styles[2].ok() and styles[2] or styles[3]
    local per_row = (st.name == "mini") and 4 or 5
    return math.max(1, math.min(avail // st.h, (spec.max_elements - 3) // per_row))
  end
  for _, st in ipairs(styles) do
    if st.ok() and o.rows * st.h <= avail then
      local per_row = (st.name == "mini") and 4 or 5
      return math.max(1, math.min(o.rows, avail // st.h, (spec.max_elements - 3) // per_row))
    end
  end
  return math.max(1, math.min(o.rows, avail // styles[3].h, (spec.max_elements - 3) // 4))
end

-- 橫條清單：標題列＋每列一個「標籤、百分比條、數字、說明」。
-- opts:
--   title / title_mask、right / right_mask：標題列左右兩邊（文字或 raster.text 遮罩 {w,h,bits}；遮罩優先）
--   rows：{ { label =, value = 0..100 或 nil（讀不到＝空框；用光的列也不填，只畫外框）, value_text =, detail =,
--           level = "ok"|"warn"|"bad"|"unknown", soon = 快重置就 true（tall／compact 顯示在 detail，mini 沒有 detail 欄就跟在數字後面） }, ... }
-- 回傳 scene, shown：shown 是實際畫出的列數（放不下的尾端列會被丟掉，呼叫端應先用 bar_list_capacity 取前幾列）。
-- 列數少時用比較大的樣式，多時自動縮成 compact、mini，所以同一份 app 在不同螢幕都能用。
function L.bar_list(spec, o)
  local W, H = spec.width, spec.height
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local lc, bg, fg = level_colors(spec)
  local mid, small = mid_small(spec)
  local els = {}
  local rows = o.rows or {}
  local y = m

  local y = header(spec, o, els, m, gap, fg, mid, small, y)

  -- 選樣式：由高到低，第一個「寬度夠、放得下全部列」的
  local avail = H - y - m
  local styles = make_styles(spec, mid, small, m, gap, rows)
  local style
  for _, st in ipairs(styles) do
    if st.ok() and #rows * st.h <= avail then style = st break end
  end
  local shown = #rows
  if not style then
    style = styles[3]
    shown = math.max(0, math.min(#rows, avail // style.h))
  end
  local per_row = (style.name == "mini") and 4 or 5          -- 一列最多用幾個元素
  shown = math.max(0, math.min(shown, (spec.max_elements - #els) // per_row))
  local extra = shown > 0 and math.min(math.max(1, small.h // 4), math.max(0, (avail - shown * style.h) // shown)) or 0
  local pitch = style.h + extra
  local avail_w = W - 2 * m

  local maxlabel, maxvalue, maxdetail, showsoon = 0, 0, 0, false
  for i = 1, shown do
    local r = rows[i]
    maxlabel = math.max(maxlabel, #(r.label or ""))
    maxvalue = math.max(maxvalue, #(r.value_text or ""))
    maxdetail = math.max(maxdetail, #(r.detail or ""))
    if style.name == "mini" and r.soon then showsoon = true end
  end
  if showsoon then maxvalue = maxvalue + 1 end -- mini 的 ! 跟在數字後面，這裡多留一個字

  local function bar(x, by, bw, bh, r)
    els[#els + 1] = { kind = "rect", x = x, y = by, w = bw, h = bh, color = fg }
    if type(r.value) == "number" then
      local v = math.max(0, math.min(100, r.value))
      local fw = math.floor((bw - 4) * v / 100 + 0.5)
      if v > 0 and fw < 1 then fw = 1 end
      if fw > 0 then
        els[#els + 1] = { kind = "rect", x = x + 2, y = by + 2, w = fw, h = bh - 4, color = lc[r.level or "ok"] or fg,
          filled = true }
      end
    end
  end
  local function txt(x, ty, s, tier, color)
    if s and #s > 0 then
      els[#els + 1] = { kind = "text", x = x, y = ty, text = s, tier = tier.name, color = color or fg }
    end
  end

  for i = 1, shown do
    local r = rows[i]
    local ry = y + (i - 1) * pitch
    local vcolor = (r.level == "bad") and lc.bad or fg
    local vt = r.value_text or ""
    if style.name == "mini" and r.soon then vt = vt .. "!" end -- mini 沒有 detail 欄，! 跟在數字後
    if style.name == "tall" then
      txt(m, ry, r.label, mid)
      txt(W - m - #vt * mid.w, ry, vt, mid, vcolor)
      local dw = maxdetail * small.w
      local bw = avail_w - (dw > 0 and (dw + gap) or 0)
      bar(m, ry + mid.h + 3, bw, small.h, r)
      txt(W - m - #(r.detail or "") * small.w, ry + mid.h + 3, r.detail, small)
    elseif style.name == "compact" then
      local lw = math.max(maxlabel, maxdetail) * small.w
      txt(m, ry + 2, r.label, small)
      txt(m, ry + 2 + small.h + 3, r.detail, small)
      local vw = maxvalue * mid.w
      local bx = m + lw + gap
      local bh = small.h + 4
      bar(bx, ry + (style.h - bh) // 2, W - m - vw - gap - bx, bh, r)
      txt(W - m - #vt * mid.w, ry + (style.h - mid.h) // 2, vt, mid, vcolor)
    else
      txt(m, ry + 1, r.label, small)
      local vw = maxvalue * small.w
      local bx = m + maxlabel * small.w + gap
      local bh = small.h - 2
      bar(bx, ry + 1 + (small.h - bh) // 2, W - m - vw - gap - bx, bh, r)
      txt(W - m - #vt * small.w, ry + 1, vt, small, vcolor)
    end
  end
  return { background = bg, elements = els }, shown
end

-- ================================================================ 圖示格
--
-- 每格一個代號（小字）＋一個數字（中字）：百分比或 X，沒有橫條。快重置（soon）的代號變紅加 !；
-- 百分比 90 以上和 X 用紅字其他用前景色（黃字在白底看不清這裡不用黃字，和 bar_list 的橫條不同）。
-- rows：{ { short = "CLWK" 之類的短代號, value_text = "97%" 或 "X", level = "ok"|"warn"|"bad", soon = 快重置就 true }, ... }
-- 版面：欄數依內容寬度自動算（預設給短代號＋百分比會是 4 欄）；列數太多就截掉尾端。
-- 回傳 scene, shown：shown 是實際畫出的格數（放不下的尾端列會被丟掉呼叫端應先用 icon_grid_capacity 取前幾列）。

local function icon_grid_geometry(spec, rows, mid, small, m, gap)
  local W, H = spec.width, spec.height
  local avail_w = W - 2 * m
  local need, anysoon = 0, false
  for _, r in ipairs(rows) do
    local tag = r.short or ""
    if r.soon then tag = tag .. "!" end
    need = math.max(need, #tag * small.w, #(r.value_text or "") * mid.w)
    if r.soon then anysoon = true end
  end
  local cols = math.max(1, math.floor((avail_w + gap) / (need + gap + 2)))
  if #rows > 0 then cols = math.min(cols, #rows) else cols = 1 end
  -- 一列：上留白＋代號＋間距＋數字（下面一列的頂就是分隔，不另留白）
  local row_h = 2 + small.h + 2 + mid.h
  local top = has_header(spec) and (m + header_total(mid.h)) or m
  local avail = H - top - m
  return { cols = cols, row_h = row_h, top = top, avail = avail, need = need, anysoon = anysoon }
end

-- 這個螢幕的圖示格放得下幾格：欄數照內容寬度算列數照高度算再扣掉標題和分隔線的元素。
-- opts.rows 沒給時回傳保守估計（和 bar_list_capacity 只給規格時一樣只看版面）。
function L.icon_grid_capacity(spec, o)
  o = o or {}
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local mid, small = mid_small(spec)
  if o.rows == nil then
    local st = { h = 2 + small.h + 2 + mid.h + 2 }
    local top = has_header(spec) and (m + header_total(mid.h)) or m
    local avail = spec.height - top - m
    return math.max(1, math.min(avail // st.h * 4, (spec.max_elements - 3 - 3) // 2))
  end
  local g = icon_grid_geometry(spec, o.rows, mid, small, m, gap)
  local per_row = g.cols
  local shown_rows = math.max(0, math.min(math.ceil(#o.rows / g.cols), g.avail // g.row_h))
  local elem_budget = math.max(0, math.floor((spec.max_elements - 3 - (g.cols - 1)) / 2))
  return math.max(1, math.min(#o.rows, shown_rows * per_row, elem_budget))
end

function L.icon_grid(spec, o)
  local W, H = spec.width, spec.height
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local lc, bg, fg = level_colors(spec)
  local mid, small = mid_small(spec)
  local els = {}
  local rows = o.rows or {}
  local y = header(spec, o, els, m, gap, fg, mid, small, m)
  local g = icon_grid_geometry(spec, rows, mid, small, m, gap)
  local shown = math.min(#rows, math.max(0, math.floor(g.avail / g.row_h)) * g.cols,
                         math.max(0, math.floor((spec.max_elements - #els - (g.cols - 1)) / 2)))
  -- 分隔線編碼最嚴重的狀態（黑：都還好；黃：有快用完的；紅：有用光的）：一眼就知道要不要細看
  local worst, seen_warn = "ok", false
  for i = 1, shown do
    if rows[i].exhausted or rows[i].level == "bad" then worst = "bad" break end
    if rows[i].level == "warn" then seen_warn = true end
  end
  if worst ~= "bad" and seen_warn then worst = "warn" end
  if #els > 0 and els[#els].kind == "rect" then
    els[#els].color = (worst == "bad" and lc.bad) or (worst == "warn" and lc.warn) or fg
  end
  local cw = (W - 2 * m) // g.cols
  for k = 1, g.cols - 1 do
    els[#els + 1] = { kind = "rect", x = m + k * cw, y = g.top, w = 1, h = g.avail, color = fg, filled = true }
  end
  for i = 1, shown do
    local r = rows[i]
    local cx, cy = m + ((i - 1) % g.cols) * cw, g.top + ((i - 1) // g.cols) * g.row_h
    local tag = r.short or ""
    local tcolor = fg
    if r.soon then tag, tcolor = tag .. "!", lc.bad end
    local vt = r.value_text or ""
    local vcolor = (r.level == "bad") and lc.bad or fg
    els[#els + 1] = { kind = "text", x = cx + (cw - #tag * small.w) // 2, y = cy + 2,
                      text = tag, tier = small.name, color = tcolor }
    els[#els + 1] = { kind = "text", x = cx + (cw - #vt * mid.w) // 2, y = cy + 2 + small.h + 2,
                      text = vt, tier = mid.name, color = vcolor }
  end
  return { background = bg, elements = els }, shown
end

-- ================================================================ 九宮格
--
-- 每個帳號一格（固定位置）：左上圖示（16x16 遮罩；沒圖就打 ?）、右上百分比（下排 bar 的值；快重置加 !）、
-- 下面兩條無框 bars（上＝最短視窗、下＝最長視窗；單一視窗只畫下排）。顏色走 level_colors（warn＝黃，黃字不用）。
-- cells：{ { icon = {w,h,bits} 或 nil, up = {value, level} 或 nil, lo = {value, level} 或 nil,
--           value_text =, value_level =（下排的級距，決定 % 顏色）, soon = }, ... }
-- 沒資料的帳號：icon 照給（知道是哪家沒資料）、沒有 bars、value_text = "?"。
-- 回傳 scene, shown。

-- % 數字用小字（bar 才是讀數主體）：中字太寬，3 欄擠不下
local function account_cell_width(cells, small)
  local maxvalue = 0
  for _, c in ipairs(cells) do
    maxvalue = math.max(maxvalue, #(c.value_text or ""))
  end
  return 16 + 2 + maxvalue * small.w
end

local function account_grid_cols(spec, cells, small)
  local need = account_cell_width(cells, small)
  local avail_w = spec.width - 2 * bl_margin(spec)
  local cols = 3
  while cols > 1 and (avail_w // cols) < need + 2 do cols = cols - 1 end
  return cols
end

local function account_cell_h(small)
  local iconrow = math.max(16, small.h)
  return iconrow + 2 + 8 + 2 + 8 + 2
end

-- 九宮格放得下幾格：欄數照 % 寬度算（3 欄優先放不下才縮）、列數照高度、再扣元素上限。
function L.account_grid_capacity(spec, o)
  o = o or {}
  local cells = o.cells or {}
  if #cells == 0 then return 0 end
  local m = bl_margin(spec)
  local mid, small = mid_small(spec)
  local cols = account_grid_cols(spec, cells, small)
  local ch = account_cell_h(small)
  local top = has_header(spec) and (m + header_total(mid.h)) or m
  local avail = spec.height - top - m
  local rows_fit = ch > 0 and math.max(0, avail // ch) or 0
  local elem_budget = math.max(0, math.floor((spec.max_elements - 3) / 4))
  return math.max(1, math.min(#cells, rows_fit * cols, elem_budget))
end

function L.account_grid(spec, o)
  local W, H = spec.width, spec.height
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local lc, bg, fg = level_colors(spec)
  local mid, small = mid_small(spec)
  local els = {}
  local cells = o.cells or {}
  local y = header(spec, o, els, m, gap, fg, mid, small, m)
  local cols = account_grid_cols(spec, cells, small)
  local cw = (W - 2 * m) // cols
  local iconrow = math.max(16, small.h)
  local ch = account_cell_h(small)
  local shown = math.min(#cells, math.max(0, math.floor((spec.max_elements - #els) / 4)))
  local avail = H - y - m
  local maxrows = (ch > 0 and avail >= 0) and math.max(0, avail // ch) or 0
  shown = math.min(shown, maxrows * cols)
  local rows_shown = math.ceil(shown / cols)
  local pitch = (rows_shown > 0) and math.max(ch, avail // rows_shown) or ch
  -- 分隔線照最嚴重的狀態上色（和 icon_grid 一樣：紅＞黃＞前景色）
  local worst, seen_warn = "ok", false
  for i = 1, shown do
    local c = cells[i]
    for _, b in ipairs({ c.up, c.lo }) do
      if b and b.level == "bad" then worst = "bad" break end
    end
    if worst == "bad" then break end
    for _, b in ipairs({ c.up, c.lo }) do
      if b and b.level == "warn" then seen_warn = true end
    end
    if c.value_level == "bad" then worst = "bad" break end
    if c.value_level == "warn" then seen_warn = true end
  end
  if worst ~= "bad" and seen_warn then worst = "warn" end
  if #els > 0 and els[#els].kind == "rect" then
    els[#els].color = (worst == "bad" and lc.bad) or (worst == "warn" and lc.warn) or fg
  end
  for i = 1, shown do
    local c = cells[i]
    local cx = m + ((i - 1) % cols) * cw
    local cy = y + ((i - 1) // cols) * pitch
    if c.icon and mask_ok(spec, c.icon, cw - 4) then
      els[#els + 1] = { kind = "mask", x = cx + 2, y = cy + 2, w = c.icon.w, h = c.icon.h,
        color = fg, bits = c.icon.bits }
    else
      els[#els + 1] = { kind = "text", x = cx + 2, y = cy + 2, text = "?", tier = small.name, color = fg }
    end
    local vt = c.value_text or ""
    local vcolor = (c.value_level == "bad") and lc.bad or fg
    els[#els + 1] = { kind = "text", x = cx + cw - 2 - #vt * small.w, y = cy + 2, text = vt,
      tier = small.name, color = vcolor }
    local function fillbar(b, by)
      if type(b) ~= "table" or type(b.value) ~= "number" then return end
      local v = math.max(0, math.min(100, b.value))
      local w = math.floor((cw - 4) * v / 100 + 0.5)
      if v > 0 and w < 1 then w = 1 end
      if w > 0 then
        els[#els + 1] = { kind = "rect", x = cx + 2, y = by, w = w, h = 8,
          color = lc[b.level or "ok"] or fg, filled = true }
      end
    end
    fillbar(c.up, cy + iconrow + 4)
    fillbar(c.lo, cy + iconrow + 14)
  end
  return { background = bg, elements = els }, shown
end

-- 訊息頁：標題列＋置中的一句大字（headline）和一行說明（detail）。用在「全部讀不到」這類整頁狀態。
-- opts：title／title_mask／right／right_mask 同 bar_list；headline／headline_mask、detail／detail_mask；
--       level（"bad" 之類，決定大字顏色，預設前景色）
function L.headline_size(spec)
  local m = bl_margin(spec)
  return { px = math.max(14, math.min(36, spec.height // 7)), max_width = spec.width - 2 * m }
end

function L.notice(spec, o)
  local W, H = spec.width, spec.height
  local m = bl_margin(spec)
  local gap = math.max(2, m)
  local lc, bg, fg = level_colors(spec)
  local tiers = tier_list(spec)
  local mid, small = mid_small(spec)
  local els = {}
  local y = header(spec, o, els, m, gap, fg, mid, small, m)
  local function block(mask, txt, tiers_try, color)
    if mask and mask_ok(spec, mask, W - 2 * m) then return { w = mask.w, h = mask.h, mask = mask, color = color } end
    if not txt then return nil end
    for _, t in ipairs(tiers_try) do
      if #txt * t.w <= W - 2 * m then return { w = #txt * t.w, h = t.h, text = txt, tier = t, color = color } end
    end
    return { w = #txt * small.w, h = small.h, text = txt, tier = small, color = color }
  end
  local head = block(o.headline_mask, o.headline, tiers, lc[o.level or "unknown"] or fg)
  local det = block(o.detail_mask, o.detail, { mid, small }, fg)
  local total = (head and head.h or 0) + ((head and det) and (gap * 2) or 0) + (det and det.h or 0)
  local cy = y + math.max(0, (H - m - y - total) // 2)
  for _, b in ipairs({ head or false, det or false }) do
    if b then
      local x = (W - b.w) // 2
      if b.mask then
        els[#els + 1] = { kind = "mask", x = x, y = cy, w = b.mask.w, h = b.mask.h, color = b.color, bits = b.mask.bits }
      else
        els[#els + 1] = { kind = "text", x = x, y = cy, text = b.text, tier = b.tier.name, color = b.color }
      end
      cy = cy + b.h + gap * 2
    end
  end
  return { background = bg, elements = els }
end

-- ================================================================ 點選判定與翻頁
--
-- 觸控的「點到哪一格」和實體鍵的翻頁，Hub 與裝置上的 app 共用（SPEC-METALIO §11-4；不用 LVGL，由這裡補）。

-- hit(regions, x, y)：regions 是 { {x=, y=, w=, h=, id=, z=（選用）}, ... }；回傳被點到的那一格（整個表，沒有就 nil）。
-- 一格涵蓋 x..x+w-1、y..y+h-1（右下角那一點算在裡面，x+w 那一點不算）。重疊時取最上層：z 大的在上，z 一樣取清單裡比較後面的（後畫的蓋在上面）。
function L.hit(regions, x, y)
  local best, best_z
  for _, r in ipairs(regions or {}) do
    if x >= r.x and x < r.x + r.w and y >= r.y and y < r.y + r.h then
      local z = r.z or 0
      if best == nil or z >= best_z then best, best_z = r, z end
    end
  end
  return best
end

-- pager{ total =, per_page =, page = }：把 total 個項目分成每頁 per_page 個。
-- 鍵的慣例（SPEC §11-4）：prev 一下＝上一頁，next 一下＝下一頁。長按在系統層沒有額外功能（2026-11-24）；prev 的 long＝跳到第一頁只是這個函式庫給 app 的選項，app 要不要用自己決定。
-- p:key(name, code)：name 是 "prev"／"next"，code 是 "click"／"long"；回傳 changed（頁碼有沒有變）和 edge：
--   在第一頁又按上一頁＝"first"、在最後一頁又按下一頁＝"last"（呼叫端可以拿來「回上一層」或「到下一個畫面」）；其他是 nil。
local Pager = {}
Pager.__index = Pager

function L.pager(o)
  o = o or {}
  local per = math.max(1, math.floor(o.per_page or 1))
  local self = setmetatable({ total = math.max(0, math.floor(o.total or 0)), per_page = per, page = 1 }, Pager)
  self:jump(o.page or 1)
  return self
end

function Pager:pages() return math.max(1, (self.total + self.per_page - 1) // self.per_page) end

function Pager:jump(n)
  n = math.max(1, math.min(self:pages(), math.floor(n)))
  local changed = n ~= self.page
  self.page = n
  return changed
end

function Pager:set_total(n)
  self.total = math.max(0, math.floor(n))
  self:jump(self.page)
end

-- 這一頁的項目範圍（第一個、最後一個；沒有項目時 first > last）
function Pager:range()
  local first = (self.page - 1) * self.per_page + 1
  return first, math.min(self.total, first + self.per_page - 1)
end

function Pager:key(name, code)
  if code == "long" then
    if name == "prev" then return self:jump(1), nil end
    return false, nil                                -- next 的 long 沒有動作（系統不再自動重複 click）
  end
  if code ~= "click" then return false, nil end
  if name == "prev" then
    if self.page == 1 then return false, "first" end
    return self:jump(self.page - 1), nil
  elseif name == "next" then
    if self.page == self:pages() then return false, "last" end
    return self:jump(self.page + 1), nil
  end
  return false, nil
end

-- 給 layout_panels.lua（大螢幕的整頁版面）共用的小工具；app 不要直接用。
L._internal = { has = has, margin = margin, tier_list = tier_list, level_colors = level_colors }

weave.layout = L
return L
