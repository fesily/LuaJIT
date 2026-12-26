-- A wide constant load in a hot loop. Source generation is outside timing.
local util=require("jit.util")
local block={}
for i=1,70000 do block[i]="x="..i..".5" end
local f=assert(loadstring("local x;"..table.concat(block,";")..[[
;local sum=0
for i=1,1000000 do sum=sum+70000.5 end
return sum
]],"=wide"))
jit.flush()
assert(f()==70000500000)
if jit.status() then assert(util.traceinfo(1)) end
local times={}
for i=1,9 do
  local start=os.clock()
  assert(f()==70000500000)
  times[i]=(os.clock()-start)*1000
end
table.sort(times)
print(times[5])
