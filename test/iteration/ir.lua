local a,idx={},{}
for i=1,64 do a[i]=i;idx[i]=i end
local function linear(t)
  local s=0
  for i=1,64 do s=s+t[i] end
  return s
end
local function masked(t)
  local s=0
  for i=1,640 do s=s+t[i%64+1] end
  return s
end
local function indirect(t,k)
  local s=0
  for i=1,640 do s=s+t[k[i%64+1]] end
  return s
end
jit.off(true)
local util=require("jit.util")
local dump=require("jit.dump")
jit.opt.start("hotloop=4")
for _,fn in ipairs{linear,masked,indirect} do
  jit.flush()
  dump.on("im")
  assert(fn(a,idx)==(fn==linear and 2080 or 20800))
  dump.off()
  print("IR/mcode",util.traceinfo(1).nins,#util.tracemc(1))
end
