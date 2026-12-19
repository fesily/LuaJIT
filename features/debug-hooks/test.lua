local function f(x) return x+1 end
jit.opt.start("hotloop=3")
for i=1,1000 do assert(f(i)==i+1) end
local n=0
debug.sethook(function()
  if debug.getinfo(2,"f").func==f then n=n+1 end
end,"c")
for i=1,1000 do assert(f(i)==i+1) end
debug.sethook()
assert(n==1000,n)
assert(jit.status())
