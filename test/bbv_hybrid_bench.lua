-- Run each mode in its own fresh process using the default recording limit:
--   src/luajit test/bbv_hybrid_bench.lua [trace|hybrid|tiered|bbv] [iterations] [trials]
-- Intentionally pathological: the second loop is too long to record.
local mode = arg[1] or "hybrid"
local n = tonumber(arg[2]) or 25000
local trials = tonumber(arg[3]) or 7
assert(n >= 1 and n <= 1000000 and n % 1 == 0)
assert(trials > 0 and trials % 2 == 1)
local b, u = require("jit.bbv"), require("jit.util")
jit.off(true)
local repeats = 4200
local run = assert(loadstring("return function(n) local s=0.5 " ..
    "for i=1,n do s=s+i end " ..
    "for j=1,n do " .. ("s=s+j "):rep(repeats) .. "end return s end"))()
local function expected(m) return 0.5 + (1+repeats)*m*(m+1)/2 end
jit.off(expected)
local aborts = 0
local function observer(ev)
  if ev == "abort" then aborts = aborts + 1 end
end
jit.off(observer)
if mode == "hybrid" then b.hybrid()
elseif mode == "tiered" then b.tiered()
elseif mode == "bbv" then b.on()
else assert(mode == "trace", "expected trace, hybrid, tiered or bbv") end
jit.attach(observer, "trace")
assert(run(100000) == expected(100000))
jit.attach(observer)
local trace = u.traceinfo(1)
local before = b.stats().executed
local times = {}
collectgarbage()
for i=1,trials do
  local start = os.clock()
  local result = run(n)
  times[i] = os.clock()-start
  assert(result == expected(n))
end
local blocks = b.stats().executed-before
if mode == "hybrid" or mode == "tiered" then assert(trace and blocks > 0)
elseif mode == "trace" then assert(trace and blocks == 0)
else assert(not trace and blocks > 0) end
table.sort(times)
print(("%s n=%d trials=%d median_ms=%.3f warmup_aborts=%d trace_ir=%d bbv_blocks=%.0f")
  :format(mode, n, trials, 1000*times[(trials+1)/2], aborts,
    trace and trace.nins or 0, blocks))
