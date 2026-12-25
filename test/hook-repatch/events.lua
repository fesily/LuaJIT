-- Compare event streams to the same workload under -joff.
local u=require("jit.util")
local mask=assert(arg[1])
local shape=assert(arg[2])
local N=1000
local function f(i)
  local x=i+1
  return x
end
local function iter(n,i) if i<n then return i+1 end end
local data={}
for i=1,N do data[i]=i end
local runs={
  numeric=function()
    local s=0
    for i=1,N do s=s+f(i) end
    return s
  end,
  generic=function()
    local s=0
    for i in iter,N,0 do s=s+f(i) end
    return s
  end,
  pairs=function()
    local s=0
    for _,i in pairs(data) do s=s+f(i) end
    return s
  end,
  loop=function()
    local i,s=0,0
    while i<N do i=i+1 s=s+f(i) end
    return s
  end,
  func=function()
    local s=0
    for i=1,N do s=s+f(i) end
    return s
  end
}
local run=runs[shape]
if shape=="func" then jit.off(run) end
jit.flush()
jit.opt.start("hotloop=5","hotexit=2")
local events,hash=0,0
local codes={call=1,["return"]=2,line=3,count=4,["tail return"]=5}
local function hook(ev,line)
  local fn=debug.getinfo(2,"f").func
  if fn==f or fn==run or fn==iter then
    events=events+1
    hash=(hash*131+codes[ev]*1000+(line or 0)+(fn==f and 100 or fn==iter and 200 or 0))%2147483647
  end
end
for i=1,4 do assert(run()==501500) end
local mc,addr=u.tracemc(1)
local starts=0
local function ontrace(what) if what=="start" then starts=starts+1 end end
jit.attach(ontrace,"trace")
local count=mask=="count" and 7 or 0
debug.sethook(hook,count>0 and "" or mask,count)
local v=run()
debug.sethook()
local during=starts
assert(v==501500)
local after,ptr=u.tracemc(1)
assert(run()==501500)
jit.attach(ontrace)
print(events,hash,mc~=nil,mc~=nil and mc==after and addr==ptr,during,starts-during)
