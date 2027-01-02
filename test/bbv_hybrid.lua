-- Trace first, BBV for roots blacklisted by the original penalty policy.
-- Run with src/luajit test/bbv_hybrid.lua in a fresh process with jit.util.
local b = require("jit.bbv")
local hasutil, u = pcall(require, "jit.util")
if not hasutil then
  print("skipped - hybrid trace inspection requires jit.util")
  return
end
jit.off(true)
b.off()
jit.flush()
jit.on()

local count = 96
local function kernel(before)
  return assert(loadstring("return function(n) local s=0.5 " ..
    (before and "for i=1,n do s=s+i end " or "") ..
    "for i=1,n do " .. ("s=s+i "):rep(count) .. "end return s end"))()
end
jit.off(kernel)
local function value(n, copies) return 0.5 + copies*n*(n+1)/2 end
jit.off(value)

-- Use a low recording limit to reliably blacklist the long loop, even
-- if the actual machine supports a larger-than-usual trace buffer.
jit.opt.start("maxrecord=32")
local f = kernel(true)
local n = 120000
assert(f(n) == value(n, count+1))
local original, addr = u.tracemc(1)
assert(original and #b.versions(f) == 0)
b.hybrid()
assert(b.status() and b.stats().hybrid)
assert(select(2, u.tracemc(1)) == addr)
assert(f(1000) == value(1000, count+1))
local s = b.stats()
assert(s.compiled > 0 and s.executed >= 1000 and s.failures == 0)
assert(#b.versions(f) > 0 and s.trace_mapped > 0 and s.mapped > 0)
assert(s.trace_mapped+s.mapped <= s.maxmcode*1024)
assert(select(2, u.tracemc(1)) == addr)
print("ok - same function retains a trace and executes blacklisted loop in BBV")

local ticks = 0
debug.sethook(function() ticks = ticks+1 end, "", 11)
assert(f(20) == value(20, count+1))
debug.sethook()
assert(ticks > 0 and b.stats().executed == s.executed)
jit.off()
assert(not b.status() and f(30) == value(30, count+1))
assert(b.stats().executed == s.executed)
jit.on()
assert(b.status() and f(40) == value(40, count+1))
assert(b.stats().executed > s.executed)
print("ok - hooks and global suspension")

b.flush()
assert(b.stats().compiled == 0 and select(2, u.tracemc(1)) == addr)
assert(f(20) == value(20, count+1) and b.stats().executed > 0)
b.off()
assert(not b.status() and not b.stats().hybrid and #b.versions(f)==0)
assert(select(2, u.tracemc(1)) == addr)
b.start("hybrid")
jit.off(f)
assert(f(500) == value(500, count+1) and #b.versions(f) == 0)
jit.opt.start("maxrecord=4000")
jit.on(f)
jit.flush()
assert(f(10000) == value(10000, count+1))
assert(u.traceinfo(1) and #b.versions(f)==0)
print("ok - independent flush, disabled prototype and trace retry")

-- Start in BBV and fall through into a previously cold, recordable loop.
-- Compiling that new root invalidates the old versions of the prototype.
jit.flush()
jit.opt.start("maxrecord=32")
local reverse = assert(loadstring("return function(n,m) local s=0.5 " ..
  "for i=1,n do " .. ("s=s+i "):rep(count) ..
  "end for j=1,m do s=s+j end return s end"))()
assert(reverse(n,0) == value(n,count))
assert(#b.versions(reverse) > 0 and not u.traceinfo(1))
assert(reverse(200,10000) == value(200,count)+50005000)
assert(u.traceinfo(1) and #b.versions(reverse) == 0)
assert(reverse(200,10000) == value(200,count)+50005000)
assert(u.traceinfo(1) and #b.versions(reverse) > 0)
print("ok - a BBV exit preserves hotcounting for the next loop")

-- Fill BBV first, then let Trace claim the entire 64 KiB code budget.
jit.flush()
jit.opt.start("maxrecord=32", "sizemcode=64", "maxmcode=64")
local long = kernel(false)
assert(long(n) == value(n,count))
assert(b.stats().mapped > 0 and b.stats().trace_mapped == 0)
local function sum(m)
  local total = 0.5
  for i=1,m do total = total+i end
  return total
end
assert(sum(10000) == value(10000,1))
s = b.stats()
assert(s.evictions > 0 and s.mapped == 0 and s.trace_mapped == 65536)
-- Eviction delays a new compilation attempt for BBV_COOLDOWN probes.
assert(long(2048) == value(2048,count))
assert(b.stats().failures > 0 and b.stats().mapped == 0)
jit.opt.start("maxmcode=2048")
assert(long(100) == value(100,count) and b.stats().executed > 0)
print("ok - Trace priority, budget eviction and recovery")

b.on(1,4)
assert(b.status() and not b.stats().hybrid and not u.traceinfo(1))
assert(sum(10000) == value(10000,1) and b.stats().executed > 0)
b.hybrid()
assert(b.stats().compiled==0 and b.stats().hybrid)
assert(sum(10000) == value(10000,1) and u.traceinfo(1))
b.off()
jit.flush()
print("ok - switching between exclusive and hybrid modes")
