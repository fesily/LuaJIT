local function f(...) return arg.n,arg[1],arg[3] end
for i=1,1000 do local n,a,b=f(i,nil,3); assert(n==3 and a==i and b==3) end
local function g(...) return ... end
assert(g(42)==42)
