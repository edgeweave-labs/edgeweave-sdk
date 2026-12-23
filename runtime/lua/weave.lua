-- weave 模組：app 看到的 API。由 weave-rt 在沙箱裡載入，P 是 C 端給的原語（send／now／app／quit）。
-- 協程模型：主程式和每個回呼各是一個協程；呼叫方法（:show() 之類）和 weave.sleep 會讓出，
-- 等到回覆或時間到才繼續，這段時間其他回呼照常執行。
local P = ...

local weave = {}
local co_create, co_yield, co_isyieldable = coroutine.create, coroutine.yield, coroutine.isyieldable

local type, rawset, pairs, ipairs, next, select, tostring, tonumber, pcall, error, setmetatable = type, rawset, pairs, ipairs, next, select, tostring, tonumber, pcall, error, setmetatable
local concat, format, sub, find, mathtype, HUGE = table.concat, string.format, string.sub, string.find, math.type, math.huge
local may_run, resume, close, ended, report, fits, SLEEP, CALL = P.may_run, P.resume, P.close, P.ended, P.report, P.fits, P.SLEEP, P.CALL

local handles = {}       -- handle -> cap 物件
local links = {}         -- cap 物件 -> { fn... }（on_link）；不放在物件上：物件是 app 的，app 改得到
local subs = {}          -- "handle:name" -> { fn... }
local needs = {}         -- need 名稱 -> 已建好的值（物件、陣列或 nil）
local next_id = 0

-- ---------------------------------------------------------------- 排程器
--
-- 和 app 的界線（docs/design/app-turn-limits.md）：app 的程式只在協程裡跑，排程器（step、run、weave._* 這幾個）只在主執行緒跑。上限的錯誤只在協程裡丟，所以排程器不會做到一半被打斷；
-- 反過來，排程器碰不到 app 的東西：不讀 app 拿得到的表、不叫 app 換得掉的全域函式（所以這個檔案用到的都在最上面先收成 local），app 的錯誤值轉成文字也在協程裡做。
--
-- 每一件要做的事是一個 task：{ fn=, arg=, label=, co=, at=, id=, period=, next= }，從頭到尾是同一張表，排在三個串列之一：ready（現在就能跑）、sleepers（依 at 排）、waiting（等回覆）。
-- 放進和拿出串列都只有一次指定（next 欄位建表時就有，不配置記憶體），所以不是整筆完成就是沒發生：weave.every 在 app 的協程裡放到一半被上限中止，不會掉東西。
-- 記憶體：排程器做到一半一定要做得完，而在 Lua 裡連叫一個函式都可能要配置，所以它在 app 的上限之外有自己的一小塊（rt_core.c 的 OWN_ROOM），app 的程式跑的時候沒有這一塊。
-- 那一塊只給它自己做事用：替 app 留著的東西（新的 task、協程）先問 fits()，app 還在上限裡才建。
local ready = { next = false }
local ready_last = ready                 -- 尾端：排進去不用走完整條（這段在主執行緒跑，沒有人會中止它）
local sleepers = { next = false }
local waiting = { next = false }

local current = false
local seen_of = false   -- task -> 它那一下觸控按的時候看到的畫面編號（訊息的 seen），只在 task 跨越多次 resume（睡眠/等待回覆）時才建（沒有 seen 的訊息不建）。剛建好的事件 task 先把 seen 放在 id 欄位（-1＝沒有；第一次跑它時才讀（那時正值只可能是 seen，不是呼叫 id），step 隨即搬進這張表並把 id 還原；task 表形狀不變，排程器的精確記帳不動）。seen 跟著事件與 task 走：defer 從排它的 task 繼承，tick/別的事件/別的 task 拿不到。
local function new_task(label, fn, arg, period)
  return { fn = fn, arg = arg, label = label, co = false, at = 0, id = -1, period = period or false, next = false }
end

local function put_ready(task)           -- 只在主執行緒叫
  ready_last.next = task
  ready_last = task
end

