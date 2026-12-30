-- Run each VM with -jon and -joff. Times are median ns per iteration.
local N = 1000000
local function measure(name, run, count, expected)
  local times = {}
  jit.flush()
  assert(run(count) == expected)
  for i=1,7 do
    collectgarbage()
    local start = os.clock()
    local sum = run(count)
    times[i] = (os.clock()-start)*1e9/count
    assert(sum == expected)
  end
  table.sort(times)
  print(name, times[4])
end

local function construct(n)
  local ring = {}
  for i=1,n do ring[i%64+1] = {a=1,b=2,c=3,d=4,e=5} end
  return ring[1].e
end
measure("ctor", construct, 200000, 5)
local a = {}
for i=1,64 do a[i] = i end
measure("masked", function(n)
  local s = 0
  for i=1,n do s=s+a[i%64+1] end
  return s
end, N, N*32.5)

for _,kind in ipairs{"array","str","int","frac","zero"} do
  local t,k = {},{}
  for i=1,64 do
    k[i] = ({array=i,str="k"..i,int=i*1009,frac=i+.5,zero=0})[kind]
    t[k[i]] = i
  end
  measure(kind, function(n)
    local s = 0
    for i=1,n do s=s+t[k[i%64+1]] end
    return s
  end, N, N*(kind=="zero" and 64 or 32.5))
end

local mixed = {}
for i=1,64 do mixed[i],mixed["k"..i]=i,i end
measure("pairs128", function(n)
  local s=0
  for i=1,n do
    for _,v in pairs(mixed) do s=s+v end
  end
  return s
end, 10000, 41600000)
