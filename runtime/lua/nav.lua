-- weave.nav：點選判定與翻頁（hit、pager）。給 weave.layout（Hub 與裝置上的 app 用的 weave.layout.hit／pager）和 weave.ui（ui:hit、ui:tap）共用的一份；
-- app 不直接用它，用 weave.layout.hit／weave.layout.pager。獨立成一個小檔，是為了讓只要點選判定的 weave.ui 不必連整個 weave.layout 一起載入。
local weave = ...
local N = {}

-- ================================================================ 點選判定與翻頁
--
-- 觸控的「點到哪一格」和實體鍵的翻頁，Hub 與裝置上的 app 共用（SPEC-METALIO §11-4；不用 LVGL，由這裡補）。

-- hit(regions, x, y)：regions 是 { {x=, y=, w=, h=, id=, z=（選用）}, ... }；回傳被點到的那一格（整個表，沒有就 nil）。
-- 一格涵蓋 x..x+w-1、y..y+h-1（右下角那一點算在裡面，x+w 那一點不算）。重疊時取最上層：z 大的在上，z 一樣取清單裡比較後面的（後畫的蓋在上面）。
function N.hit(regions, x, y)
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
-- 鍵的慣例（SPEC §11-4）：prev 一下＝上一頁，next 一下＝下一頁。
-- p:key(name, code)：name 是 "prev"／"next"，只有 code 是 "click" 才翻頁；回傳 changed（頁碼有沒有變）和 edge：
--   在第一頁又按上一頁＝"first"、在最後一頁又按下一頁＝"last"（呼叫端可以拿來「回上一層」或「到下一個畫面」）；其他是 nil。
local Pager = {}
Pager.__index = Pager

function N.pager(o)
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
  if code ~= "click" then return false, nil end   -- 長按等其他事件不翻頁（系統層沒有長按的額外功能；細節操作由 app 自己定義）
  if name == "prev" then
    if self.page == 1 then return false, "first" end
    return self:jump(self.page - 1), nil
  elseif name == "next" then
    if self.page == self:pages() then return false, "last" end
    return self:jump(self.page + 1), nil
  end
  return false, nil
end

weave.nav = N
return N
