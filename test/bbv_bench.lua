-- Hot execution time. Arguments: [N] [trials] [mode] [kernel].
local bbv = require("jit.bbv")
local n = tonumber(arg[1]) or 5000000
local trials = tonumber(arg[2]) or 7
local only = arg[3]
local kernel = arg[4]
assert(not only or ({bbv=true,trace=true,hybrid=true,tiered=true,interp=true})[only])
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
  {"overwrite", function(limit)
    local s = 0.5
    for i=1,limit do
      s = s+i
      s = s+0.25
      s = s-i
      s = s+0.5
    end
    return s
  end},
  {"wide", assert(loadstring("return function(n) local " ..
    "a,b,c,d,e,f,g,h,j,k,l,m,p,q,r,t,u,v,w,x,y,z " ..
    "local s=0.5 for i=1,n do s=s+i end return s end"))()},
}

if kernel then
  local selected
  for _, case in ipairs(cases) do
    if case[1] == kernel then selected = case end
  end
  assert(selected, "unknown kernel")
  cases = {selected}
end

local function measure(fn, mode, expected)
  bbv.off()
  jit.flush()
  if mode == "interp" then jit.off()
  elseif mode == "bbv" then bbv.on(16, 4)
  elseif mode == "hybrid" then bbv.hybrid()
  elseif mode == "tiered" then bbv.tiered(8, 4)
  else jit.on() end
  fn(10000)
  fn(n)
  collectgarbage()
  local before = bbv.stats()
  local times = {}
  for i=1,trials do
    local start = os.clock()
    local value = fn(n)
    times[i] = (os.clock()-start)*1e9/n
    if expected == nil then expected = value end
    assert(value == expected, "inconsistent result in " .. mode)
  end
  local stats = bbv.stats()
  if mode == "bbv" then assert(stats.executed > 0) end
  assert(stats.failures == 0)
  table.sort(times)
  local mid = math.floor((trials+1)/2)
  return (times[mid] + times[trials+1-mid])/2, expected,
         stats.executed - before.executed, stats.promotions or 0
end
jit.off(measure)

print(("%s %s %s   %d iterations   median of %d trials   ns/iteration")
      :format(jit.version, jit.os, jit.arch, n, trials))
if only then
  print(("%-14s %10s %14s %12s"):format("kernel", only, "BBV blocks", "promotions"))
else
  print(("%-14s %9s %9s %9s %9s %9s %10s %12s %12s %9s")
        :format("kernel", "interp", "BBV", "trace", "hybrid", "tiered", "interp/BBV",
                "hybrid blks", "tiered blks", "promoted"))
end
for _, case in ipairs(cases) do
  local name, fn = case[1], case[2]
  if only then
    bbv.off()
    jit.flush()
    jit.off()
    local expected = fn(n)
    local ns, _, blocks, promoted = measure(fn, only, expected)
    print(("%-14s %10.3f %14.0f %12d"):format(name, ns, blocks, promoted))
  else
    local interp, expected = measure(fn, "interp")
    local native = measure(fn, "bbv", expected)
    local trace = measure(fn, "trace", expected)
    local hybrid, _, blocks = measure(fn, "hybrid", expected)
    local tiered, _, tierblocks, promoted = measure(fn, "tiered", expected)
    print(("%-14s %9.2f %9.2f %9.2f %9.2f %9.2f %9.2fx %12.0f %12.0f %9d")
          :format(name, interp, native, trace, hybrid, tiered, interp/native,
                  blocks, tierblocks, promoted))
  end
end
