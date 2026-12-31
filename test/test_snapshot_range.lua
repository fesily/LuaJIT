-- Run with and without -DLJ_OPT_SNAPSHOT_RANGE on x64 GC64.
-- Folding TEST into ADD can put a snapshot in the immediate operand.
-- After the branch flips, a missed patch would repeatedly exit to the VM.
local util = require("jit.util")
local function exercise(expr)
  jit.flush()
  jit.opt.start("3", "hotloop=3", "hotexit=2")
  local src = [[return function(a)
    local sum = 0
    for k=1,8 do
      for i=1,128 do
        if ]]..expr..[[ then sum=sum+i else sum=sum-i end
      end
    end
    return sum
  end]]
  local f = assert(loadstring(src))()
  local ref = assert(loadstring(src))()
  jit.off(ref, true)
  jit.on(f, true)
  local a = {}
  for i=1,128 do a[i]=i end
  for _=1,10 do assert(f(a)==ref(a)) end
  assert(util.traceinfo(1))
  for i=2,128,2 do a[i]=-i end
  for _=1,10 do assert(f(a)==ref(a)) end
  local exits=0
  local function onexit() exits=exits+1 end
  jit.attach(onexit,"texit")
  local v=f(a)
  jit.attach(onexit)
  assert(v==ref(a))
  assert(exits < 8, "unpatched hot guard: "..expr)
end
jit.on()
jit.off(true, true)
for _, expr in ipairs{
  "bit.tobit(a[i]+0x7fffffff)<0",
  "bit.tobit(a[i]-0x7fffffff)<=0",
  "bit.bxor(a[i],65535)<0",
  "bit.band(a[i],256)==0",
  "bit.bor(a[i],256)>0"
} do
  exercise(expr)
end
print("snapshot range guards OK")
