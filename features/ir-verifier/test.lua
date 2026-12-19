local a={}
jit.opt.start("hotloop=5")
local sum=0
for i=1,5000 do
  a[i]={x=i}
  sum=sum+a[i].x
end
collectgarbage()
assert(sum==12502500 and a[5000].x==5000)
assert(require("jit.util").traceinfo(1))