-- 一件事發生了，要叫 app 的 fn（只在主執行緒叫）
local function put_event(label, fn, arg, seen)
  if not fits() then error("not enough memory", 0) end
  local task = new_task(label, fn, arg)
  if seen ~= nil then task.id = seen end   -- 借 id 欄位放這一下的 seen（step 第一次跑它時搬進 seen_of 並把 id 還原）
  put_ready(task)
end

-- 時間一樣的，先排的先跑
local function put_sleeping(task, at)
  local before = sleepers
  while before.next and before.next.at <= at do before = before.next end
  task.at = at
  task.next = before.next
  before.next = task
end

-- 說一件事失敗了。錯誤可以是任何值，它的 __tostring 是 app 的程式，所以也在協程裡跑，也可能被中止
local function failed(task, err)
  if type(err) ~= "string" then
    local how, text = resume(co_create(tostring), err)
    err = how == nil and text or "?"
    if ended() then err = nil end        -- nil：說中止的原因
  end
  report(task.label, err)
end

-- 讓一個 task 跑到它下一次讓出；arg 是它等到的東西
local function step(task, arg)
  local co = task.co
  local how, what, value                 -- how：true 讓出來了、nil 跑完了、false 出錯了（what 是錯誤）
  if co or fits() then
    local fresh = not co   -- 第一次跑這件 task（co 還沒建）：id 欄位可能是事件的 seen；醒來時 id 是呼叫 id，不能誤讀
    co = co or co_create(task.fn)
    task.co = co
    current = task
    local seen = seen_of and seen_of[task] or nil   -- 這件 task 自己的 seen（事件建立時綁的、或睡著/等回覆時存著的）；0 也是合法的畫面編號
    if seen == nil and fresh and task.id >= 0 then seen = task.id seen_of = seen_of or {} seen_of[task] = seen end
    task.id = -1   -- id 還給等待回覆的呼叫用；seen 從這一刻起只住 seen_of，之後每次 resume 都從那裡讀
    weave._seen_now = seen
    if arg == nil then how, what, value = resume(co) else how, what, value = resume(co, arg) end
    current = false
    weave._seen_now = nil
  else
    how, what = false, "not enough memory"          -- 這一次失敗，不是整個排程器失敗
  end
  local over = ended()
  if how and not over and type(value) == "number" and value == value then
    if what == SLEEP then
      return put_sleeping(task, value)
    elseif what == CALL then
      task.id = value
      task.next = waiting.next
      waiting.next = task
      return
    end
  end
  if task.period then                    -- weave.every：這一次怎麼結束的都一樣，下一次照常
    task.co = false
    put_sleeping(task, P.now() + task.period)
  end
  if how == nil then
    if seen_of then seen_of[task] = nil end
    if not over then return end
  end
  -- 協程沒有好好跑完，要丟掉了：它的 <close> 變數由這裡收（在它自己的執行緒上跑，一樣有上限，不能再等待）。被上限中止的不收：app 的程式這一輪不會再跑
  if co and not over then
    local err = close(co)
    if how == false then what = err end  -- 收的時候又出錯，說後來的那一個（和 Lua 一樣）
    over = ended()
  end
  if over then
    report(task.label)                   -- 不管 app 的程式把錯誤吃掉、還是讓出來躲：這一輪是被中止的，由這裡說，說一次
  elseif how then
    report(task.label, "回呼不可以自己呼叫 coroutine.yield")
  else
    failed(task, what)
  end
  if seen_of then seen_of[task] = nil end
end

-- ready 的跑完，再依時間跑到期的（到 now 為止）。每一個開始之前先問這一輪還行不行；不行就留在串列裡，下一輪從這裡接著做。
local function run(now, on_wake)
  while true do
    local list = ready.next and ready or sleepers
    local task = list.next
    if not task or (list == sleepers and task.at > now) or not may_run() then return end
    if on_wake and list == sleepers then on_wake(task.at) end
    list.next = task.next
    if ready_last == task then ready_last = ready end
    task.next = false
    local arg = task.arg
    task.arg = nil
    step(task, arg)
  end
end

local NEVER = -HUGE                      -- run(NEVER)：只跑 ready 的

-- 只有 weave-rt --virtual-clock 才有：時鐘正在往前撥到這裡（nil＝沒有）
local advancing = nil

