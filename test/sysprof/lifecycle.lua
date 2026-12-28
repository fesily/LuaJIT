-- Linux x64 with FFI. Pass "reuse" to require in-place reuse under a
-- 128 KiB machine code budget when built together with LJ_OPT_MCODE_REUSE.
package.path = "tools/?.lua;src/?.lua;" .. package.path
local prof = require("misc").sysprof
local util = require "jit.util"
local reuse = arg[1] == "reuse"
local path = arg[2] or os.tmpname()
jit.off(true, true)
jit.flush()
jit.opt.start("hotloop=5", "hotexit=250", "maxtrace=64", "sizemcode=64",
              "maxmcode=" .. (reuse and 128 or 2048))

local function compile(name)
  local f = assert(loadstring([[
    local sum, n = 0, ...
    for i = 1, n do
      sum = sum + i
    end
    return sum
  ]], "@" .. name))
  assert(f(100) == 5050)
  return f
end

local function sample(f)
  -- A single long call keeps the loop exit cold.
  assert(f(80000000) == 3200000040000000)
end

-- Trace 1 predates the session. Hold it across GC and do not call it
-- during churn, so an accidental global flush cannot be hidden by a re-JIT.
local anchor = compile("before.lua")
local code, addr = util.tracemc(1)
assert(code)
assert(prof.start{mode = "C", interval = 1, path = path})
sample(anchor)
local seen, recycled = {}, false
for round = 1, 64 do
  -- Grow the VM's trace array mid-session, then reuse the same IDs.
  if round == 33 then jit.opt.start("maxtrace=192") end
  local count = round <= 32 and 24 or 72
  local funcs = {}
  for i = 1, count do
    funcs[i] = compile("temporary.lua")
    local bytes, pc = util.tracemc(i + 1)
    assert(bytes)
    if seen[pc] then recycled = true end
    seen[pc] = true
  end
  funcs = nil
  collectgarbage()
  collectgarbage()
  assert(not util.traceinfo(2) and not util.traceinfo(count + 1))
  local bytes, pc = util.tracemc(1)
  assert(bytes == code and pc == addr, "lost the pinned trace")
end
assert(not reuse or recycled, "no recycled code address observed")
assert(anchor(100) == 5050)
jit.flush()
assert(not util.traceinfo(1))
sample(compile("after.lua"))
assert(prof.stop())
local report = assert(prof.report())

-- Both generations of trace 1 must retain their own source locations.
local reader = require("utils.bufread").new(path)
local symbols = require("utils.symtab").parse(reader)
local _, samples = require("sysprof.parse").parse(reader, symbols)
assert(#samples == report.samples)
local found = {}
for _, s in ipairs(samples) do
  for _, f in ipairs(s.frames) do
    if f.kind == "trace" and f.traceno == 1 then
      assert(f.chunk == "@before.lua" or f.chunk == "@after.lua")
      if f.line and f.line >= 2 then found[f.chunk] = true end
    end
  end
end
assert(found["@before.lua"] and found["@after.lua"], "missing trace locations")
os.remove(path)
print("sysprof lifecycle: ok")
