-- Median CPU ns per construction, including retention in a ring.
local ring={}
-- A blacklisted mixed TSETM loop otherwise affects every later case.
local loop = [[local ring = ...
return function(f,n)
  for i=1,n do ring[i%64+1]=f(i%2,i,i+1) end
end]]
local function measure(label,f)
  jit.flush()
  local run=assert(loadstring(loop,"="..label))(ring)
  run(f,10000)
  local samples={}
  for r=1,7 do
    collectgarbage()
    local start=os.clock()
    run(f,100000)
    samples[r]=(os.clock()-start)*1e4
  end
  table.sort(samples)
  print(label,samples[4])
end
jit.off(true)
measure("tdup",function() return {a=1,b=2,c=3,d=4,e=5} end)
measure("indexed",function(k,v) return {[k]=v} end)
measure("prefix",function(k,v) return {11,[k]=v} end)
measure("dynamic",function(k,v) return {v,[k]=42} end)
measure("vararg",function(...) return {...} end)
measure("mixedMulti",function(...) return {a=1,11,22,...} end)
local function ctor(list)
  return assert(loadstring("return function(k,v) return {"..list.."[k]=v} end"))()
end
measure("dense49",ctor(string.rep("11,",49)))
measure("mixed49",ctor(string.rep("11,",24).."v,"..string.rep("11,",24)))
measure("dynamic49",ctor(string.rep("v,",49)))
measure("singleGrow",function(k,v,...) return {a=v,...} end)
measure("listGrow",function(k,v,...) return {v,...} end)
measure("repeat49",ctor(string.rep("11,",49).."[k]=42,"))
