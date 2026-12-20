local u=require("jit.util")
local function target(i) return i+1 end
local function run()
  local sum=0
  for i=1,1000 do sum=sum+target(i) end
  assert(sum==501500)
end
local calls,starts=0,0
local function hook()
  if debug.getinfo(2,"f").func==target then calls=calls+1 end
end
local function record(ev) if ev=="start" then starts=starts+1 end end
jit.off(true)
jit.opt.start("hotloop=3","hotexit=2")
jit.flush()
jit.attach(record,"trace")
for i=1,32 do run() end
local mc,addr=u.tracemc(1)
assert(mc and starts>0)
starts=0
debug.sethook(hook,"c")
assert(jit.status())
run()
local co=coroutine.create(run)
debug.sethook(co,hook,"c")
assert(coroutine.resume(co))
assert(calls==2000 and starts==0)
debug.sethook(hook,"r")
run()
debug.sethook(hook,"c")
collectgarbage()
run()
assert(calls==4000 and starts==0)
debug.sethook()
local after,ptr=u.tracemc(1)
assert(after==mc and ptr==addr)
run()
assert(starts==0)
jit.flush()
starts=0
debug.sethook(hook,"c")
run();run()
assert(starts==0 and not u.traceinfo(1))
debug.sethook()
run()
assert(starts>0)
-- Explicit cache invalidation must win over restoration.
debug.sethook(hook,"l")
jit.flush()
debug.sethook()
assert(not u.traceinfo(1))
run()
assert(u.traceinfo(1))
local once=0
debug.sethook(function()
  once=once+1
  debug.sethook()
end,"",1)
run()
assert(once==1 and not debug.gethook())
jit.attach(record)
-- Do not turn the compiler back on when the caller turned it off.
jit.off()
jit.flush()
debug.sethook(hook,"c")
run()
debug.sethook()
run()
assert(not jit.status() and not u.traceinfo(1))
jit.on()
run()
assert(u.traceinfo(1))
-- A callback can invalidate the cache and replace its mask mid-loop.
local switched=false
debug.sethook(function()
  if debug.getinfo(2,"f").func==target then
    switched=true
    jit.flush()
    debug.sethook(hook,"r")
  end
end,"c")
run()
debug.sethook()
assert(switched and not u.traceinfo(1))
run()
assert(u.traceinfo(1))
print("state OK")
