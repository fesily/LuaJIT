local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
local enabled = arg[2] ~= "off"
jit.off(true)
jit.opt.start("hotloop=5")

local function work(i, x, y, z) return (i+x)*y+z end
local function forward(n, ...)
  local sum = 0
  for i = 1, n do sum = sum + work(i, ...) end
  return sum
end

local function pack(n, ...)
  local sum = 0
  for i = 1, n do
    local t = {...}
    sum = sum + t[1] + t[2] + (t[3] or 0)
  end
  return sum
end

local function verify(expect_loop, count)
  local trace = util.traceinfo(1)
  if not expect_loop then
    assert(not trace or trace.linktype ~= "loop")
    return
  end
  assert(trace and trace.linktype == "loop", "expected a compiled loop")
  local loads = 0
  for i = 1, trace.nins do
    local _, ot = util.traceir(1, i)
    local k = bit.rshift(ot, 8)*6
    if vm.irnames:sub(k+1, k+6) == "VLOAD " then loads = loads+1 end
  end
  assert(loads >= count, "missing vararg loads")
end

local n = 2048
jit.flush()
assert(forward(n, 1, 2, 3) == n*(n+6))
verify(enabled, 3)
jit.flush()
assert(pack(n, 1, 2) == 3*n)
verify(enabled, 2)
jit.flush()
assert(pack(n, 1, 2, 3) == 6*n)
verify(false) -- Leave array growth to the VM's bulk TSETM.
