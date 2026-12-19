-- Live bytes per retained table, excluding the preallocated outer array.
local new=require("table.new")
local N=20000
for _,n in ipairs{0,1,2,4,8,16,32,64,128} do
  local a=new(N,0)
  for i=1,N do a[i]=false end
  for i=1,1000 do a[i]=new(n,0) end
  for i=1,1000 do a[i]=false end
  collectgarbage("collect")
  collectgarbage("stop")
  local before=collectgarbage("count")
  for i=1,N do a[i]=new(n,0) end
  local used=collectgarbage("count")-before
  print(n,used*1024/N)
  assert(#a==N)
  collectgarbage("restart")
end
