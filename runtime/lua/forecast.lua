-- weave.forecast：把 ha.entity.forecast（每日預報）整理成版面要的字串。純函式，沒有時鐘、沒有全域狀態；E1002 家用版面（相框浮窗、B2）共用。
-- 時間一律由呼叫端給：today 用 F.today(now, utc_offset_minutes)（forecast 回的 now 與 utc_offset_minutes），日期與星期是 civil 日期算出來的，沒有 os.time。
-- 慢刷原則（E1002 最快 30 分鐘才更新一次，刷一次 20 秒）：只放日期、預報（狀況、高低溫、雨量）、低電量，不放時鐘與「現在」的溫度。
-- zh＝true（有 raster.text）用中文，false 退回 ASCII（版面只收 ASCII 時用）。
local weave = ...
local F = {}
local floor = math.floor

local function round(x) return floor(x + 0.5) end

-- HA 的天氣狀況代碼 → { 中文, 英文 }
local CONDITIONS = {
  ["clear-night"] = { "晴夜", "CLEAR" }, cloudy = { "陰", "CLOUDY" }, exceptional = { "異常", "ALERT" }, fog = { "霧", "FOG" },
  hail = { "冰雹", "HAIL" }, lightning = { "雷", "STORM" }, ["lightning-rainy"] = { "雷雨", "STORM" }, partlycloudy = { "多雲", "PARTLY CLOUDY" },
  pouring = { "大雨", "HEAVY RAIN" }, rainy = { "雨", "RAIN" }, snowy = { "雪", "SNOW" }, ["snowy-rainy"] = { "雨夾雪", "SLEET" },
  sunny = { "晴", "SUNNY" }, windy = { "有風", "WINDY" }, ["windy-variant"] = { "有風", "WINDY" },
}
local WEEKDAY_ZH = { [0] = "日", "一", "二", "三", "四", "五", "六" }          -- 0 = 星期日
local WEEKDAY_EN = { [0] = "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" }

function F.condition(cond, zh)
  local c = CONDITIONS[cond]
  if not c then return nil end
  return zh and c[1] or c[2]
end

-- 西元 y-m-d 距 1970-01-01 的天數（civil，公式通用）
local function days_from_civil(y, m, d)
  if m <= 2 then y = y - 1 end
  local era = (y >= 0 and y or y - 399) // 400
  local yoe = y - era * 400
  local doy = (153 * (m + (m > 2 and -3 or 9)) + 2) // 5 + d - 1
  local doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
  return era * 146097 + doe - 719468
end

local function civil_from_days(z)
  z = z + 719468
  local era = (z >= 0 and z or z - 146096) // 146097
  local doe = z - era * 146097
  local yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
  local y = yoe + era * 400
  local doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
  local mp = (5 * doy + 2) // 153
  local d = doy - (153 * mp + 2) // 5 + 1
  local m = mp + (mp < 10 and 3 or -9)
  return m <= 2 and y + 1 or y, m, d
end

-- 0＝星期日 … 6＝星期六
local function weekday_of(days) return (days + 4) % 7 end

-- HA 的 datetime（"2026-11-23T04:00:00+00:00"）→ 本地那一天（距 1970-01-01 的天數）；格式不對回 nil。
-- 真的 HA 給的是 UTC 時間（每天中午 12:00 本地＝04:00+00:00），所以不能直接用前 10 個字當日期：有時間和時區的就換成 epoch 再用 utc_offset_minutes 換成本地日期；
-- 只有日期、沒有時間（"2026-11-23"）或沒有時區的，前 10 個字就是本地日期。
function F.day_of(datetime, utc_offset_minutes)
  local s = tostring(datetime or "")
  local y, m, d = s:match("^(%d%d%d%d)-(%d%d)-(%d%d)")
  if not y then return nil end
  local days = days_from_civil(tonumber(y), tonumber(m), tonumber(d))
  local hh, mm = s:match("^%d%d%d%d%-%d%d%-%d%d[T ](%d%d):(%d%d)")
  if not hh or not utc_offset_minutes then return days end
  local tz = s:match("[T ]%d%d:%d%d[:%d%.]*(.*)$")                -- 時間後面的時區：Z、+08:00、-0500、沒有
  local off
  if tz == "Z" then
    off = 0
  else
    local sign, th, tm = tz:match("^([%+%-])(%d%d):?(%d%d)$")
    if not sign then return days end
    off = (tonumber(th) * 60 + tonumber(tm)) * (sign == "-" and -1 or 1)
  end
  local utc_minutes = days * 1440 + tonumber(hh) * 60 + tonumber(mm) - off
  return (utc_minutes + utc_offset_minutes) // 1440
