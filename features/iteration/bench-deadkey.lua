-- Time a delete/reinsert pair, amortizing any GC over all pairs.
local keys, t = {}, {}
for i=1,2048 do
  local k = "slot"..i
  keys[i], t[k] = k, i
end
local function run(mode)
  local ring = {}
  for round=1,64 do
    for i=1,2048 do t[keys[i]]=nil end
    if mode=="collect" then
      collectgarbage("collect")
      collectgarbage("stop")
    elseif mode=="auto" then
      for i=1,256 do ring[i]={round,i} end
    end
    for i=1,2048 do t[keys[i]]=i end
  end
end
for _,mode in ipairs{"stop","auto","collect"} do
  local times = {}
  for rep=0,7 do
    collectgarbage("collect")
    collectgarbage(mode=="auto" and "restart" or "stop")
    local start = os.clock()
    run(mode)
    times[rep]=(os.clock()-start)*1e9/(2048*64)
    for i=1,2048 do assert(t[keys[i]]==i) end
    collectgarbage("restart")
  end
  table.sort(times)
  print("churn_"..mode,times[4])
end
