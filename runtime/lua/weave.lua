-- weave 模組：app 看到的 API。由 weave-rt 在沙箱裡載入，P 是 C 端給的原語（send／now／app／quit）。
-- 協程模型：主程式和每個回呼各是一個協程；呼叫方法（:show() 之類）和 weave.sleep 會讓出，
-- 等到回覆或時間到才繼續，這段時間其他回呼照常執行。
local P = ...

local weave = {}
local co_create, co_resume, co_yield = coroutine.create, coroutine.resume, coroutine.yield
local co_status, co_isyieldable = coroutine.status, coroutine.isyieldable

local handles = {}       -- handle -> cap 物件
local subs = {}          -- "handle:name" -> { fn... }
local calls = {}         -- call id -> 等回覆的協程
local sleepers = {}      -- { at=, co=, n= }，依 at、n 排序
local needs = {}         -- need 名稱 -> 已建好的值（物件、陣列或 nil）
local next_id, next_n = 0, 0

local function report(where, err)
  P.send({ op = "error", where = where, msg = tostring(err) })
end

-- 推進一個協程到下一次讓出
local labels = setmetatable({}, { __mode = "k" })
local function step(co, ...)
  local ok, req = co_resume(co, ...)
  if not ok then
    report(labels[co] or "?", req)
    return
  end
  if co_status(co) == "dead" then return end
  if type(req) ~= "table" then
    report(labels[co] or "?", "回呼不可以自己呼叫 coroutine.yield")
    return
  end
  if req.kind == "call" then
    calls[req.id] = co
  elseif req.kind == "sleep" then
    next_n = next_n + 1
    local entry = { at = req.at, co = co, n = next_n }
    local pos = #sleepers + 1
    for i, e in ipairs(sleepers) do
      if entry.at < e.at then pos = i break end
    end
    table.insert(sleepers, pos, entry)
  end
end

local function spawn(fn, label, ...)
  local co = co_create(fn)
  labels[co] = label
  step(co, ...)
end

-- ---------------------------------------------------------------- 對外 API

function weave.log(...)
  local t = {}
  for i = 1, select("#", ...) do t[i] = tostring((select(i, ...))) end
  local msg = table.concat(t, " ")
  if #msg > 2000 then msg = msg:sub(1, 2000) .. "…" end
  P.send({ op = "log", msg = msg })
end

print = weave.log       -- print 會弄壞和 Hub 的協定，改成寫進 trace

-- 單調時鐘（秒）。只拿來算「過了多久」，不是日期時間（沙箱沒有 os.time）；要日期時間找提供者要。
function weave.now()
  return P.now()
end

function weave.sleep(seconds)
  if type(seconds) ~= "number" or seconds < 0 then error("weave.sleep 要一個非負的秒數", 2) end
  if not co_isyieldable() then error("weave.sleep 只能在主程式或回呼裡呼叫", 2) end
  co_yield({ kind = "sleep", at = P.now() + seconds })
end

function weave.every(period, fn)
  if type(period) ~= "number" or period <= 0 then error("weave.every 要一個正的秒數", 2) end
  if type(fn) ~= "function" then error("weave.every 的第二個參數要是函式", 2) end
  spawn(function()
    while true do
      weave.sleep(period)
      local ok, err = pcall(fn)
      if not ok then report("every", err) end
    end
  end, "every")
end

-- ---------------------------------------------------------------- 設定變了（weave.on_settings）

-- app 的設定（weave.settings）在 app 跑著的時候被改了（裝置上的設定頁、Hub 的 weave deploy set）：系統送一則 settings 訊息，
-- weave.settings 原地換成新的整份值（手上拿著它的 app 不用重新取），再依註冊的順序呼叫 fn(新值)。Hub 目前改設定是重啟 app，不送這則；
-- 裝置上的 app 兩個入口都用同一個函式，所以寫法一樣。fn 是一般的回呼（可以呼叫能力、可以睡）。
local settings_handlers = {}

