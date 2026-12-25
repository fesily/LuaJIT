local u=require("jit.util")
local function load(name) return assert(package.loadlib(arg[1],name)) end
local step,arm,finish=load("step"),load("arm"),load("finish")
local function inc(x) return x+1 end
local function run()
  local sum=0
  for i=1,1000 do
    local x=step(i)
    sum=sum+inc(x)
  end
  return sum
end
jit.opt.start("hotloop=5","hotexit=2")
jit.flush()
for i=1,5 do assert(run()==501500) end
local linked=false
for i=1,64 do
  local tr=u.traceinfo(i)
  if tr and tr.linktype=="stitch" and tr.link~=0 and tr.link~=i then linked=true end
end
arm()
local value=run()
local calls=finish()
print("linked",linked,"calls",calls)
assert(value==501500 and calls==1000)
assert(not jit.status() or linked)
assert(run()==501500)
