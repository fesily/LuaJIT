local stats=require("jit.util").mjitstats
local function read(t) return t.x+1 end
local function warm() for i=1,25 do assert(read({x=i})==i+1) end end
jit.off(warm)
local n=stats().compiled
warm()
assert(stats().enabled and stats().compiled>n and stats().mcode_bytes>0)
n=stats().compiled
jit.off(read)
warm()
assert(stats().compiled==n)
jit.on(read)
warm()
assert(stats().compiled>n)
n=stats().compiled
jit.flush(read)
warm()
assert(stats().compiled>n)

local function tick(t,v) t.value=v return t.value end
local function exercise()
  local a,b={value=1},{x=3,value=4}
  for i=1,500 do
    local t=i%2==0 and a or b
    assert(tick(t,i)==i)
    if i%20==0 then t['grow'..i]=i collectgarbage() end
  end
  local c=setmetatable({}, {__index=function() return 98 end, __newindex=function() end})
  assert(tick(c,3)==98)
end
jit.off(exercise)
exercise()
local hits=stats().ic_hits
print('IC hits',hits)
assert(hits>100)