function weave.on_settings(fn)
  if type(fn) ~= "function" then error("weave.on_settings(fn)：fn 要是函式", 2) end
  settings_handlers[#settings_handlers + 1] = fn
end

-- ---------------------------------------------------------------- 持久化（weave.store）

-- app 自己的小設定，Hub 重啟之後還在：Hub 端每個 app 一個 JSON 檔（見 hub/apphost.py）。get 讀的是啟動時 Hub 送來的快取，不等 Hub；
-- set 先改快取再通知 Hub 寫檔（寫失敗只進 trace，app 這一輪照用新值）。值只能是 布林、數字、字串，或這些組成的表（深度最多 6、整份檔最大 256 KB）；
-- set(key, nil) 是刪掉。拿到的表是複本，改它不會動到存的東西。沒有 Hub 的存放處（沙箱、測試）時，值只活到 app 結束。
local STORE_MAX_DEPTH = 6
local store_data = {}

local function store_check(v, depth)
  local t = type(v)
  if t == "boolean" or t == "string" then return true end
  if t == "number" then return v == v and v ~= math.huge and v ~= -math.huge end
  if t ~= "table" then return false end
  if depth > STORE_MAX_DEPTH then return false end
  for k, x in pairs(v) do
    if type(k) ~= "string" and math.type(k) ~= "integer" then return false end
    if not store_check(x, depth + 1) then return false end
  end
  return true
end

local function store_copy(v)
  if type(v) ~= "table" then return v end
  local out = {}
  for k, x in pairs(v) do out[k] = store_copy(x) end
  return out
end

weave.store = {}

function weave.store.get(key)
  if type(key) ~= "string" then error("weave.store.get 的 key 要是字串", 2) end
  return store_copy(store_data[key])
end

function weave.store.set(key, value)
  if type(key) ~= "string" or #key == 0 or #key > 64 or key:find("[^%w_.:-]") then
    error("weave.store.set 的 key 要是 1 到 64 個英數字或 _ . : -", 2)
  end
  if value ~= nil and not store_check(value, 1) then
    error("weave.store.set 的值只能是布林、數字、字串或它們組成的表（深度最多 " .. STORE_MAX_DEPTH .. "）", 2)
  end
  store_data[key] = store_copy(value)
  P.send({ op = "store_set", key = key, value = value })
end

local function call(cap, method, argnames, ...)
  if not co_isyieldable() then error("方法只能在主程式或回呼裡呼叫", 3) end
  if not cap.online then
    return { ok = false, error = "offline: 這個能力已經不在能力池裡了", rpc_error = true }
  end
  local n = select("#", ...)
  if n > #argnames then
    error(string.format("%s 最多接受 %d 個參數（%s）", method, #argnames, table.concat(argnames, ", ")), 3)
  end
  local vals = { ... }
  local args = {}
  for i, name in ipairs(argnames) do args[name] = vals[i] end
  next_id = next_id + 1
  local id = next_id
  P.send({ op = "call", id = id, handle = cap._handle, method = method, args = args })
  local reply = co_yield({ kind = "call", id = id })
  if reply.ok then
    local r = reply.result
    if type(r) ~= "table" then r = {} end
    if r.ok == nil then r.ok = true end
    return r
  end
  return { ok = false, error = reply.error or "unknown", rpc_error = true }
end

local CapMethods = {}
function CapMethods.on(self, name, fn)
  if type(fn) ~= "function" then error("on(name, fn)：fn 要是函式", 2) end
  if not self._data[name] then
    error(string.format("%s 沒有數據點 %s（有：%s）", self.kind, tostring(name),
      next(self._data) and table.concat(self._datalist, ", ") or "無"), 2)
  end
  local key = self._handle .. ":" .. name
  if not subs[key] then
    subs[key] = {}
    P.send({ op = "subscribe", handle = self._handle, name = name })
  end
  table.insert(subs[key], fn)
end
local CapMeta = { __index = CapMethods }

local function build_cap(c)
  local cap = setmetatable({
    _handle = c.handle, node = c.node, id = c.id, kind = c.kind, spec = c.spec,
    online = true, _data = {}, _datalist = {},
  }, CapMeta)
  for _, d in ipairs(c.data or {}) do
    cap._data[d] = true
    cap._datalist[#cap._datalist + 1] = d
  end
  for mname, argnames in pairs(c.methods or {}) do
    if CapMethods[mname] == nil then
      cap[mname] = function(self, ...) return call(self, mname, argnames, ...) end
    end
  end
  handles[c.handle] = cap
  return cap
end

function weave.need(name)
  local v = needs[name]
  if v == nil and not needs["\0" .. name] then
    error("app.toml 沒有宣告需要 " .. tostring(name), 2)
  end
  return v
end

-- ---------------------------------------------------------------- 給 weave-rt 的主迴圈用

function weave._on_message(msg)
  local op = msg.op
  if op == "init" then
    weave.metrics = msg.metrics or {}
    weave.settings = msg.settings or {}
    weave.app_id = msg.app
    for k, v in pairs(msg.store or {}) do store_data[k] = v end
    for name, n in pairs(msg.needs or {}) do
      needs["\0" .. name] = true
      local built = {}
      for _, c in ipairs(n.caps) do built[#built + 1] = build_cap(c) end
      if #built == 0 then
        needs[name] = nil
      elseif n.count == "one" then
        needs[name] = built[1]
      else
        needs[name] = built
      end
    end
    local main, err = P.app()
    if not main then
      report("load", err)
      return
    end
    spawn(main, "main")
  elseif op == "settings" then
    local cur = weave.settings
    for k in pairs(cur) do cur[k] = nil end
    for k, v in pairs(msg.settings or {}) do cur[k] = v end
    for _, fn in ipairs(settings_handlers) do spawn(fn, "on_settings", cur) end
  elseif op == "data" then
    local list = subs[tostring(msg.handle) .. ":" .. tostring(msg.name)]
    if list then
      for _, fn in ipairs(list) do spawn(fn, "on:" .. tostring(msg.name), msg.value) end
    end
  elseif op == "reply" then
    local co = calls[msg.id]
    if co then
      calls[msg.id] = nil
      step(co, msg)
    end
  elseif op == "lost" then
    local cap = handles[msg.handle]
    if cap then cap.online = false end
  elseif op == "found" then
    -- 先前消失的能力回到能力池（例如會睡覺的節點醒來重新連上）；同一個 handle 繼續可用
    local cap = handles[msg.handle]
    if cap then cap.online = true end
  elseif op == "advance" then
    -- 只有 weave-rt --virtual-clock 才有：時鐘往前撥 seconds 秒，途中到期的睡眠依時間順序、
    -- 各自在它到期的那一刻醒來（一次撥很久也不會漏掉中間的週期）。
    if not P.is_virtual() then
      report("advance", "不是 --virtual-clock 模式，忽略 advance")
      return
    end
    local target = P.now() + (tonumber(msg.seconds) or 0)
    while sleepers[1] and sleepers[1].at <= target do
      local e = table.remove(sleepers, 1)
      P.set_now(e.at)
      step(e.co)
    end
    P.set_now(target)
  elseif op == "quit" then
    P.quit()
  end
end

function weave._timeout()
  local e = sleepers[1]
  if not e then return nil end
  local d = e.at - P.now()
  return d > 0 and d or 0
end

function weave._tick()
  local now = P.now()
  while sleepers[1] and sleepers[1].at <= now do
    local e = table.remove(sleepers, 1)
    step(e.co)
  end
end

return weave
