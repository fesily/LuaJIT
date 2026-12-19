jit.opt.start("hotloop=5")
local function add(a,b,c) return a+b+c end
local function loop(n,...)
  local sum=0
  for i=1,n do sum=sum+add(...) end
  return sum
end
assert(loop(2000,1,2,3)==12000)
assert(loop(2000,3,4,5,6)==24000)
assert(require("jit.util").traceinfo(1))
