-- Invoked by native.sh. Keep the sampling driver out of the trace.
jit.off(true)
local ffi = require "ffi"
local util = require "jit.util"
local prof = require("misc").sysprof
local mode, library, path = ...
ffi.cdef "int native_work(int);"
local lib = ffi.load(library)
local function run(n)
  local sum = 0
  for i = 1, n do sum = sum + lib.native_work(i) end
  return sum
end

jit.flush()
jit.opt.start("hotloop=5", "hotexit=250")
local n = 4096
local expected = n * (4096 * 4095 / 2 + 1) + n * (n + 1) / 2
assert(run(n) == expected)
local code, addr = util.tracemc(1)
assert(code, "native loop did not compile")

assert(prof.start{mode = mode, interval = 1, path = path})
local deadline = os.clock() + 0.1
repeat assert(run(n) == expected) until os.clock() >= deadline
assert(prof.stop())
local report = assert(prof.report())
assert(report.vmstate.TRACE > 0, "no JIT samples")
local after, ptr = util.tracemc(1)
assert(after == code and ptr == addr, "lost or changed precompiled trace")
print(report.samples)