local function on_wake(at)
  if at > P.now() then P.set_now(at) end
end

-- 途中到期的睡眠依時間順序、各自在它到期的那一刻醒來（一次撥很久也不會漏掉中間的週期）；一輪做不完就下一輪接著撥
local function advance()
  run(advancing, on_wake)
  if not ready.next and not (sleepers.next and sleepers.next.at <= advancing) then
    P.set_now(advancing)
    advancing = nil
  end
end

-- ---------------------------------------------------------------- 對外 API

function weave.log(...)
  local t = {}
  for i = 1, select("#", ...) do t[i] = tostring((select(i, ...))) end
  local msg = concat(t, " ")
  if #msg > 2000 then msg = sub(msg, 1, 2000) .. "…" end
  P.send({ op = "log", msg = msg })
end

print = weave.log       -- print 會弄壞和 Hub 的協定，改成寫進 trace

-- 單調時鐘（秒）。只拿來算「過了多久」，不是日期時間（沙箱沒有 os.time）；要日期時間找提供者要。
function weave.now()
  return P.now()
end

function weave.sleep(seconds)
  if type(seconds) ~= "number" or not (seconds >= 0) then error("weave.sleep 要一個非負的秒數", 2) end
  if not co_isyieldable() then error("weave.sleep 只能在主程式或回呼裡呼叫", 2) end
  co_yield(SLEEP, P.now() + seconds)
end

-- 先把已經排隊的輸入都處理完，再做 fn。電子紙上每一次畫面更新都要等面板刷新，輸入在這段時間排在佇列裡：一串輸入各自只改自己的狀態、把重畫交給 defer，
-- 系統處理完這一串（同一輪）才呼叫 fn 一次，所以一串按鍵只畫一次、一個字都不掉。fn 是一般的回呼（可以呼叫能力、可以睡）；Hub 上的 app 也能用（沒有排隊的輸入時，等於馬上做）。
function weave.defer(fn)
  if type(fn) ~= "function" then error("weave.defer 的參數要是函式", 2) end
  local task = new_task("defer", fn)
  local seen = seen_of and current and seen_of[current] or nil   -- 繼承排它的那個 task 的 seen：defer 睡醒後還是它被排時那一下的畫面
  if seen ~= nil then seen_of[task] = seen end
  put_sleeping(task, P.now())
end

function weave.every(period, fn)
  if type(period) ~= "number" or not (period > 0) then error("weave.every 要一個正的秒數", 2) end
  if type(fn) ~= "function" then error("weave.every 的第二個參數要是函式", 2) end
  put_sleeping(new_task("every", fn, nil, period), P.now() + period)
end

-- ---------------------------------------------------------------- 設定變了（weave.on_settings）

-- app 的設定（weave.settings）在 app 跑著的時候被改了（裝置上的設定頁、Hub 的 weave deploy set）：系統送一則 settings 訊息，
-- weave.settings 原地換成新的整份值（手上拿著它的 app 不用重新取），再依註冊的順序呼叫 fn(新值)。Hub 目前改設定是重啟 app，不送這則；
-- 裝置上的 app 兩個入口都用同一個函式，所以寫法一樣。fn 是一般的回呼（可以呼叫能力、可以睡）。
local settings_handlers = {}
local settings = {}

