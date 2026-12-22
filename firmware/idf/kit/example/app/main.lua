-- The same file runs on the Hub, on a device with PSRAM and on one without. What this device does not have is nil, and the app does without it.
local weave = require "weave"
local screen, temperature, clock, led = weave.need("screen"), weave.need("temperature"), weave.need("clock"), weave.need("led")
local degrees, presses = nil, weave.store.get("presses") or 0

local function draw()
  if not screen then return end
  local s = screen.spec
  local ink = s.palette[1] == "black" and "white" or "black"
  local els = {
    { kind = "text", x = 4, y = 4, tier = "small", color = ink, text = weave.settings.title },
    { kind = "rect", x = 4, y = 16, w = s.width - 8, h = 2, color = ink, filled = true },
    { kind = "text", x = 4, y = 24, tier = "medium", color = ink, text = degrees and string.format("%.1f C", degrees) or "-- C" },
    { kind = "text", x = 4, y = 48, tier = "small", color = ink, text = "presses: " .. presses },
  }
  local now = clock and clock:now()
  if now and now.ok and now.source ~= "none" then
    els[#els + 1] = { kind = "text", x = 4, y = 60, tier = "small", color = ink, text = string.format("%02d:%02d", now.h, now.mi) }
  end
  local r = screen:show({ background = ink == "white" and "black" or "white", elements = els })
  if not r.ok then weave.log("the screen refused the picture: ", r.error) end
end

if temperature then
  temperature:on("value", function(v) degrees = v; draw() end)
end
for _, key in ipairs(weave.need("keys") or {}) do
  key:on("event", function(e)
    if e ~= "click" then return end
    presses = presses + 1
    weave.store.set("presses", presses)
    if led then led:set(led.spec.colors[1], presses % 2 == 1) end
    draw()
  end)
end
if clock then weave.every(60, draw) end
draw()
