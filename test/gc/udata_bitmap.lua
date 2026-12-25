-- Exercise adjacent removals, gaps, dynamic __gc and resurrection on classic GC.
local function check(n, force)
  collectgarbage("collect")
  collectgarbage("stop")
  local seen,keep,raised,bad={}, {}, {}, 0
  local wk=setmetatable({}, {__mode="k"})
  local wv=setmetatable({}, {__mode="v"})
  local function add(i)
    local u=newproxy(true)
    local mt=getmetatable(u)
    if i%3==0 then mt.__gc=function() seen[#seen+1]=-i end end
    wk[u]=i;wv[i]=u
    mt.__gc=function(x)
      -- Errors raised inside __gc are caught by the collector, so record
      -- failures and check them after collection. Only count passing calls.
      if not (wk[x]==i and wv[i]==nil) then bad=bad+1; return end
      seen[#seen+1]=i
      if i%11==0 then raised[i]=x end
    end
    if i%5==0 then keep[i]=u end
    if i%13==0 then mt.__gc=nil end
  end
  for i=1,n do add(i) end
  for i=1,4 do collectgarbage("step",1) end
  if force then collectgarbage("collect")
  else while not collectgarbage("step",16) do end end
  assert(bad==0, "weak userdata check failed in __gc: "..bad)
  local k=0
  for i=n,1,-1 do
    if i%5~=0 and i%13~=0 then
      k=k+1
      assert(seen[k]==i,i)
      if i%11==0 then assert(wk[raised[i]]==i) end
    end
  end
  assert(k==#seen)
  keep={}
  collectgarbage("collect")
  for i=n,1,-1 do
    if i%5==0 and i%13~=0 then k=k+1;assert(seen[k]==i,i) end
  end
  assert(#seen==k)
  raised={}
  collectgarbage("collect")
  collectgarbage("collect")
  assert(#seen==k and not next(wk) and not next(wv))
end
for _,n in ipairs({63,64,65,4097,8192}) do
  check(n,true)
  check(n,false)
end
collectgarbage("restart")
print("udata order, replacement, removal and resurrection passed")

-- Additional internal invariants when run with udata_bitmap_check.c.
if rawget(_G,"audit") then
  collectgarbage("collect")
  collectgarbage("stop")
  local count, keep, weak = 0, {}, setmetatable({}, {__mode="v"})
  local function add(i)
    local u=newproxy(true)
    getmetatable(u).__gc=function(x)
      if keep.rescued==x then count=-1000000 end
      count=count+1
    end
    weak[i]=u
    if i%7==0 then keep[i]=u end
  end
  for i=1,4096 do add(i) end
  assert(slice())
  keep.rescued=assert(weak[1])
  for i=4097,8192 do
    add(i)
    if i%17==0 then slice() end
    if i%97==0 then audit() end
  end
  for i=1,3000 do
    slice()
    if i%79==0 then audit() end
  end
  collectgarbage("collect")
  audit()
  assert(count==8192-math.floor(8192/7)-1,count)
  keep={}
  collectgarbage("collect")
  collectgarbage("collect")
  assert(count==8192)
  audit()
  collectgarbage("stop")
  local parent=newproxy(true)
  getmetatable(parent).__gc=onclose
  for i=1,8192 do newproxy(parent) end
  assert(slice())
  audit()
end