function weave.on_settings(fn)
  if type(fn) ~= "function" then error("weave.on_settings(fn)：fn 要是函式", 2) end
  settings_handlers[#settings_handlers + 1] = fn
end

-- ---------------------------------------------------------------- 持久化（weave.store）

-- app 自己的小資料，重開機之後還在：Hub 端每個 app 一個 JSON 檔（見 hub/apphost.py），裝置端每個 app 一份 CBOR 存在 sys 分區（firmware/ew_system/store.c）。
-- get 讀的是啟動時送來的快取，不等任何東西；set 先改快取再通知存放處寫檔（寫失敗只進 log，app 這一輪照用新值）。值只能是 布林、數字、字串，或這些組成的表（深度最多 6）。
-- 整份的大小有上限（Hub 256 KB、裝置 16 KB；init 訊息的 store_limit 告訴 app，weave.store.limit 讀得到）：set 回 true；超過就不改、回 false, "store_full: ..."（其他不合法的用法照舊丟錯）。
-- set(key, nil) 是刪掉（回 true）。拿到的表是複本，改它不會動到存的東西。app 被移除時整份一起刪。沒有存放處（沙箱、測試）時，值只活到 app 結束。
local STORE_MAX_DEPTH = 6
local store_data = {}
local store_limit = nil      -- 位元組；nil＝Lua 這一端不擋（由存放處擋）

local function store_check(v, depth)
  local t = type(v)
  if t == "boolean" or t == "string" then return true end
  if t == "number" then return v == v and v ~= HUGE and v ~= -HUGE end
  if t ~= "table" then return false end
  if depth > STORE_MAX_DEPTH then return false end
  for k, x in pairs(v) do
    if type(k) ~= "string" and mathtype(k) ~= "integer" then return false end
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

-- CBOR 編碼後的大小（和 C 端算的一樣：標頭 1 到 9 個位元組＋內容）；只拿來擋上限，所以不用真的編碼
local function cbor_head(n)
  if n < 24 then return 1 elseif n < 256 then return 2 elseif n < 65536 then return 3 elseif n < 4294967296 then return 5 end
  return 9
end

local function cbor_size(v)
  local t = type(v)
  if t == "boolean" then return 1 end
  if t == "string" then return cbor_head(#v) + #v end
  if t == "number" then
    if mathtype(v) == "integer" then return cbor_head(v < 0 and -1 - v or v) end
    return 9
  end
  local n, size = 0, 0
  local arr = true
  for k in pairs(v) do n = n + 1; if mathtype(k) ~= "integer" then arr = false end end
  size = cbor_head(n)
  for k, x in pairs(v) do size = size + cbor_size(k) + cbor_size(x) end
  return size
end

local function store_bytes(extra_key, extra_value)
  local total = 1
  local n = 0
  for k, v in pairs(store_data) do
    if k ~= extra_key then total = total + cbor_size(k) + cbor_size(v); n = n + 1 end
  end
  if extra_value ~= nil then total = total + cbor_size(extra_key) + cbor_size(extra_value); n = n + 1 end
  return total - 1 + cbor_head(n)
end

weave.store = {}

function weave.store.get(key)
  if type(key) ~= "string" then error("weave.store.get 的 key 要是字串", 2) end
  return store_copy(store_data[key])
end

function weave.store.set(key, value)
  if type(key) ~= "string" or #key == 0 or #key > 64 or find(key, "[^%w_.:-]") then
    error("weave.store.set 的 key 要是 1 到 64 個英數字或 _ . : -", 2)
  end
  if value ~= nil and not store_check(value, 1) then
    error("weave.store.set 的值只能是布林、數字、字串或它們組成的表（深度最多 " .. STORE_MAX_DEPTH .. "）", 2)
  end
  if value ~= nil and store_limit and store_bytes(key, value) > store_limit then
    return false, "store_full: the store of this app can hold " .. store_limit .. " bytes"
  end
  store_data[key] = store_copy(value)
  P.send({ op = "store_set", key = key, value = value })
  return true
end

-- 這個 app 的存放整份最多多少位元組（nil＝這個環境沒有 Lua 端的上限）
function weave.store.limit() return store_limit end

-- 目前用了多少位元組（CBOR 編碼後的大小，和上限同一個算法）
function weave.store.used() return store_bytes(nil, nil) end

local function call(cap, method, argnames, ...)
  if not co_isyieldable() then error("方法只能在主程式或回呼裡呼叫", 3) end
  if not cap.online then
    return { ok = false, error = "offline: 這個能力已經不在能力池裡了", rpc_error = true }
  end
  local n = select("#", ...)
  if n > #argnames then
    error(format("%s 最多接受 %d 個參數（%s）", method, #argnames, concat(argnames, ", ")), 3)
  end
  local vals = { ... }
  local args = {}
  for i, name in ipairs(argnames) do args[name] = vals[i] end
  next_id = next_id + 1
  local id = next_id
  P.send({ op = "call", id = id, handle = cap._handle, method = method, args = args })
  local reply = co_yield(CALL, id)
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
    error(format("%s 沒有數據點 %s（有：%s）", self.kind, tostring(name),
      next(self._data) and concat(self._datalist, ", ") or "無"), 2)
  end
  local key = self._handle .. ":" .. name
  local list = subs[key]
  if not list then
    P.send({ op = "subscribe", handle = self._handle, name = name })
    list = {}
    subs[key] = list
  end
  list[#list + 1] = fn
end
-- 這個能力離線了或回來了（Hub 斷線、會睡的節點醒來）：fn(online)；不用輪詢 cap.online
function CapMethods.on_link(self, fn)
  if type(fn) ~= "function" then error("on_link(fn)：fn 要是函式", 2) end
  local list = links[self]
  if not list then error("on_link(fn)：要用能力物件呼叫（cap:on_link(fn)）", 2) end
  list[#list + 1] = fn
end
local CapMeta = { __index = CapMethods }

local function build_cap(c)
  local cap = setmetatable({
    _handle = c.handle, node = c.node, id = c.id, kind = c.kind, spec = c.spec,
    online = c.online ~= false, _data = {}, _datalist = {},
  }, CapMeta)
  links[cap] = {}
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
    settings = msg.settings or {}
    weave.settings = settings
    weave.app_id = msg.app
    for k, v in pairs(msg.store or {}) do store_data[k] = v end
    store_limit = msg.store_limit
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
    put_event("main", main)
  elseif op == "settings" then
    -- 這張表是 app 的（它可以有 metatable），所以連換值都是一件 app 的事
    put_event("on_settings", function(new)
      for k in pairs(settings) do settings[k] = nil end
      for k, v in pairs(new) do settings[k] = v end
    end, msg.settings or {})
    for _, fn in ipairs(settings_handlers) do put_event("on_settings", fn, settings) end
  elseif op == "data" then
    local list = subs[tostring(msg.handle) .. ":" .. tostring(msg.name)]
    if list then
      for _, fn in ipairs(list) do put_event("on:" .. tostring(msg.name), fn, msg.value, msg.seen) end   -- seen（這一下按的時候看到的畫面）：綁到每個 handler task 上；型別/範圍的拒絕在 rt_core（decode 前掃描），到這裡的都是合法的 unsigned int 或沒有
    end
  elseif op == "reply" then
    local before = waiting
    while before.next and before.next.id ~= msg.id do before = before.next end
    local task = before.next
    if task then
      task.arg = msg
      before.next = task.next
      task.next = false
      put_ready(task)
    end
  elseif op == "lost" or op == "found" then
    -- found：先前消失的能力回到能力池（例如會睡覺的節點醒來重新連上、Hub 重新連上）；同一個 handle 繼續可用。
    -- 重新綁定可能換了提供者：回來的訊息帶了新的 node、id、spec 就更新（Hub 上的 app 沒有，維持原樣）
    local cap = handles[msg.handle]
    if cap then
      if op == "found" then
        if msg.node ~= nil then rawset(cap, "node", msg.node) end
        if msg.id ~= nil then rawset(cap, "id", msg.id) end
        if msg.spec ~= nil then rawset(cap, "spec", msg.spec) end
      end
      rawset(cap, "online", op == "found")
      for _, fn in ipairs(links[cap]) do put_event("on_link", fn, op == "found") end
    end
  elseif op == "advance" then
    if not P.is_virtual() then
      report("advance", "不是 --virtual-clock 模式，忽略 advance")
      return
    end
    advancing = (advancing or P.now()) + (tonumber(msg.seconds) or 0)
    return advance()
  elseif op == "quit" then
    P.quit()
  end
  run(NEVER)
end

-- 多久之後要叫 _tick（秒）；nil＝沒有事在等時間
function weave._timeout()
  if ready.next or advancing then return 0 end
  if P.is_virtual() or not sleepers.next then return nil end
  local d = sleepers.next.at - P.now()
  return d > 0 and d or 0
end

function weave._tick()
  if advancing then return advance() end
  run(P.now())
end

return weave
