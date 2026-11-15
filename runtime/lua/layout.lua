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

weave.layout = L
return L
