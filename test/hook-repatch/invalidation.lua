-- Directly inspect entry bytecodes, not just the lifetime of trace metadata.
jit.off(true,true)
local u=require("jit.util")
local names=require("jit.vmdef").bcnames
local function op(x)
  local p=x%256*6
  return names:sub(p+1,p+6):match("%S+")
end
local function read(f)
  local out={}
  for pc=0,u.funcinfo(f).bytecodes-1 do out[pc]=u.funcbc(f,pc) end
  return out
end
local function same(f,s)
  for pc=0,#s do
    local x=u.funcbc(f,pc)
    assert(x==s[pc],pc.." "..op(x).." vs "..op(s[pc]))
  end
end
local function make(i)
  return assert(loadstring("return function(n) local s="..i..
    ";for j=1,n do s=s+j end; return s end"))()
end
local function warm(f,i)
  for j=1,40 do assert(f(256)==32896+i) end
  -- Hotcount slots can collide. Confirm an installed entry before testing it.
  for k=1,8 do
    if op(u.funcbc(f,0))=="JFUNCF" then break end
    for j=1,64 do assert(f(256)==32896+i) end
  end
  local bc=read(f)
  local loop
  for pc=1,#bc do if op(bc[pc])=="JFORL" then loop=pc end end
  assert(loop and op(bc[0])=="JFUNCF")
  return bc,loop,math.floor(bc[loop]/65536)%65536
end
local function noop() end
local function gc() collectgarbage(); collectgarbage() end
local starts=0
local function trace(ev) if ev=="start" then starts=starts+1 end end
jit.opt.start("hotloop=5","hotexit=2","maxtrace=4096")
jit.flush()
jit.attach(trace,"trace")
for _,action in ipairs{"gc","id","func","off","off-on","all"} do
  jit.flush()
  local a,b=make(1),make(2)
  local a0,b0=read(a),read(b)
  local a1,pc,id=warm(a,1)
  local b1,_,bid=warm(b,2)
  local mc,addr=u.tracemc(bid)
  assert(mc)
  starts=0
  debug.sethook(noop,"c")
  same(a,a0)
  same(b,b0)
  if action=="id" then
    jit.flush(id)
    -- The trace may remain queryable before GC. Its loop must stay unlinked.
    assert(u.traceinfo(id))
  elseif action=="func" then jit.flush(a)
  elseif action=="off" then jit.off(a)
  elseif action=="off-on" then jit.off(a); jit.on(a)
  elseif action=="all" then jit.flush()
  else gc() end
  debug.sethook(noop,"r")
  assert(a(256)==32897 and b(256)==32898)
  if action~="id" then gc() end
  debug.sethook()
  assert(starts==0)
  if action~="all" then
    same(b,b1)
    local blob,ptr=u.tracemc(bid)
    assert(blob==mc and ptr==addr)
  else
    same(b,b0)
  end
  if action=="gc" then same(a,a1)
  elseif action=="id" then
    assert(u.funcbc(a,0)==a1[0])
    for i=1,#a0 do assert(u.funcbc(a,i)==a0[i]) end
  else same(a,a0) end
  if action=="off" then
    for j=1,64 do assert(a(256)==32897) end
    assert(starts==0)
    jit.on(a)
  end
  if action=="id" then
    assert(a(256)==32897 and u.funcbc(a,pc)==a0[pc])
    jit.flush(a)  -- Also unlink the independent compiled function header.
  end
  if action~="gc" then
    warm(a,1)
    assert(starts>0)
  end
  print(action,"ok")
end
jit.attach(trace)
-- Collect dead owners, keep selected prototypes, then reuse trace slots.
jit.flush()
local weak=setmetatable({},{__mode="v"})
local kept,images,deadids,owners={},{},{},{}
for i=1,96 do
  local f=make(i)
  local image,_,id=warm(f,i)
  weak[i]=f
  owners[i]=f
  if i%4==0 then kept[i]=f; images[i]=image else deadids[id]=true end
end
debug.sethook(noop,"c")
owners=nil
gc()
for i=1,96 do assert(weak[i]==kept[i]) end
for id in pairs(deadids) do assert(not u.traceinfo(id)) end
debug.sethook()
for i,f in pairs(kept) do
  same(f,images[i])
  assert(f(256)==32896+i)
end
local reused=0
for i=1,72 do
  local _,_,id=warm(make(i+200),i+200)
  if deadids[id] then reused=reused+1; deadids[id]=nil end
end
assert(reused>0)
for i,f in pairs(kept) do assert(f(256)==32896+i) end
-- Enter and leave hooks between small incremental GC steps.
for i=1,300 do
  if i%5==0 then warm(make(i),i) end
  collectgarbage("step",1)
  debug.sethook(noop,"c")
  collectgarbage("step",1)
  debug.sethook()
  assert(kept[4](256)==32900)
end
print("collection and slot reuse ok")
-- An iterator may despecialize while paused. Do not put the old JLOOP back.
jit.flush()
local tab={}
for i=1,100 do tab[i]=i end
local loop=assert(loadstring([[
  return function(next,t)
    local sum=0
    for k,v in next,t do sum=sum+v end
    return sum
  end
]]))()
local function custom(t,k) return next(t,k) end
local it
for i,x in ipairs(read(loop)) do if op(x)=="ITERN" then it=i end end
for i=1,40 do assert(loop(next,tab)==5050) end
assert(it and op(u.funcbc(loop,it))=="JLOOP")
debug.sethook(noop,"c")
assert(loop(custom,tab)==5050)
debug.sethook()
assert(op(u.funcbc(loop,it))=="ITERC" and loop(custom,tab)==5050)
print("iterator change ok")

-- Disable a parent and child recursively inside a hook, then drop the mask
-- before returning. Re-enabling must compile fresh entries.
jit.flush()
local parent=assert(loadstring([[
  return function()
    return function(n)
      local s=7
      for i=1,n do s=s+i end
      return s
    end
  end
]]))()
local child=parent()
local before=read(child)
warm(child,7)
local changed=false
debug.sethook(function()
  if debug.getinfo(2,"f").func==child then
    changed=true
    jit.off(parent,true)
    gc()
    debug.sethook()
  end
end,"c")
assert(child(256)==32903 and changed)
for i=1,32 do assert(child(256)==32903) end
for pc,x in pairs(read(child)) do
  local name=op(x)
  assert(name~="JFUNCF" and name~="JFORL" and name~="JFORI")
end
jit.on(parent,true)
same(child,before)
warm(child,7)
print("recursive disable ok")
