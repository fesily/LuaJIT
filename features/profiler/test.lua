local p=require("jit.profiler")
assert(p==jit.profiler and p.reset())
assert(p.start{mode="z",sample_us=500})
p.push("work")
local v=0
for i=1,10000 do v=v+i end
collectgarbage()
p.pop()
p.frame()
local t=p.stop()
assert(v==50005000 and t.frame_count==1 and t.events>0 and not p.status().active)
local found=false
for _,z in ipairs(t.top_zones) do if z.name=="work" then found=true end end
assert(found)
