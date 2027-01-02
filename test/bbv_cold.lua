-- First invocation of a fresh prototype. The VM and compiler workspaces
-- are reusable. Loading, flushing and reading counters are outside timing.
-- Usage: src/luajit test/bbv_cold.lua [mode] [samples] [batches] [warmup]
local b = require("jit.bbv")
local mode = arg[1] or "tiered"
local samples, batches = tonumber(arg[2]) or 200, tonumber(arg[3]) or 9
local warmup = tonumber(arg[4]) or (mode == "bbv" and 1 or 8)
assert(samples > 0 and samples%1 == 0 and batches > 0 and batches%2 == 1)
jit.off(true, true)
if mode == "bbv" then b.on(warmup,4)
elseif mode == "tiered" then b.tiered(warmup,4)
elseif mode == "hybrid" then b.hybrid()
elseif mode == "trace" then b.off() jit.on()
elseif mode == "interp" then b.off() jit.off()
else error("choose interp, bbv, trace, hybrid or tiered") end

local clock = os.clock
local function expr(x) return (x+1.25)*2.5 end
local function sum(n)
  local s = 0.5
  for i=1,n do s=s+i end
  return s
end
local function branch(n)
  local i, s = 1, 0.5
  while i<=n do
    if i%2 == 0 then s=s-i else s=s+i end
    i=i+1
  end
  return s
end
local cases = {{"expr",expr,3.5},{"warm",sum,24},{"warm-branch",branch,24},
               {"hot",sum,512},{"hot-branch",branch,512}}
print(("%s %s %s  %s  %d samples x %d batches  CPU us/first call")
      :format(jit.version,jit.os,jit.arch,mode,samples,batches))
print("kernel             median    blocks   versions    traced%   promotions")
for _,case in ipairs(cases) do
  local name, original, n = unpack(case)
  local expected, bytecode = original(n), string.dump(original)
  local times, blocks, compiled, traced, promoted = {},0,0,0,0
  for batch=1,batches do
    local elapsed = 0
    collectgarbage()
    collectgarbage("stop")
    for j=1,samples do
      local fn = assert(loadstring(bytecode))
      jit.on(fn)
      jit.flush()
      jit.opt.start("hotloop=56")
      local t = clock()
      local result = fn(n)
      elapsed = elapsed+(clock()-t)
      assert(result == expected, name)
      local s = b.stats()
      assert(s.failures == 0)
      blocks,compiled = blocks+s.executed,compiled+s.compiled
      -- Earlier exclusive BBV builds have no trace mapping counter.
      traced = traced+((s.trace_mapped or 0) > 0 and 1 or 0)
      promoted = promoted+(s.promotions or 0)
    end
    collectgarbage("restart")
    times[batch] = elapsed*1e6/samples
  end
  table.sort(times)
  local count = samples*batches
  print(("%-14s %10.3f %9.2f %10.2f %10.2f %12.2f")
    :format(name,times[(batches+1)/2],blocks/count,compiled/count,
            traced*100/count,promoted/count))
end
