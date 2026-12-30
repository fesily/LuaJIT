-- Run unchanged on PUC 5.1.5 and the compatibility build.
local function prefix(k,v) return {11,[k]=v} end
local function dense(k,v) return {false,11,"hi",[k]=v} end
local function repeated(k,v) return {false,11,[k]=v,[k]=v+1} end
local function holes(x,k,v) return {nil,x,false,22,"hi",[k]=v} end
local function keyed(k,v) return {a=1,11,22,[k]=v} end
local function tail(k,x,...) return {x,[k]=55,...} end
local function multi(x) return x,nil,x+1 end
local calls=0
local function change()
  calls=calls+1
  return 99
end
local function shadow(x) return {x,[1]=change()} end
local function snapshot()
  local x=1
  local function mutate() x=x+1 return 9 end
  return {x,[1]=mutate(),x}
end
for i=1,500 do
  local k=i%6
  local t=prefix(k,i)
  assert(t[1]==11 and (k==1 or t[k]==i))
  t=dense(k,i)
  assert(t[1]==false and t[2]==11 and t[3]=="hi")
  if k<1 or k>3 then assert(t[k]==i) end
  t=repeated(k,i)
  assert(t[1]==false and t[2]==11)
  if k<1 or k>2 then assert(t[k]==i+1) end
  t=holes(nil,k,i)
  assert(t[1]==nil and t[2]==nil and t[3]==false and t[4]==22 and t[5]=="hi")
  assert(keyed("a",i).a==i)
  t=tail(1,i,multi(i))
  assert(t[1]==i and t[2]==i and t[3]==nil and t[4]==i+1)
  assert(shadow(i)[1]==i)
  t=snapshot()
  assert(t[1]==1 and t[2]==2)
end
assert(calls==500)
assert(not pcall(dense,nil,1) and not pcall(dense,0/0,1))
assert(dense(false,1)[false]==1 and dense(1.5,2)[1.5]==2)
local key=setmetatable({}, {__eq=function() error("unexpected equality") end})
assert(dense(key,3)[key]==3)

-- Repeated keyed writes must not expand a short conditional past the
-- bytecode jump limit. Use distinct keys, including ones in the pending list.
do
  local fields = {}
  for i=1,332 do fields[i]="[k+"..i.."]=x" end
  local src="local b,k,x=...; if b then return {"..string.rep("7,",49)..
            table.concat(fields,",").."} end"
  local make=assert(loadstring(src))
  assert(make(false,0,42)==nil)
  for _,k in ipairs{0,50} do
    local t=make(true,k,42)
    for i=1,49 do assert(t[i]==7) end
    for i=math.max(50,k+1),k+332 do assert(t[i]==42) end
  end
end

-- Rebuild the pending-key set when the list grows or a batch is flushed.
do
  local src="local k,x=...; return {"..string.rep("x,",49)..
    "[k]=1,[k]=2,[k]=3,x,nil,x,x,[k]=4,[k]=5,[k]=6,x,[k]=7,[k]=8}"
  local make=assert(loadstring(src))
  for k=49,55 do
    local t=make(k,12)
    assert(t[49]==(k==49 and 8 or 12) and t[50]==(k==50 and 8 or 12))
    if k==55 then assert(t[k]==8) end
    assert(t[51]==nil and t[52]==12 and t[53]==12 and t[54]==12)
  end
end

-- Only entries in the unfinished SETLIST batch take precedence.
for _,n in ipairs{1,2,48,49,50,51,99,100,101,249,250,255,256,257,300,301} do
  for _,kind in ipairs{"constant","dynamic","mixed"} do
    local fields={}
    for j=1,n do
      fields[j]=(kind=="dynamic" or (kind=="mixed" and j%3==0)) and "x" or "7"
    end
    local code="return function(x,k,f) return {"..table.concat(fields,",")..",[k]=99,f(x)} end"
    local make=assert(loadstring(code))()
    for _,k in ipairs{1,n,math.max(1,n-1),n+1} do
      local t=make(8,k,multi)
      for j=1,n do
        local want=fields[j]=="x" and 8 or 7
        if j==k and j<=n-n%50 then want=99 end
        assert(t[j]==want,code.." key "..k.." index "..j)
      end
      assert(t[n+1]==8 and t[n+2]==nil and t[n+3]==9)
    end
  end
