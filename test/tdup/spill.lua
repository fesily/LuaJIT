-- Exercise fallback after two buffered strings, nested construction and GC.
collectgarbage("setpause", 50)
collectgarbage("setstepmul", 500)
local fields={}
for i=1,128 do fields[i]="k"..i.."="..i end
local tail=table.concat(fields,",")
for i=1,100 do
  local name="name"..i
  local head="local v=...;return {"..name.."=v,b=nil,"
  assert(not loadstring(head.."c=1,["))
  local f=assert(loadstring(head.."[0]=4,t={x=1,y=2,z=v},"..tail.."}"))
  collectgarbage("step", 50)
  local t=f(42)
  assert(t[name]==42 and t.b==nil and t[0]==4 and t.t.z==42)
  for j=1,128 do assert(t["k"..j]==j) end
  local g=assert(loadstring(head.."c=1,d=2,e=3,f=4,g=5}"))
  local a,b=g(11),g(12)
  assert(a[name]==11 and b[name]==12 and a.c==1 and b.g==5)
  -- Stay inline across nested table/function, then spill afterwards.
  local h=assert(loadstring("local v=...;return {"..name.."={x=1,y=2,z=v},b=function() return v end,c=3,d=4}"))
  local ht=h(99)
  assert(ht[name].z==99 and ht.b()==99 and ht.c==3 and ht.d==4)
  assert(not loadstring("local v=...;return {"..name.."={x=1,y=2},b=function() return v end,["))
  assert(not loadstring("local v=...;return {"..name.."={x=1,y=2},b=function() return v end,c=3,["))
end
print("spill OK")
