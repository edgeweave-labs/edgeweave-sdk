-- weave.layout 的整頁版面（大螢幕、有照片或儀表板用）：photo_full、photo_sidebar、card_grid、hero_list、bar_panel、today。
-- 接在 layout.lua 後面載入；只依螢幕規格（spec 的寬高、色盤、字級度量、max_elements、max_mask_bytes、max_image_bytes、emissive）排版，
-- 不認識任何板子或尺寸。文字一律由呼叫端給字串，版面自己決定字高、向 render 要遮罩（raster.text），再裁掉遮罩上下左右的空白
-- 才擺放（所以大字可以貼邊、遮罩也比較小）。沒有 render（沒有 raster.text）或要失敗時退回內建 ASCII 字級：非 ASCII 的字會被拿掉。
--
-- 用法（app 端）：
--   local render = weave.layout.renderer(weave.need("text"))          -- text 是選用能力；沒有就是 nil
--   local scene, info = weave.layout.card_grid(s.spec, { render = render, cards = { ... } })
--   s:show(scene)
-- 每個版面回傳 scene 與 info（info.shown 是實際畫出的項目數；放不下的尾端項目會被丟掉，呼叫端應先用 *_capacity 取前幾項）。
-- 時間、日期都由呼叫端給字串，版面不讀時鐘。電子紙整頁刷新要 15–20 秒：不要每分鐘更新時間，建議整點更新，或只給日期。
local weave = ...
local L = weave.layout
local I = L._internal
local has, tier_list = I.has, I.tier_list
local floor, max, min, ceil = math.floor, math.max, math.min, math.ceil

local MIN_PX, MAX_PX = 12, 128      -- 字高下限（內建最小字級是 12）；raster.text 上限 128

local function round(x) return floor(x + 0.5) end
local function clamp(v, lo, hi) return max(lo, min(hi, v)) end

-- ================================================================ 遮罩裁切

-- 把遮罩裁到有墨的範圍（上下以列、左右以位元組為單位），並記下墨跡在裁切後遮罩裡的左右位置。
-- raster.text 的遮罩含行高留白（字頂離框頂約 0.3 倍字級），不裁的話大字貼不了邊、mask_bytes 也浪費。
local crop_cache = setmetatable({}, { __mode = "k" })

local function clz8(b)
  local n = 0
  while n < 8 and (b & (0x80 >> n)) == 0 do n = n + 1 end
  return n
end

local function ctz8(b)
  local n = 0
  while n < 8 and (b & (1 << n)) == 0 do n = n + 1 end
  return n
end

