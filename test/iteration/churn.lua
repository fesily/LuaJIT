-- Run with either Lua 5.1 or LuaJIT. Compare stdout between VMs.
-- "stop" isolates table layout. "collect" periodically collects deleted
-- string keys. "auto" lets each VM schedule collection independently.
local mode = arg[1] or "stop"
local interval = tonumber(arg[2]) or 90
assert(interval > 0 and interval%30 == 0, "collection interval must be a multiple of 30")
if mode ~= "auto" then collectgarbage("stop") end
for seq=1,1000 do
  local t,x = {},seq
  local function rnd(n)
    x = x*16807%2147483647
    return x%n
  end
  for step=1,300 do
    local a = rnd(50)
    local k = ({a,a,a,a,a-5,a+.5,"key"..a})[rnd(7)+1]
    if rnd(3)==0 then t[k]=nil else t[k]=step end
    if step%30==0 then
      if mode=="collect" and step%interval==0 then
        collectgarbage("collect")
        collectgarbage("stop")
      end
      local s = {}
      for key,v in pairs(t) do
        assert(t[key]==v)
        s[#s+1]=key.."="..v
      end
      print(seq,step,table.concat(s,","))
    end
  end
end
