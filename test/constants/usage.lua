-- Compile supplied sources without executing them. Then time escaping tables.
local src={}
for i,path in ipairs(arg) do
  local file=assert(io.open(path,"rb"))
  src[i]=file:read("*a")
  file:close()
end
local function compile()
  for i,s in ipairs(src) do assert(loadstring(s,"=scene")) end
end
compile()
collectgarbage()
local start=os.clock()
for i=1,12 do compile() end
local loadms=(os.clock()-start)*1000/12
local function measure(make)
  local ring={}
  local function run(n)
    for i=1,n do ring[i%64+1]=make(i) end
  end
  run(10000)
  collectgarbage()
  local t=os.clock()
  run(500000)
  local ns=(os.clock()-t)*2000
  assert(ring[33].y==2 and ring[33]~=ring[32])
  return ns
end
local a=measure(function(i) return {x=1,y=2} end)
local b=measure(function(i) return {x=i,y=2,z=3,w=4,a=5,b=6,c=7,d=8} end)
print(loadms,a,b)
