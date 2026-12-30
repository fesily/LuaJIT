-- A fused memory operand must still read the value from before the write.
-- The first machine-code allocation can turn the JIT off during a loop.
local expect_jit = jit.status()
local ffi = require("ffi")
local hasutil, util = pcall(require, "jit.util")
if expect_jit and not hasutil then
  io.stderr:write("SKIP: jit.util is required to verify compiled loops\n")
  os.exit(77)
end

ffi.cdef[[void *memmove(void *, const void *, size_t);]]

local src = ffi.new("double[33]", {1, 3})
local buf = ffi.new("double[32]")
local function callxs()
  local sum = 0
  for i = 1, 100 do
    ffi.C.memmove(buf, src, 8)
    local first = buf[0]
    ffi.C.memmove(buf, src + 1, 8)
    sum = sum + (buf[0] - first)
  end
  return sum
end

local function xbar()
  local sum = 0
  for i = 1, 100 do
    -- Large enough to use the memcpy call and XBAR instead of inline stores.
    ffi.copy(buf, src, 256)
    local first = buf[0]
    ffi.copy(buf, src + 1, 256)
    sum = sum + (buf[0] - first)
  end
  return sum
end

jit.opt.start("hotloop=5")
local function run(fn, name)
  jit.flush()
  local sum = fn()
  if expect_jit then
    local trace = util.traceinfo(1)
    assert(jit.status() and trace and trace.linktype == "loop",
           name.." expected a compiled loop")
  end
  return sum
end

local a, b = run(callxs, "CALLXS"), run(xbar, "XBAR")
assert(a == 200 and b == 200, ("expected 200 each, CALLXS=%g XBAR=%g"):format(a, b))
