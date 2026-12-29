-- Also runnable on PUC Lua 5.1.5. The four strings collide at size 4.
local expected = arg[1]=="off" and "i,y,q,a" or "a,q,i,y"
local function order(t)
  local s={}
  for k,v in pairs(t) do
    assert(t[k]==v)
    s[#s+1]=k
  end
  return table.concat(s,",")
end

local function collide()
  local t={}
  t.a=1; t.i=2; t.q=3; t.y=4
  assert(order(t)=="i,y,q,a")
  return t
end

collectgarbage("stop")
local t=collide()
t.q=nil
t.q=5
assert(order(t)=="i,y,q,a") -- No GC yet, so the old key is reusable.

for _,mode in ipairs{"","k","v","kv"} do
  local a=collide()
  setmetatable(a,{__mode=mode})
  if mode:find("v") then a.q={} else a.q=nil end
  collectgarbage("collect")
  collectgarbage("stop")
  assert(rawget(a,"q")==nil)
  local k,v=next(a,"q")
  assert(k=="a" and v==1)
  a.q=33
  assert(order(a)==expected and a.q==33)
end

-- In a table with both weak keys and weak values, a slot that was
-- already empty before GC remains reusable, unlike the weak value above.
do
  local a=setmetatable(collide(),{__mode="kv"})
  a.q=nil
  collectgarbage("collect")
  collectgarbage("stop")
  assert(rawget(a,"q")==nil and next(a,"q")=="a")
  a.q=33
  assert(order(a)=="i,y,q,a" and a.q==33 and next(a,"q")=="a")
end

-- next must accept the deleted key even if the key object is still live.
-- Numeric and boolean keys remain usable without a GC identity.
for _,key in ipairs{{},function() end,coroutine.create(function() end),
                     "live",0,1.5,false,true} do
  local a={[key]=1}
  a[key]=nil
  collectgarbage("collect")
  assert(next(a,key)==nil)
  a[key]=2
  assert(a[key]==2 and next(a)==key)
end

local function delete_all()
  local a,seen={},{}
  for i=1,32 do a["item"..i]=i end
  local k,v=next(a)
  local n=0
  while k~=nil do
    assert(not seen[k] and a[k]==v)
    seen[k]=true
    n=n+1
    a[k]=nil
    collectgarbage("collect")
    k,v=next(a,k)
  end
  assert(n==32 and next(a)==nil)
end
delete_all()

-- A dead key must not retain its referent.
local function dropped(mode)
  local key={}
  local a=setmetatable({[key]=true},{__mode=mode})
  local witness=setmetatable({key},{__mode="v"})
  a[key]=nil
  return a,witness
end
for _,mode in ipairs{"","kv"} do
  local a,witness=dropped(mode)
  collectgarbage("collect")
  assert(witness[1]==nil and next(a)==nil)
end
collectgarbage("restart")

-- Exercise constant and dynamic references with allocations in a hot loop.
-- A GC step must not invalidate a hash reference hoisted out of the loop.
local function churn(key)
  local h,ring={stable=1},{}
  h[key]=1
  for i=1,30000 do
    h[key]=nil
    ring[i%32+1]={i}
    assert(h[key]==nil)
    h[key]=i
    assert(h[key]==i and h.stable==1)
  end
  assert(h[key]==30000 and ring[1][1]==29984)
end
collectgarbage("setpause",50)
churn("constant")
churn({})
