-- Measure extended operands at different positions in the old comparison chain.
local util=require("jit.util")
local a={}
local mode=assert(arg[1])
local n=70000
for i=1,n do a[i]="x='v"..i.."'" end
local expr=assert(({str="x='v70000'",get="x=v70000",set="v70000=i",
                    mixed="v70000=i; x=v70000; if i%2==0 then x='v70000' end"})[mode])
local f=assert(loadstring("local x;"..table.concat(a,";")..
  ";for i=1,1000000 do "..expr.." end;return x,v70000","=dispatch"))
v70000=9
jit.flush()
local x,y=f()
assert(x==(mode=="get" and 9 or "v70000"))
assert(y==((mode=="set" or mode=="mixed") and 1000000 or 9))
if jit.status() then assert(util.traceinfo(1)) end
local times={}
for i=1,9 do
  local start=os.clock()
  f()
  times[i]=(os.clock()-start)*1000
end
table.sort(times)
print(times[5])
