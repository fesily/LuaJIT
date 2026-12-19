local stats=require("jit.util").mjitstats
local function read(t) return t.x+1 end
local function warm() for i=1,25 do assert(read({x=i})==i+1) end end
jit.off(warm)
local n=stats().compiled
warm()
assert(stats().enabled and stats().compiled>n and stats().mcode_bytes>0)
n=stats().compiled
jit.off(read)
warm()
assert(stats().compiled==n)
jit.on(read)
warm()
assert(stats().compiled>n)
n=stats().compiled
jit.flush(read)
warm()
assert(stats().compiled>n)
