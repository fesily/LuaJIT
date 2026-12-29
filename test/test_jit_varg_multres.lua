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

-- A root trace can return more slots than its starting frame holds.
-- Exercise the assembler's stack check without adding a callee frame.
if enabled then
  local function relay(...)
    repeat return ... until true
  end
  jit.flush()
  for i = 1, 100 do
    local a, b, c, d, e, f = relay(i, false, "test", nil, i+1, true)
    assert(a == i and b == false and c == "test" and d == nil and e == i+1 and f == true)
  end
  local trace = assert(util.traceinfo(1))
  assert(trace.linktype == "return", trace.linktype)
  local snap = util.tracesnap(1, trace.nexit-1)
  -- Allow for both frame header slots on FR2 builds.
  assert(snap[1] > util.funcinfo(relay).stackslots + 2)
  local ok, a, b, c, d, e, f = coroutine.resume(coroutine.create(relay),
                                                11, false, "co", nil, 12, true)
  assert(ok and a == 11 and b == false and c == "co" and d == nil and e == 12 and f == true)
end
