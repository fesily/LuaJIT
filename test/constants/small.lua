-- Small global, numeric and template loads. CPU ns per iteration.
local ring={}
local function run(n)
  for i=1,n do
    local t={x=1,y=2}
    t.x=math.abs(i-100000.25)
    ring[i%32+1]=t
  end
end
run(10000)
local times={}
for i=1,7 do
  collectgarbage()
  local start=os.clock()
  run(500000)
  times[i]=(os.clock()-start)*2000
end
table.sort(times)
assert(ring[1].x==399999.75)
print(times[4])
