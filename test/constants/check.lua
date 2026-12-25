-- Run with "counter", "ext" or "both".
local mode=assert(arg[1])
local function compile(src)
  local f=assert(loadstring(src,"=constants"))
  collectgarbage()
  assert(#string.dump(f)>0)
  return f
end
if mode~="ext" then
  for _,n in ipairs{32766,32767,32768,32769,100000} do
    local f=compile("local x=...;return {"..string.rep("x,",n).."a=32,42,x,...}")
    local t=f(4,nil,66)
    for i=1,n do assert(t[i]==4) end
    assert(t.a==32 and t[n+1]==42 and t[n+2]==4 and t[n+3]==4 and
           t[n+4]==nil and t[n+5]==66)
  end
  local f=compile("local x=...;return {"..string.rep("1,",33000)..string.rep("x,",100000).."}")
  local t=f(3)
  assert(t[33000]==1 and t[33001]==3 and t[133000]==3)
  assert(require("jit.util").funcinfo(f).nconsts<10)
end
if mode~="counter" then
  local a={}
  for i=1,131072 do a[i]="x="..i..".5" end
  local numbers="local x;"..table.concat(a,";")..";"
  local f=compile(numbers.."local y=0;for i=1,1000 do y=y+999999.5 end;return x,y")
  jit.flush()
  local x,y=f()
  assert(x==131072.5 and y==999999500)
  if jit.status() then assert(require("jit.util").traceinfo(1)) end
  local t=compile(numbers.."return {"..string.rep("x,",300).."...}")(22,nil,44)
  assert(t[300]==131072.5 and t[301]==22 and t[303]==44)
  for i=1,70000 do a[i]="x='v"..i.."'" end
  local strings="local x;"..table.concat(a,";",1,70000)..";"
  local g=compile(strings..[[
    assert(x=="v70000" and x~="v69999")
    v70000=x
    local function child() return v70000 end
    return v70000,child
  ]])
  local s,child=g()
  assert(s=="v70000" and child()==s)
  v70000=nil
  for i=1,70000 do a[i]="{x="..i..".5,y=0}" end
  local nested=compile("return {"..table.concat(a,",",1,70000).."}")
  local tabs=nested()
  collectgarbage()
  for i=1,70000 do assert(tabs[i].x==i+.5 and tabs[i].y==0) end
  local h=compile(strings.."local t;for i=1,1000 do t={name='test',i} end;return t")
  local last=h()
  assert(last.name=="test" and last[1]==1000)
end
print("PASS",mode)