end

-- A dynamic first field avoids a constant template. Above 2048 list
-- entries Lua 5.1 rounds these arrays up to 2304. The fourth hash slot
-- must still be available for key 2305 after the constructor runs.
for n=2048,2050 do
  local src="return function(x) return {x,a=x,b=x,c=x,"..
    string.rep("1,",n-1).."} end"
  local make=assert(loadstring(src))()
  local t=make(7)
  assert(t[1]==7 and t[n]==1 and next(t,n)=="a", n)
  if n>2048 then assert(next(t,2048)==2049) end
  t[2305]=2
  assert(next(t,n)=="a" and t[2305]==2, n)
  -- Only the rounded-up arrays can still accept 2304 without a rehash.
  t[2304]=3
  assert(next(t,n)==2304 and next(t,2304)==(n==2048 and 2305 or "a"), n)
end

-- The final call can grow the array and reinsert hash entries. Run
-- past hotloop to catch a recorder that places its results in the hash.
for _,n in ipairs{50,102} do
  local src="return function(k,g) return {a=10,"..string.rep("1,",n)..
    "[k]=1,true,31,[k]=g(),g()} end"
  local f=assert(loadstring(src))()
  local function g() return 56,66 end
  for i=1,200 do
    local t=f(0,g)
    assert(t[n+3]==56 and t[n+4]==66 and t[0]==56)
    assert(next(t,n+4)==0 and next(t,0)=="a")
  end
end

-- The 49 pending values cannot all be copied to scratch registers here.
if jit then
  local names={}
  for i=1,197 do names[i]="x"..i end
  for _,n in ipairs{49,99} do
    local src="return function(k,x) local "..table.concat(names,",")..
      " local t={"..string.rep("x,",n).."[k]=42} return t end"
    local make=assert(loadstring(src))()
    for i=1,200 do
      assert(make(n,i)[n]==i and make(0,i)[0]==42)
      if n==99 then assert(make(1,i)[1]==42) end
    end
  end
end

-- A TSETM resize must preserve a logical one-slot hash. A subsequent
-- integer insertion forces a rehash instead of using the spare node.
local function pair() return 1,2 end
local function empty() end
local function pack(...) return {...} end
local function prepend(x,...) return {x,...} end
local function delayed(x,k) return {false,11,x,nil,4,[k]=42} end
local function effects(k)
  local x=10
  local function change() x=20 return 42 end
  return {x,x,[k]=change(),x}
end
for i=1,500 do
  local t={a=1,pair()}
  t[3]=44
  assert(next(t,2)==3 and next(t,3)=="a")
  t={[0]=1,pair()}
  t[3]=44
  assert(next(t,2)==3 and next(t,3)==0)
  t={nil,nil,empty()}
  t[3]=33
  t[2]=44
  assert(next(t)==3 and next(t,3)==2)
  assert(#{nil,1,empty()}==2)
end
-- Separate hot loops so mixed constructors cannot blacklist these traces.
for i=1,500 do
  local t=pack(nil,i)
  assert(#t==2 and t[2]==i)
  local u=prepend(nil,i,nil,i)
  assert(#u==4 and u[2]==i and u[4]==i)
end
for i=1,500 do
  local k=i%7
  local t=delayed(nil,k)
  assert(t[1]==false and t[2]==11 and t[3]==nil and t[4]==nil and t[5]==4)
  if k==0 or k==6 then assert(t[k]==42) end
  t=effects(k)
  assert(t[1]==10 and t[2]==10 and t[3]==20)
end