local function crop(mask)
  local cached = crop_cache[mask]
  if cached ~= nil then return cached or nil end
  local w, h, bits = mask.w, mask.h, mask.bits
  local result = false
  local stride = type(w) == "number" and (w + 7) // 8 or 0
  if type(bits) == "string" and stride > 0 and type(h) == "number" and h > 0 and #bits == stride * h then
    local first = bits:find("[^\0]")
    if first then
      local last = #bits - bits:reverse():find("[^\0]") + 1
      local top, bot = (first - 1) // stride, (last - 1) // stride
      local rows, minc, maxc = {}, stride, -1
      for r = top, bot do
        local row = bits:sub(r * stride + 1, (r + 1) * stride)
        rows[#rows + 1] = row
        local f = row:find("[^\0]")
        if f then
          minc = min(minc, f - 1)
          maxc = max(maxc, #row - row:reverse():find("[^\0]"))
        end
      end
      local lz, tz = 8, 8
      for _, row in ipairs(rows) do
        lz = min(lz, clz8(row:byte(minc + 1)))
        tz = min(tz, ctz8(row:byte(maxc + 1)))
      end
      local stride2 = maxc - minc + 1
      if stride2 ~= stride then
        for i, row in ipairs(rows) do rows[i] = row:sub(minc + 1, maxc + 1) end
      end
      local w2 = (maxc == stride - 1) and (w - minc * 8) or stride2 * 8
      result = { w = w2, h = #rows, bits = table.concat(rows),
                 il = lz, ir = stride2 * 8 - tz }
    end
  end
  crop_cache[mask] = result
  return result or nil
end

-- 把 text 能力（raster.text）包成 render(str, px, max_width)：同樣的字只問一次，失敗回 nil。
function L.renderer(text)
  if not text then return nil end
  local cache, count = {}, 0
  return function(str, px, maxw)
    local key = px .. "|" .. maxw .. "|" .. str
    local c = cache[key]
    if c == nil then
      local r = text:render(str, px, maxw)
      if r.ok then c = r else weave.log("raster.text 失敗：", tostring(r.error)) c = false end
      if count > 400 then cache, count = {}, 0 end
      cache[key] = c
      count = count + 1
    end
    return c or nil
  end
end

-- ================================================================ 畫家

local function ascii_of(str)
  local t = str:gsub("[^\32-\126]", "")
  t = t:gsub("^%s+", ""):gsub("%s+$", "")
  return t
end

local function new_painter(spec, o)
  local P = { spec = spec, W = spec.width, H = spec.height, render = o and o.render, els = {} }
  P.s = min(P.W / 800, P.H / 480)                 -- 設計基準是 800×480；其他尺寸照比例縮放，字高不低於 MIN_PX
  P.m = I.margin(spec)
  local th = L.theme(spec)
  P.bg, P.fg = th.bg, th.fg
  local function pick(n) if has(spec, n) and n ~= P.bg then return n end return P.fg end
  P.lc = { ok = pick("green"), warn = pick("yellow"), bad = pick("red") }
  P.tiers = tier_list(spec)

  -- 色塊上的字色：黃底用黑字，其他色塊用白字；沒有那個顏色（單色螢幕）就用前景／背景對調
  function P.on(color)
    if color == P.fg then return P.bg end
    if color == "yellow" then return has(spec, "black") and "black" or P.fg end
    return has(spec, "white") and "white" or P.bg
  end

  -- 把 str 排成 px 高的一塊（遮罩或 ASCII 文字），寬度超過 maxw 就縮小字；回傳 { w, h, il, mask | txt, tier }。
  function P.fit(str, px, maxw, ascii)
    if str == nil then return nil end
    str = tostring(str)
    if str == "" then return nil end
    px = clamp(round(px), MIN_PX, MAX_PX)
    maxw = maxw or (P.W - 2 * P.m)
    if P.render then
      local p = px
      for _ = 1, 4 do
        local c = crop(P.render(str, p, 2048) or {})
        if not c then break end
        local w = c.ir - c.il
        if w <= maxw and #c.bits <= spec.max_mask_bytes then
          return { mask = c, w = w, h = c.h, il = c.il }
        end
        local f = maxw / w
        local lim = spec.max_mask_bytes / #c.bits
        if lim < 1 then f = min(f, lim ^ 0.5) end
        local np = floor(p * f * 0.97)
        if np >= p then np = p - 1 end
        if np < MIN_PX then break end
        p = np
      end
    end
    local s = ascii_of(ascii or str)
    if s == "" then return nil end
    local idx = #P.tiers
    for i, t in ipairs(P.tiers) do
      if t.h <= px * 1.25 then idx = i break end
    end
    while #s * P.tiers[idx].w > maxw and idx < #P.tiers do idx = idx + 1 end
    local t = P.tiers[idx]
    if #s * t.w > maxw then s = s:sub(1, max(1, maxw // t.w)) end
    return { txt = s, tier = t, w = #s * t.w, h = t.h, il = 0, lossy = (s ~= str) }
  end

  -- 擺放（x／right／cx 是墨跡的左緣／右緣／中心；top／mid／bottom 是墨跡的上緣／中心／下緣）；超出螢幕就推回來。回傳墨跡框。
  function P.put(list, it, color, a)
    local x = a.x or (a.right and a.right - it.w) or (a.cx and a.cx - it.w // 2) or 0
    local y = a.top or (a.bottom and a.bottom - it.h) or (a.mid and a.mid - it.h // 2) or 0
    local bw = it.mask and it.mask.w or it.w
    local ex = clamp(x - it.il, 0, P.W - bw)
    local ey = clamp(y, 0, P.H - it.h)
    if it.mask then
      list[#list + 1] = { kind = "mask", x = ex, y = ey, w = it.mask.w, h = it.mask.h, color = color or P.fg, bits = it.mask.bits }
    else
      list[#list + 1] = { kind = "text", x = ex, y = ey, text = it.txt, tier = it.tier.name, color = color or P.fg }
    end
    return { x0 = ex + it.il, y0 = ey, x1 = ex + it.il + it.w, y1 = ey + it.h }
  end

  function P.rect(list, x, y, w, h, color, filled, radius)
    if x < 0 then w, x = w + x, 0 end
    if y < 0 then h, y = h + y, 0 end
    w, h = min(w, P.W - x), min(h, P.H - y)
    if w <= 0 or h <= 0 then return end
    local e = { kind = "rect", x = x, y = y, w = w, h = h, color = color, filled = filled and true or false }
    local r = radius and min(radius, 8, w // 2, h // 2) or 0
    if r > 0 then e.radius = r end
    list[#list + 1] = e
  end

  function P.radius() return clamp(round(8 * max(P.s, 0.5)), 2, 8) end

  -- 卡片外框：thick＝外色內底兩層（粗框，2 個元素）；否則 1 px 外框（1 個元素）
  function P.frame(list, x, y, w, h, line, thick, fill)
    local r = P.radius()
    if thick then
      P.rect(list, x, y, w, h, P.fg, true, r)
      P.rect(list, x + line, y + line, w - 2 * line, h - 2 * line, fill or P.bg, true, max(0, r - line))
    else
      P.rect(list, x, y, w, h, P.fg, false, r)
    end
  end

  function P.rule(list, x, y, w, t) P.rect(list, x, y, w, t, P.fg, true) end

  -- 圓點遮罩（rect 的圓角上限是 8，圓不出來）：filled＝實心；否則是圓環
  local dots = {}
  function P.dot(list, x, y, d, color, filled)
    local key = d .. (filled and "f" or "r")
    local bits = dots[key]
    if not bits then
      local stride, r, ring, rows = (d + 7) // 8, d / 2, max(1, round(d / 9)), {}
      for yy = 0, d - 1 do
        local bytes = {}
        for bx = 0, stride - 1 do
          local b = 0
          for k = 0, 7 do
            local xx = bx * 8 + k
            if xx < d then
              local dx, dy = xx + 0.5 - r, yy + 0.5 - r
              local d2 = dx * dx + dy * dy
              if d2 <= r * r and (filled or d2 >= (r - ring) * (r - ring)) then b = b | (0x80 >> k) end
            end
          end
          bytes[#bytes + 1] = string.char(b)
        end
        rows[#rows + 1] = table.concat(bytes)
      end
      bits = table.concat(rows)
      dots[key] = bits
    end
    if #bits > spec.max_mask_bytes then return end
    list[#list + 1] = { kind = "mask", x = x, y = y, w = d, h = d, color = color, bits = bits }
  end

  -- 暫存清單裡的元素一次放進場景；放不下（超過 max_elements）就整批不放
  function P.commit(list)
    if #P.els + #list > spec.max_elements then return false end
    for _, e in ipairs(list) do P.els[#P.els + 1] = e end
    return true
  end

  function P.scene() return { background = P.bg, elements = P.els } end
  return P
end

-- 色塊（狀態用）：list、左緣、上緣、已排好的文字、色塊色、水平內距、高度
local function chip(P, list, x, top, it, color, padx, h)
  local w = it.w + 2 * padx
  P.rect(list, x, top, w, h, color, true, P.radius())
  P.put(list, it, P.on(color), { cx = x + w // 2, mid = top + h // 2 })
  return w
end

-- ================================================================ 照片區

local SPLIT = 0.66          -- 側欄版：照片佔寬度的比例（約 2/3）
local MIN_SIDE = 100        -- 側欄內容至少要這麼寬，不夠就退回全幅版

local function sidebar_geometry(spec)
  local W, H = spec.width, spec.height
  local s = min(W / 800, H / 480)
  local pw = round(W * SPLIT)
  local sep = max(1, round(4 * s))
  local x0 = pw + sep + round(20 * s)
  local x1 = W - I.margin(spec)
  return { pw = pw, sep = sep, x0 = x0, x1 = x1, fits = (x1 - x0) >= MIN_SIDE }
end

-- 照片區的位置與大小，呼叫端用它向 photo.library 要剛好大小的 image。
-- kind："full"（photo_full）或 "sidebar"（photo_sidebar；螢幕太窄放不下側欄時回傳整個螢幕，版面會退回全幅）
function L.photo_area(spec, kind)
  if kind == "sidebar" then
    local g = sidebar_geometry(spec)
    if g.fits then return { x = 0, y = 0, w = g.pw, h = spec.height } end
  end
  return { x = 0, y = 0, w = spec.width, h = spec.height }
end

local function image_ok(P, area, img)
  if type(img) ~= "table" or type(img.bits) ~= "string" or not P.spec.max_image_bytes then return false end
  local w, h, bpp = img.w, img.h, img.bpp
  if type(w) ~= "number" or type(h) ~= "number" or (bpp ~= 1 and bpp ~= 2 and bpp ~= 4) then return false end
  return w >= 1 and h >= 1 and w <= area.w and h <= area.h and #img.bits <= P.spec.max_image_bytes
      and #img.bits == ((w * bpp + 7) // 8) * h
end

-- 畫照片；沒有（或放不進）就畫中性佔位：外框、兩條對角線、中間一塊「尚無照片」
local function draw_photo(P, area, img)
  local list = {}
  if image_ok(P, area, img) then
    local x, y = area.x + (area.w - img.w) // 2, area.y + (area.h - img.h) // 2
    list[1] = { kind = "image", x = x, y = y, w = img.w, h = img.h, bpp = img.bpp, bits = img.bits }
    P.commit(list)
    return true
  end
  local x, y, w, h = area.x, area.y, area.w, area.h
  P.rect(list, x, y, w, h, P.fg, false)
  if w >= 4 and h >= 4 then
    list[#list + 1] = { kind = "polyline", points = { x + 1, y + 1, x + w - 2, y + h - 2 }, stroke = 1, color = P.fg }
    list[#list + 1] = { kind = "polyline", points = { x + w - 2, y + 1, x + 1, y + h - 2 }, stroke = 1, color = P.fg }
  end
  local it = P.fit("尚無照片", 28 * P.s, w - 2 * P.m, "NO PHOTO")
  if it then
    local pad = max(3, round(14 * P.s))
    local bw, bh = it.w + 2 * pad, it.h + 2 * pad
    P.rect(list, x + (w - bw) // 2, y + (h - bh) // 2, bw, bh, P.bg, true, P.radius())
    P.put(list, it, P.fg, { cx = x + w // 2, mid = y + h // 2 })
  end
  P.commit(list)
  return false
end

-- 資訊列：右下角一條白底粗框的小列，放 1–3 個短字串（時間、室溫…）。回傳實際畫出幾個。
local function info_bar(P, items)
  local s = P.s
  local px = 44 * s
  local pad, gap, sepw = max(3, round(22 * s)), max(3, round(22 * s)), max(1, round(3 * s))
  local line = max(1, round(3 * s))
  local fitted = {}
  for i = 1, min(#items, 3) do
    local it = P.fit(items[i], px, P.W - 2 * P.m - 2 * pad)
    if it then fitted[#fitted + 1] = it end
  end
  local n = #fitted
  local function total(k)
    local t = 2 * pad
    for i = 1, k do t = t + fitted[i].w end
    return t + (k - 1) * (2 * gap + sepw)
  end
  while n > 0 and total(n) > P.W - 2 * P.m do n = n - 1 end
  if n == 0 then return 0 end
  local mh = 0
  for i = 1, n do mh = max(mh, fitted[i].h) end
  local bw, bh = total(n), mh + 2 * max(3, round(18 * s))
  local bx, by = P.W - P.m - bw, P.H - P.m - bh
  local list = {}
  P.frame(list, bx, by, bw, bh, line, true)
  local x = bx + pad
  for i = 1, n do
    P.put(list, fitted[i], P.fg, { x = x, mid = by + bh // 2 })
    x = x + fitted[i].w
    if i < n then
      P.rect(list, x + gap, by + max(3, round(14 * s)), sepw, bh - 2 * max(3, round(14 * s)), P.fg, true)
      x = x + 2 * gap + sepw
    end
  end
  if not P.commit(list) then return 0 end
  return n
end

-- 全幅相框：整張照片＋右下角一條小資訊列。
-- opts：image（{w,h,bpp,bits}，大小要等於 photo_area(spec,"full")；沒有就畫佔位）、info（1–3 個短字串，例如 { "14:32", "26.4°C" }）、render
-- 資訊列是不透明的白框（沒有半透明），會蓋住照片右下角。
function L.photo_full(spec, o)
  o = o or {}
  local P = new_painter(spec, o)
  local got = draw_photo(P, L.photo_area(spec, "full"), o.image)
  local shown = o.info and info_bar(P, o.info) or 0
  return P.scene(), { shown = shown, photo = got and "image" or "placeholder", degraded = nil }
end

function L.photo_full_capacity(spec, o)
  local probe = { "00:00", "00.0C", "00%" }
  local _, info = L.photo_full(spec, { render = o and o.render, info = probe })
  return info.shown
end

-- 側欄版的內容：依序（有給的才畫）日期、星期、時間、天氣說明、戶外溫度、室內幾行。
local function sidebar_flow(P, o, g, f)
  local s = P.s * f
  local list = {}
  local W = g.x1 - g.x0
  local function fit(str, base) return str and P.fit(str, base * s, W) end
  local entries = {}
  local function add(it, gap) if it then entries[#entries + 1] = { it = it, gap = gap } end end
  local gt, gl = round(14 * s), round(10 * s)
  add(fit(o.date, 44), gt)
  add(fit(o.weekday, 34), gt)
  entries[#entries + 1] = { rule = true }
  add(fit(o.time, 80), gt)
  entries[#entries + 1] = { rule = true }
  add(fit(o.weather, 28), gt)
  add(fit(o.temp, 64), gt)
  entries[#entries + 1] = { rule = true }
  for _, l in ipairs(o.lines or {}) do add(fit(l, 32), gl) end
  -- 去掉開頭、結尾、重複的分隔線
  local cleaned = {}
  for _, e in ipairs(entries) do
    if e.rule then
      if #cleaned > 0 and not cleaned[#cleaned].rule then cleaned[#cleaned + 1] = e end
    else
      cleaned[#cleaned + 1] = e
    end
  end
  while #cleaned > 0 and cleaned[#cleaned].rule do cleaned[#cleaned] = nil end
  return cleaned, s, list
end

function L.photo_sidebar(spec, o)
  o = o or {}
  local g = sidebar_geometry(spec)
  if not g.fits then       -- 太窄：退回全幅相框，資訊列放時間和戶外溫度
    local info = o.info or {}
    if #info == 0 then
      for _, v in ipairs({ o.time, o.temp, o.date }) do if v then info[#info + 1] = v end end
    end
    local scene, i = L.photo_full(spec, { image = o.image, info = info, render = o.render })
    i.degraded = "photo_full"
    return scene, i
  end
  local P = new_painter(spec, o)
  local area = L.photo_area(spec, "sidebar")
  local got = draw_photo(P, area, o.image)
  local list = {}
  P.rect(list, g.pw, 0, g.sep, P.H, P.fg, true)
  P.commit(list)

  local best
  for _, f in ipairs({ 1, 0.9, 0.8, 0.7, 0.6, 0.5 }) do
    local entries, s = sidebar_flow(P, o, g, f)
    local rules, h = 0, 0
    for _, e in ipairs(entries) do
      if e.rule then rules = rules + 1 else h = h + e.it.h + e.gap end
    end
    local rule_t, rule_gap = max(1, round(3 * s)), round(18 * s)
    local total = h + rules * (rule_t + 2 * rule_gap)
    local avail = P.H - 2 * P.m
    best = { entries = entries, s = s, total = total, rule_t = rule_t, rule_gap = rule_gap, avail = avail }
    if total <= avail then break end
  end
  -- 還是放不下：從尾端丟掉項目
  local function measure(b)
    local t = 0
    for _, e in ipairs(b.entries) do
      t = t + (e.rule and (b.rule_t + 2 * b.rule_gap) or (e.it.h + e.gap))
    end
    return t
  end
  while #best.entries > 0 and measure(best) > best.avail do best.entries[#best.entries] = nil end
  while #best.entries > 0 and best.entries[#best.entries].rule do best.entries[#best.entries] = nil end
  -- 有多的空間就平均加在分隔線上下（每邊最多再加 12 px 的比例）
  local rules = 0
  for _, e in ipairs(best.entries) do if e.rule then rules = rules + 1 end end
  local extra = rules > 0 and clamp((best.avail - measure(best)) // (2 * rules), 0, round(14 * best.s)) or 0
  local y = P.m + max(0, (best.avail - measure(best) - 2 * rules * extra) // 2 - 0)
  y = min(y, P.m + round(8 * best.s))
  local shown = 0
  list = {}
  for _, e in ipairs(best.entries) do
    if e.rule then
      y = y + best.rule_gap + extra
      P.rule(list, g.x0, y, g.x1 - g.x0, best.rule_t)
      y = y + best.rule_t + best.rule_gap + extra
    else
      P.put(list, e.it, P.fg, { x = g.x0, top = y })
      y = y + e.it.h + e.gap
      shown = shown + 1
    end
  end
  if not P.commit(list) then
    -- 超過 max_elements：不畫側欄文字（照片仍在）
    shown = 0
  end
  return P.scene(), { shown = shown, photo = got and "image" or "placeholder" }
end

function L.photo_sidebar_capacity(spec, o)
  local g = sidebar_geometry(spec)
  if not g.fits then return 0 end
  local _, info = L.photo_sidebar(spec, { render = o and o.render, date = "00", weekday = "00", time = "00:00",
                                           weather = "00", temp = "00", lines = { "00", "00" } })
  return info.shown
end

-- ================================================================ 卡片格

local LEVEL_WORDS = { ok = { "正常", "OK" }, warn = { "注意", "WARN" }, bad = { "異常", "BAD" } }

local function grid_geometry(spec, n, o)
  local W, H = spec.width, spec.height
  local s = min(W / 800, H / 480)
  local m, g = I.margin(spec), max(3, round(16 * s))
  local cols = o.cols or (W >= 640 and 3 or (W >= 160 and 2 or 1))
  local min_h = max(56, round(130 * s))
  local rows_max = max(1, (H - 2 * m + g) // (min_h + g))
  local rows = clamp(max(ceil(n / cols), o.rows or 2), 1, rows_max)
  return { cols = cols, rows = rows, g = g, m = m, s = s,
           cw = (W - 2 * m - (cols - 1) * g) // cols, ch = (H - 2 * m - (rows - 1) * g) // rows }
end

local function draw_card(P, list, x, y, w, h, c, thick)
  local pad = max(3, round(h * 0.077))
  local iw = w - 2 * pad
  local line = max(1, round(3 * P.s))
  P.frame(list, x, y, w, h, line, thick)
  local title = c.title and P.fit(c.title, h * 0.135, iw)
  local color = c.level and P.lc[c.level] or P.fg
  local word, wascii
  if c.word then word = c.word
  elseif c.level and LEVEL_WORDS[c.level] then word, wascii = LEVEL_WORDS[c.level][1], LEVEL_WORDS[c.level][2] end
  local padx = max(3, round(h * 0.065))
  local wt = word and P.fit(word, h * 0.125, iw - 2 * padx, wascii)
  local gv = max(2, round(h * 0.03))
  local ty = y + max(pad, round(h * 0.096))
  local top_r = ty + (title and title.h or 0) + gv
  local chip_h = wt and (wt.h + max(4, round(h * 0.06))) or 0
  local vpx, v, u = h * 0.385, nil, nil
  local gap = max(2, round(h * 0.05))
  for _ = 1, 6 do
    v = P.fit(c.value, vpx, 100000)
    u = c.unit and P.fit(c.unit, vpx * 0.4, 100000)
    if not v then break end
    local tw = v.w + (u and (gap + u.w) or 0)
    local bot_r = (wt and (y + h - pad - chip_h - gv)) or (y + h - pad)
    local room = bot_r - top_r
    local f = 1
    if tw > iw then f = min(f, iw / tw) end
    if v.h > room then
      if wt then wt, chip_h = nil, 0 else f = min(f, room / v.h) end
    end
    if f >= 1 and (not wt or v.h <= room) then break end
    if f < 1 then vpx = vpx * f * 0.98 end
  end
  if title then P.put(list, title, P.fg, { x = x + pad, top = ty }) end
  local bot_r = wt and (y + h - pad - chip_h - gv) or (y + h - pad)
  if v then
    local mid = (top_r + bot_r) // 2 + (wt and round(h * 0.02) or 0)
    local box = P.put(list, v, P.fg, { x = x + pad, mid = mid })
    if u then P.put(list, u, P.fg, { x = box.x1 + gap, bottom = box.y1 }) end
  end
  if wt then chip(P, list, x + pad, y + h - pad - chip_h, wt, color, padx, chip_h) end
end

-- 卡片格：每格 標題、大數字、單位、狀態色塊（level ok／warn／bad＋白話字 word；沒給 word 用「正常／注意／異常」）。
-- opts：cards = { { title, value, unit, level, word }, ... }、cols（預設：寬 ≥ 640 三欄、≥ 160 兩欄、其他一欄）、rows（預設 2；卡片多時自動加列，每格不低於約 130 px 高）、render
-- 數字最大約 4 個字元（超過會縮字）；元素不夠時卡片外框由粗框退成細框，再不夠就丟掉尾端的卡片。
function L.card_grid(spec, o)
  o = o or {}
  local cards = o.cards or {}
  local geo = grid_geometry(spec, #cards, o)
  local best_P, best_shown
  -- 先試粗框；全部放不下（元素不夠）就整體改細框；細框還不夠才丟尾端的卡片
  for _, thick in ipairs({ true, false }) do
    local P = new_painter(spec, o)
    local shown = 0
    for i, c in ipairs(cards) do
      if i > geo.cols * geo.rows then break end
      local x = geo.m + ((i - 1) % geo.cols) * (geo.cw + geo.g)
      local y = geo.m + ((i - 1) // geo.cols) * (geo.ch + geo.g)
      local list = {}
      draw_card(P, list, x, y, geo.cw, geo.ch, c, thick)
      if not P.commit(list) then break end
      shown = i
    end
    best_P, best_shown = P, shown
    if shown >= min(#cards, geo.cols * geo.rows) then break end
  end
  return best_P.scene(), { shown = best_shown, cols = geo.cols, rows = geo.rows }
end

function L.card_grid_capacity(spec, o)
  o = o or {}
  local cards = {}
  for i = 1, 12 do cards[i] = { title = "TITLE", value = "88.8", unit = "UN", level = "ok" } end
  local _, info = L.card_grid(spec, { render = o.render, cols = o.cols, rows = o.rows, cards = cards })
  return info.shown
end

-- ================================================================ 主卡＋清單

local function hero_regions(spec, s)
  local W, H = spec.width, spec.height
  local m, gap = I.margin(spec), max(3, round(24 * s))
  if W >= 480 and W >= 1.2 * H then
    local hw = floor((W - 2 * m - gap) * 0.51)
    return { x = m, y = m, w = hw, h = H - 2 * m },
           { x = m + hw + gap, y = m, w = W - m - (m + hw + gap), h = H - 2 * m }, "side"
  end
  local hh = round((H - 2 * m - gap) * 0.42)
  return { x = m, y = m, w = W - 2 * m, h = hh },
         { x = m, y = m + hh + gap, w = W - 2 * m, h = H - 2 * m - hh - gap }, "stack"
end

local function draw_hero(P, list, r, hero)
  local line = max(1, round(3 * P.s))
  P.frame(list, r.x, r.y, r.w, r.h, line, true)
  local pad = max(4, round(r.h * 0.055))
  local iw = r.w - 2 * pad
  local lines = {}
  for _, l in ipairs(hero.lines or {}) do lines[#lines + 1] = l end
  local color = hero.level and P.lc[hero.level] or P.fg
  local word, wascii
  if hero.word then word = hero.word
  elseif hero.level and LEVEL_WORDS[hero.level] then word, wascii = LEVEL_WORDS[hero.level][1], LEVEL_WORDS[hero.level][2] end
  for nl = #lines, 0, -1 do
    for _, f in ipairs({ 1, 0.9, 0.8, 0.7, 0.6 }) do
      local hh = r.h * f
      local wt = word and P.fit(word, hh * 0.065, iw)
      local padx = max(3, round(hh * 0.037))
      local chip_h = wt and (wt.h + max(4, round(hh * 0.03))) or 0
      local title = hero.title and P.fit(hero.title, hh * 0.083, iw - (wt and (wt.w + 2 * padx + pad) or 0))
      local gap = max(2, round(hh * 0.045))
      local lit = {}
      for i = 1, nl do lit[i] = P.fit(lines[i], hh * 0.083, iw) end
      local lines_h = 0
      for _, it in ipairs(lit) do lines_h = lines_h + it.h + gap end
      local rule_t = max(1, round(3 * P.s * f))
      if nl > 0 then lines_h = lines_h + rule_t + gap end
      local top_h = max(title and title.h or 0, chip_h)
      local vpx = hh * 0.278
      local v, u
      for _ = 1, 4 do
        v = P.fit(hero.value, vpx, 100000)
        u = hero.unit and P.fit(hero.unit, vpx * 0.37, 100000)
        if not v then break end
        local tw = v.w + (u and (gap + u.w) or 0)
        if tw <= iw then break end
        vpx = vpx * iw / tw * 0.98
      end
      local room = r.h - 2 * pad - top_h - lines_h - 2 * gap
      if v and v.h <= room or (not v and room > 0) then
        local ty = r.y + pad + round(hh * 0.02)
        if title then P.put(list, title, P.fg, { x = r.x + pad, mid = ty + top_h // 2 }) end
        if wt then chip(P, list, r.x + r.w - pad - wt.w - 2 * padx, ty + (top_h - chip_h) // 2, wt, color, padx, chip_h) end
        local yb = r.y + r.h - pad
        for i = nl, 1, -1 do
          P.put(list, lit[i], P.fg, { x = r.x + pad, bottom = yb })
          yb = yb - lit[i].h - gap
        end
        local region_top, region_bot = ty + top_h + gap, yb
        if nl > 0 then
          P.rule(list, r.x + pad, yb + gap - rule_t - (gap // 2), iw, rule_t)
          region_bot = yb + gap - rule_t - (gap // 2) - gap
        end
        if v then
          local box = P.put(list, v, P.fg, { x = r.x + pad, mid = (region_top + region_bot) // 2 })
          if u then P.put(list, u, P.fg, { x = box.x1 + gap, bottom = box.y1 }) end
        end
        return nl
      end
    end
  end
  return 0
end

local function draw_list(P, r, o)
  local s = P.s
  local rows = o.rows or {}
  local y = r.y
  local list = {}
  local line = max(1, round(3 * s))
  local title = o.title and P.fit(o.title, 32 * s, r.w)
  if title then
    P.put(list, title, P.fg, { x = r.x, top = y + round(6 * s) })
    y = y + round(6 * s) + title.h + round(10 * s)
    P.rule(list, r.x, y, r.w, line)
    y = y + line + round(8 * s)
  end
  P.commit(list)
  local avail = r.y + r.h - y
  local minp, maxp = max(round(52 * s), 22), max(round(62 * s), 24)
  local n = min(#rows, max(0, avail // minp))
  if n == 0 then return 0 end
  local pitch = clamp(avail // n, minp, maxp)
  local px = max(MIN_PX, round(pitch * 0.5))
  local d = max(8, round(pitch * 0.43))
  local gap = max(3, round(pitch * 0.2))
  local shown = 0
  for i = 1, n do
    local row = rows[i]
    local ry = y + (i - 1) * pitch
    local mid = ry + pitch // 2
    list = {}
    local state = P.fit(row.state, px, r.w // 2)
    local lx = r.x + d + gap
    local label = P.fit(row.label, px, r.w - (lx - r.x) - (state and (state.w + gap) or 0))
    local c = row.level and P.lc[row.level]
    P.dot(list, r.x + 2, mid - d // 2, d, c or P.fg, c ~= nil)
    if label then P.put(list, label, P.fg, { x = lx, mid = mid }) end
    if state then P.put(list, state, P.fg, { right = r.x + r.w, mid = mid }) end
    if i < n then P.rect(list, r.x, ry + pitch - 1, r.w, 1, P.fg, true) end
    if not P.commit(list) then break end
    shown = i
  end
  return shown
end

-- 主卡＋清單：一張大卡（標題、大數字、單位、狀態、幾行副資訊）＋一串狀態清單（圓點＋名稱＋狀態字）。
-- 寬螢幕左右並排；窄的（直式、小螢幕）上下堆疊。
-- opts：hero = { title, value, unit, level, word, lines = { "濕度 58%", ... } }
--       title（清單標題）、rows = { { label, state, level = "ok"|"warn"|"bad"|nil（nil＝空心圓點，表示關閉／沒有狀態） }, ... }、render
function L.hero_list(spec, o)
  o = o or {}
  local P = new_painter(spec, o)
  local hr, lr = hero_regions(spec, P.s)
  local list = {}
  local lines_shown = 0
  if o.hero then
    lines_shown = draw_hero(P, list, hr, o.hero)
    P.commit(list)
  end
  local shown = draw_list(P, lr, o)
  return P.scene(), { shown = shown, hero_lines = lines_shown }
end

function L.hero_list_capacity(spec, o)
  o = o or {}
  local rows = {}
  for i = 1, 12 do rows[i] = { label = "LABEL", state = "STATE", level = "ok" } end
  local _, info = L.hero_list(spec, { render = o.render, title = "TITLE", rows = rows,
                                      hero = { title = "T", value = "8.8", unit = "U", level = "ok", lines = { "L1", "L2" } } })
  return info.shown
end

-- ================================================================ 頁首＋橫條清單（大螢幕版）

-- 為什麼不沿用 bar_list：bar_list 的標籤與說明只有內建 ASCII 字級（說明是 12 px 小字），沒有中文遮罩的路徑；
-- 這個版面的每個字都走 render，條跟著列高放大，列數少時字更大。
local function bar_rows(P, o, top)
  local s = P.s
  local rows = o.rows or {}
  local avail = P.H - P.m - top
  local minp = max(round(60 * s), 30)
  local n = min(#rows, max(0, avail // minp))
  return n, avail, minp
end

function L.bar_panel(spec, o)
  o = o or {}
  local P = new_painter(spec, o)
  local s, m, W = P.s, P.m, P.W
  local list = {}
  local top = m
  if o.title or o.right then
    local title = o.title and P.fit(o.title, 40 * s, W - 2 * m)
    local right = o.right and P.fit(o.right, 28 * s, W // 2 - m)
    if title then P.put(list, title, P.fg, { x = m, top = m + round(2 * s) }) end
    if right then P.put(list, right, P.fg, { right = W - m, top = m + round(10 * s) }) end
    local hb = max(title and title.h or 0, right and (right.h + round(8 * s)) or 0)
    local rt = max(1, round(3 * s))
    P.rule(list, m, m + hb + round(14 * s), W - 2 * m, rt)
    top = m + hb + round(14 * s) + rt + round(18 * s)
  end
  P.commit(list)
  local n, avail, minp = bar_rows(P, o, top)
  local rows = o.rows or {}
  if n == 0 then return P.scene(), { shown = 0 } end
  local pitch = clamp(avail // n, minp, round(80 * s))
  local r = pitch / 72
  local lpx, vpx, dpx = 30 * r, 34 * r, 26 * r
  local bar_h = max(6, round(22 * r))
  local line = max(1, round(2 * r))
  -- 數字欄寬：取最寬的數字
  local vit, vw = {}, 0
  for i = 1, n do
    vit[i] = P.fit(rows[i].value_text, vpx, W // 3)
    vw = max(vw, vit[i] and vit[i].w or 0)
  end
  local gap = max(4, round(24 * r))
  local shown = 0
  for i = 1, n do
    local row = rows[i]
    local ry = top + (i - 1) * pitch
    list = {}
    local detail = row.detail and P.fit(row.detail, dpx, W // 2 - m)
    local dright = W - m - vw - gap
    if detail and detail.lossy then detail = nil end     -- 只剩 ASCII 殘字的說明不要畫
    local lnat = P.fit(row.label, lpx, 100000)
    -- 窄螢幕：名稱加說明放不下就先丟說明（名稱和數字比較重要），不要把字縮到看不見
    if detail and lnat and lnat.w + gap + detail.w > dright - m then detail = nil end
    local label = P.fit(row.label, lpx, dright - m - (detail and (detail.w + gap) or 0))
    if label then P.put(list, label, P.fg, { x = m, top = ry }) end
    if vit[i] then
      P.put(list, vit[i], row.level == "bad" and P.lc.bad or P.fg, { right = W - m, top = ry - round(3 * r) })
    end
    if detail then P.put(list, detail, P.fg, { right = dright, top = ry + round(2 * r) }) end
    local by = ry + round(42 * r)
    local bw = W - 2 * m
    P.rect(list, m, by, bw, bar_h, P.fg, false)
    if line > 1 or bar_h > 12 then P.rect(list, m + 1, by + 1, bw - 2, bar_h - 2, P.fg, false) end
    if type(row.value) == "number" then
      local inset = line + max(1, round(2 * r))
      local v = clamp(row.value, 0, 100)
      local fw = round((bw - 2 * inset) * v / 100)
      if v > 0 and fw < 1 then fw = 1 end
      P.rect(list, m + inset, by + inset, fw, bar_h - 2 * inset, P.lc[row.level or "ok"] or P.fg, true)
    end
    if not P.commit(list) then break end
    shown = i
  end
  return P.scene(), { shown = shown }
end

function L.bar_panel_capacity(spec, o)
  o = o or {}
  local rows = {}
  for i = 1, 12 do rows[i] = { label = "LABEL", value = 50, value_text = "50%", detail = "DETAIL", level = "ok" } end
  local _, info = L.bar_panel(spec, { render = o.render, title = "TITLE", right = "RIGHT", rows = rows })
  return info.shown
end

-- ================================================================ 今日

-- 大字今日：日期大字（＋星期）、今天的行程（時間＋內容，下一個用黃底標出）、一則紅底提醒。
-- opts：date、weekday、items = { { time = "09:30", text = "牙醫回診", next = true }, ... }、reminder、render
function L.today(spec, o)
  o = o or {}
  local P = new_painter(spec, o)
  local W, H, m = P.W, P.H, P.m
  local items = o.items or {}
  local result
  for _, f in ipairs({ 1, 0.85, 0.7, 0.6 }) do
    local s = P.s * f
    local gap = round(16 * s)
    local wd = o.weekday and P.fit(o.weekday, 52 * s, W // 2 - m)
    local date = o.date and P.fit(o.date, min(104 * s, H * 0.22), W - 2 * m - (wd and (wd.w + gap) or 0))
    local y = m + round(4 * s)
    local rule_y
    if date or wd then
      rule_y = y + max(date and date.h or 0, wd and wd.h or 0) + round(16 * s)
    else
      rule_y = y
    end
    local rt = max(1, round(3 * s))
    local rem = o.reminder and P.fit(o.reminder, 36 * s, W - 2 * m - 2 * round(20 * s))
    local rh = rem and max(rem.h + 2 * round(17 * s), round(68 * s)) or 0
    local ipx = 38 * s
    local items_top = rule_y + rt + round(16 * s)
    local bottom = H - m - (rem and (rh + gap) or 0)
    local avail = bottom - items_top
    local minp = max(ceil(ipx * 1.3), 20)
    local n = min(#items, max(0, avail // minp))
    result = { f = f, s = s, gap = gap, wd = wd, date = date, y = y, rule_y = rule_y, rt = rt, rem = rem, rh = rh, ipx = ipx,
               items_top = items_top, avail = avail, minp = minp, n = n }
    if n >= min(#items, 3) then break end
  end
  local r = result
  local list = {}
  if r.date then P.put(list, r.date, P.fg, { x = m, top = r.y }) end
  if r.wd then
    P.put(list, r.wd, P.fg, { right = W - m, bottom = r.y + (r.date and r.date.h or r.wd.h) })
  end
  if r.date or r.wd then P.rule(list, m, r.rule_y, W - 2 * m, r.rt) end
  P.commit(list)
  local shown = 0
  if r.n > 0 then
    local pitch = clamp(r.avail // r.n, r.minp, round(60 * r.s))
    local tit, tw = {}, 0
    for i = 1, r.n do
      tit[i] = P.fit(items[i].time, r.ipx, W // 3)
      tw = max(tw, tit[i] and tit[i].w or 0)
    end
    local px0 = round(14 * r.s)
    local x2 = m + px0 + tw + round(66 * r.s)
    local hl = P.lc.warn
    for i = 1, r.n do
      local it = items[i]
      local mid = r.items_top + (i - 1) * pitch + pitch // 2
      list = {}
      if it.next and tit[i] then
        P.rect(list, m, mid - pitch // 2 + max(1, pitch // 14), tw + 2 * px0, pitch - 2 * max(1, pitch // 14), hl, true, P.radius())
      end
      if tit[i] then
        P.put(list, tit[i], (it.next and P.on(hl)) or P.fg, { x = m + px0, mid = mid })
      end
      local txt = it.text and P.fit(it.text, r.ipx, W - m - x2)
      if txt then P.put(list, txt, P.fg, { x = x2, mid = mid }) end
      if not P.commit(list) then break end
      shown = i
    end
  end
  if r.rem then
    list = {}
    P.rect(list, m, H - m - r.rh, W - 2 * m, r.rh, P.lc.bad, true, P.radius())
    P.put(list, r.rem, P.on(P.lc.bad), { x = m + round(20 * r.s), mid = H - m - r.rh // 2 })
    P.commit(list)
  end
  return P.scene(), { shown = shown, reminder = r.rem ~= nil }
end

function L.today_capacity(spec, o)
  o = o or {}
  local items = {}
  for i = 1, 12 do items[i] = { time = "00:00", text = "ITEM" } end
  local _, info = L.today(spec, { render = o.render, date = "00", weekday = "00", items = items, reminder = o.reminder == false and nil or "REMINDER" })
  return info.shown
end

-- 給 layout_photo_half.lua（半照片＋資訊的版面）共用的畫家與照片區；app 不要直接用。
I.panels = { new_painter = new_painter, draw_photo = draw_photo }
