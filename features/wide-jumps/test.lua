local s="local x=0; if ... then "..string.rep("x=x+1;",40000).."end; return x"
local f=assert(loadstring(s))
assert(f(false)==0 and f(true)==40000)
assert(assert(loadstring(string.dump(f)))(true)==40000)
