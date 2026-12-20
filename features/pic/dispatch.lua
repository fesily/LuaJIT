-- Ordinary method calls must promote without an artificial store before CALL.
local u = require("jit.util")
local active = jit.status()
local stats = arg[1] == "stats"
if stats then assert(active and jit.arch == "x64") end
local function inspect()
  local hits, entries, cap = 0, 0, 0
  for i=1,512 do
    local t = u.traceinfo(i)
    if t then
      assert(t.pichits, "rebuild with -DLUAJIT_PIC_STATS")
      hits = hits + t.pichits
      entries = entries + t.picentries
      cap = math.max(cap, t.piccapacity)
    end
  end
  return hits, entries, cap
end

local function exercise(n, meta)
  jit.flush()
  local a, weak = {}, setmetatable({}, {__mode="v"})
  local run = assert(loadstring([[
    return function(a, rounds)
      local sum = 0
      for r=1,rounds do
        for i=1,480 do sum = sum + a[i]:step() end
      end
      return sum
    end
  ]]))()
  local expected = 0
  for i=1,n do
    local factory = assert(loadstring("return function(x) return function(self) return x+"..i.." end end"))()
    local f = factory(i)
    weak[i] = f
    a[i] = meta and setmetatable({}, {__index={step=f}}) or {step=f}
  end
  for i=1,480 do
    local j = (i-1)%n+1
    a[i] = a[j]
    expected = expected + 2*j
  end
  for i=1,8 do
    assert(run(a,32) == expected*32)
    collectgarbage()
  end
  if stats then
    local hits, entries, cap = inspect()
    -- The loop prologue may have a separate exit. Check actual growth,
    -- without assuming which target was recorded in the parent.
    local minimum = ({[3]=2, [16]=8, [40]=33, [80]=65, [160]=129, [320]=256})[n]
    assert(entries >= minimum and cap >= 2*minimum and cap <= 512,
           table.concat({n,tostring(meta),hits,entries,cap}, ","))
    assert(run(a,128) == expected*128)
    assert(inspect() > hits, "no PIC dispatch hits")
  end
  -- Replacing callees must not dispatch to a stale entry.
  local old = a[1].step
  a[1].step = function() return 101 end
  local changed = expected + 99*math.ceil(480/n)
  assert(run(a,32) == changed*32)
  a[1].step = old
  old = nil
  collectgarbage()
  assert(run(a,32) == expected*32)
  jit.flush(run)
  collectgarbage()
  assert(run(a,64) == expected*64)
  jit.off(run)
  assert(run(a,2) == expected*2)
  jit.on(run)
  assert(run(a,64) == expected*64)
  jit.flush()
  a = nil
  collectgarbage()
  collectgarbage()
  assert(next(weak) == nil, "retained callees after flush")
  if stats then assert(inspect() == 0) end
end
jit.off(inspect)
jit.off(exercise)
if active then jit.opt.start("maxside=400","hotexit=2","maxmcode=8192") end
for _,n in ipairs({3, 16, 40, 80, 160, 320}) do
  exercise(n,false)
  exercise(n,true)
end
print("PASS method dispatch, growth and invalidation")
