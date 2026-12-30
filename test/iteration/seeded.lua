-- Synthetic placement workload. Compare stdout with Lua 5.1.5, or pass
-- "bench" as the second argument to report median microseconds per seed.
local mode, bench = arg[1] or "stop", arg[2]=="bench"
local function generate(seed)
  local x, score, slots = seed, 0, {}
  local function draw()
    x = x*16807%2147483647
    return x
  end
  for round=1,10 do
    for i=1,30 do
      local id = draw()%64
      local k = id%3==0 and ("slot"..id) or id
      if draw()%3==0 then slots[k]=nil else slots[k]=id+1 end
    end
    for _,v in pairs(slots) do
      score=(score+v*(draw()%65536))%2147483647
    end
  end
  return score
end
local times={}
for rep=0,bench and 7 or 0 do
  collectgarbage("collect")
  collectgarbage(mode=="stop" and "stop" or "restart")
  local t=os.clock()
  for seed=1,1000 do
    local result=generate(seed)
    if not bench then print(seed,result) end
  end
  times[rep]=(os.clock()-t)*1000
end
if bench then table.sort(times); print(times[4]) end
