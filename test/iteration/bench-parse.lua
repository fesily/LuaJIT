-- Median CPU ns per source compilation. Do not execute the result.
local function measure(name,fields)
  local code="local k,v=...; return {"..fields.."}"
  local samples={}
  for i=1,7 do
    collectgarbage()
    local start=os.clock()
    for j=1,5000 do assert(loadstring(code,"=constructor")) end
    samples[i]=(os.clock()-start)*2e5
  end
  table.sort(samples)
  print(name,samples[4])
end
measure("literal","a=1,b=2,c=3,d=4,e=5")
measure("small","11,[k]=v")
measure("constants",string.rep("11,",49).."[k]=v")
measure("variables",string.rep("v,",49).."[k]=42")
