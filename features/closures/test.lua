local count=require'jit.util'.preclosed
jit.opt.start('hotloop=5')
local f={}
for i=1,3000 do local a=i*3 f[i]=function() return a end end
collectgarbage()
for i=1,3000 do assert(f[i]()==3*i) end
print('preclosed',count())
assert(count()>1000)
local function pair(x)
  return function() x=x+1 end,function() return x end
end
for i=1,1000 do local inc,get=pair(i) inc() assert(get()==i+1) end
local function fac(i) if i==0 then return 1 end return i*fac(i-1) end
assert(fac(6)==720)
for i=1,500 do local a=i local g=function() return a end a=-a assert(g()==-i) end
