-- Run with guarded limit 65280 (or 8 for the forced fallback build).
local u=require("jit.util")
local names=require("jit.vmdef").bcnames
local limit=tonumber(arg[1]) or 65280
local function compile(n,tail)
  local a={}
  for i=1,n do a[i]="pad='s"..i.."';" end
  return assert(loadstring("local pad;"..table.concat(a)..tail,"=limit"))
end
local function count(f)
  local dup,new,ext=0,0,0
  local function walk(fn)
    local info=u.funcinfo(fn)
    for pc=1,info.bytecodes-1 do
      local ix=u.funcbc(fn,pc)%256*6
      local op=names:sub(ix+1,ix+6)
      if op=="TDUP  " then dup=dup+1 end
      if op=="TNEW  " then new=new+1 end
      if op=="KEXT  " then ext=ext+1 end
    end
    if info.children then
      for i=1,info.gcconsts do
        local child=u.funck(fn,-i)
        if type(child)=="proto" then walk(child) end
      end
    end
  end
  walk(f)
  return dup,new,ext
end
local f=compile(limit-1,"return {x=1,y=2},{x=3,y=4}")
local d,n,e=count(f)
assert(d==1 and n==1 and e==0)
local a,b=f()
assert(a.x==1 and b.y==4 and a~=b)
-- Cross the threshold while parsing the second expression, exercise
-- reserved slots, nested templates, nil markers and MULTRES.
for _,size in ipairs{limit,65535,65536,65537} do
  local g=compile(size,[[
    local v,k=...
    local function many() return 7,nil,8 end
    local t={x=1,y={a=3,b=4},z=pad}
    local r={x=1,y=many()}
    local q={x=1,many()}
    local s={x=1,[k]=v}
    local h={x=1,y=function() return v end}
    local a,b={a=v,a=2},{[k]=3,x=2}
    local y={x=1,y=nil}
    local l={x=1,y=false,}
    local j={x="hi",y=false}
    local z
    for i=1,500 do z={x=1,y=2} end
    return t,r,q,s,h,a,b,y,l,j,z
  ]])
  assert(#string.dump(g)>0)
  collectgarbage()
  local t,r,q,s,h,c,b,y,l,j,z=g(9,"x")
  assert(t.y.a==3 and t.y.b==4 and t.z=="s"..size)
  assert(r.x==1 and r.y==7 and q.x==1 and q[1]==7 and q[2]==nil and q[3]==8)
  assert(s.x==9 and h.y()==9 and c.a==9 and b.x==3)
  assert(y.y==nil and l.y==false and j.x=="hi" and j.y==false and z.y==2)
end
print("limit OK")