end

-- 本地「今天」（距 1970-01-01 的天數）：now 是提供者的 epoch 秒、utc_offset_minutes 是它的時區
function F.today(now, utc_offset_minutes)
  if type(now) ~= "number" then return nil end
  return (now + (utc_offset_minutes or 0) * 60) // 86400
end

function F.date_text(day, zh)
  local _, m, d = civil_from_days(day)
  if zh then return m .. "月" .. d .. "日" end
  return string.format("%02d/%02d", m, d)
end

function F.weekday_text(day, zh)
  local w = weekday_of(day)
  return zh and ("星期" .. WEEKDAY_ZH[w]) or WEEKDAY_EN[w]
end

-- 清單用的短標籤：今天、明天，之後是「週三」
function F.day_label(day, today, zh)
  local n = day - today
  if n == 0 then return zh and "今天" or "TODAY" end
  if n == 1 then return zh and "明天" or "TOMORROW" end
  local w = weekday_of(day)
  return zh and ("週" .. WEEKDAY_ZH[w]) or WEEKDAY_EN[w]
end

-- 預報（forecast 的 days，加 forecast 回的 utc_offset_minutes）→ 從今天起（含）的前 n 天：{ day =, cond =, high =, low =, rain = }，日期遞增；今天以前的丟掉；沒有今天的預報回 {}（不拿別天充數）
function F.from_today(days, today, n, utc_offset_minutes)
  local out = {}
  if type(days) ~= "table" or not today then return out end
  for _, d in ipairs(days) do
    local day = F.day_of(d.datetime, utc_offset_minutes)
    if day and day >= today and #out < n then
      out[#out + 1] = { day = day, cond = d.condition, high = d.temperature, low = d.templow, rain = d.precipitation }
    end
  end
  if #out == 0 or out[1].day ~= today then return {} end
  return out
end

function F.temp_text(v)
  if type(v) ~= "number" then return nil end
  return round(v) .. "°"
end

-- 高／低溫：「26°/19°」；只有一邊就只寫那一邊
function F.range_text(high, low)
  local h, l = F.temp_text(high), F.temp_text(low)
  if h and l then return h .. "/" .. l end
  return h or l
end

-- 雨量（毫米）。不到 0.5 毫米當作沒雨（回 nil）
function F.rain_text(mm, zh)
  if type(mm) ~= "number" or mm < 0.5 then return nil end
  local v = math.max(1, round(mm))
  return zh and string.format("降雨 %d mm", v) or string.format("RAIN %d mm", v)
end

-- 清單用的雨量：「4 mm」（不到 0.5 毫米回 nil）
function F.rain_mm_text(mm)
  if type(mm) ~= "number" or mm < 0.5 then return nil end
  return string.format("%d mm", math.max(1, round(mm)))
end

-- 低電量門檻（％）：低於這個才顯示
F.LOW_BATTERY = 20

function F.battery_low(pct)
  return type(pct) == "number" and pct < F.LOW_BATTERY
end

function F.battery_text(pct, zh)
  if type(pct) ~= "number" then return nil end
  return string.format(zh and "電量 %d%%" or "BATT %d%%", round(pct))
end

-- 簽名：把一串欄位（可以有 nil）接成一個字串；app 比這個字串，沒變就不重畫
function F.signature(...)
  local parts = {}
  for i = 1, select("#", ...) do parts[i] = tostring((select(i, ...))) end
  return table.concat(parts, "|")
end

weave.forecast = F
