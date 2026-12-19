local info=require'jit.util'.shapeinfo
local function build(i) local t={} t.a=i t.b=i+1 return t end
local a,b=build(1),build(5)
assert(info(a)>0 and info(a)==info(b))
local _,_,h=info(a)
for i=1,20 do assert(rawget(b,'b')==6 and b.b==6) end
assert(select(3,info(a))>h)
for i=1,2000 do a['key'..i]=i end
for i=1,2000 do assert(a['key'..i]==i) end
b.b=nil
setmetatable(b,{__index={b=88}})
collectgarbage()
assert(a.b==2 and b.b==88)
print('shapes OK')
