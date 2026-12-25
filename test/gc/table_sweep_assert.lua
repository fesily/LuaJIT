-- Exercise sparse chains, insertion between steps and interrupted sweeps.
-- Run with and without -DLJ_OPT_TABLE_SWEEP=1, both -jon and -joff.
local weak = setmetatable({}, {__mode="kv"})
local function run(period)
  local live = {}
  for i = 1, 8192 do
    local t = {i}
    t.self = t
    weak[t] = t
    if i % period == 0 then live[i] = t end
  end
  collectgarbage()
  for i = 1, 4096 do
    if i % 7 == 0 then collectgarbage("step", 0) end
    live[-i] = {i, value = i + 1}
    if i % 997 == 0 then collectgarbage() end
  end
  collectgarbage()
  local count = 0
  for k, v in pairs(weak) do
    assert(k == v and k.self == v and live[k[1]] == k)
    count = count + 1
  end
  assert(count == math.floor(8192 / period))
  for i = 1, 4096 do assert(live[-i].value == i + 1) end
end
collectgarbage("setstepmul", 1)
for _, period in ipairs{2, 16, 17, 34, 41} do
  run(period)
  collectgarbage()
  collectgarbage()
  assert(next(weak) == nil)
end

-- A coroutine can die while a captured table remains reachable.
local co = coroutine.create(function()
  local t = {x = 42}
  coroutine.yield(function() return t end)
end)
local ok, get = coroutine.resume(co)
assert(ok)
co = nil
collectgarbage()
assert(get().x == 42)
