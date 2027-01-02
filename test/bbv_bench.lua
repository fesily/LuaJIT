-- Hot execution time only. Run with src/luajit test/bbv_bench.lua [N] [trials].
local bbv = require("jit.bbv")
local n = tonumber(arg[1]) or 5000000
local trials = tonumber(arg[2]) or 7
assert(n >= 10000 and n % 1 == 0 and trials >= 1 and trials % 1 == 0)
assert(select(2, bbv.status()), "this build has no BBV backend")
jit.off(true)

local function add(a, b) return a + b end
local function choose(x) if x then return 3 else return -2 end end
local mt = {__index=function() return 4 end}
local cases = {
  {"sum", function(limit)
    local s = 0
    for i=1,limit do s = s+i end
    return s
  end},
  {"arithmetic", function(limit)
    local s = 0
    for i=1,limit do s = s + i*0.3 + (i+2)/(i+1) end
    return s
  end},
  {"branch", function(limit)
    local s = 0
    for i=1,limit do
      if i%2 == 0 then s = s-i else s = s+i end
    end
    return s
  end},
  {"while", function(limit)
    local i, s = 1, 0
    while i <= limit do
      s = s+i
      i = i+1
    end
    return s
  end},
  {"array", function(limit)
    local t = {0,0,0,0}
    for i=1,limit do
      local k = i%4+1
      t[k] = t[k]+i
    end
    return t[1] + t[2] + t[3] + t[4]
  end},
  {"fields", function(limit)
    local t = {x=0, y=0}
    for i=1,limit do t.x = t.x+i; t.y = t.x-t.y end
    return t.y
  end},
  {"lua call", function(limit)
    local s = 0
    for i=1,limit do s = add(s,i) end
    return s
  end},
  {"polymorphic", function(limit)
    local s, t = 0, {1, false, "s", true}
    for i=1,limit do s = s + choose(t[i%4+1]) end
    return s
  end},
  {"metamethod", function(limit)
    local s, t = 0, setmetatable({}, mt)
    for i=1,limit do s = s+t.x end
    return s
  end},
}

local function measure(fn, mode, expected)
  bbv.off()
  jit.flush()
  if mode == "interp" then jit.off()
  elseif mode == "bbv" then bbv.on(16, 4)
  elseif mode == "hybrid" then bbv.hybrid()
  else jit.on() end
  fn(10000)
  fn(n)
  collectgarbage()
  local blocks = mode == "hybrid" and bbv.stats().executed or 0
  local times = {}
  for i=1,trials do
    local start = os.clock()
    local value = fn(n)
    times[i] = (os.clock()-start)*1e9/n
    if expected == nil then expected = value end
    assert(value == expected, "inconsistent result in " .. mode)
  end
  if mode == "bbv" then
    local stats = bbv.stats()
    assert(stats.executed > 0 and stats.failures == 0)
  end
  table.sort(times)
  local mid = math.floor((trials+1)/2)
  return (times[mid] + times[trials+1-mid])/2, expected,
         mode == "hybrid" and (bbv.stats().executed - blocks) or 0
end
jit.off(measure)

print(("%s %s %s   %d iterations   median of %d trials   ns/iteration")
      :format(jit.version, jit.os, jit.arch, n, trials))
print(("%-14s %10s %10s %10s %10s %12s %14s")
      :format("kernel", "interp", "BBV", "trace", "hybrid", "interp/BBV", "hybrid blocks"))
for _, case in ipairs(cases) do
  local name, fn = case[1], case[2]
  local interp, expected = measure(fn, "interp")
  local native = measure(fn, "bbv", expected)
  local trace = measure(fn, "trace", expected)
  local hybrid, _, blocks = measure(fn, "hybrid", expected)
  print(("%-14s %10.2f %10.2f %10.2f %10.2f %11.2fx %14.0f")
        :format(name, interp, native, trace, hybrid, interp/native, blocks))
end
