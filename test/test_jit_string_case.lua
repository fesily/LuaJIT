-- Run from src with this build's jit/vmdef.lua.
local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
local enabled = arg[2] ~= "off"
jit.off(true)
jit.opt.start("hotloop=5")
local input = {"Abc", "xYz"}
local function verify(op, name, concat)
  jit.flush()
  local function loop()
    local sum = 0
    for i = 1, 2048 do
      local s = op(input[i%2+1])
      if concat then s = "pre/"..s..".lua" end
      sum = sum + #s
    end
    return sum
  end
  assert(loop() == 2048*(concat and 11 or 3))
  local trace = assert(util.traceinfo(1))
  assert(trace.linktype == "loop", trace.linktype)
  local fast, put, buffers, results = false, false, 0, 0
  for i = 1, trace.nins do
    local _, ot, _, id = util.traceir(1, i)
    local k = bit.rshift(ot, 8)*6
    local ins = vm.irnames:sub(k+1,k+6)
    if ins == "CALLA " and vm.ircall[id] == "lj_str_"..name.."_fast" then fast = true end
    if ins == "CALLL " and vm.ircall[id] == "lj_buf_putstr_"..name then put = true end
    if ins == "LOOP  " then buffers, results = 0, 0 end
    if ins == "BUFHDR" then buffers = buffers+1 end
    if ins == "BUFSTR" then results = results+1 end
  end
  if concat or not enabled then
    assert(put and not fast, name.." created an intermediate string")
    assert(buffers == 1 and results == 1, "expected one fused buffer")
  else
    assert(fast and not put, name.." lost the standalone fast path")
  end
end
for _,name in ipairs{"lower","upper"} do
  verify(string[name], name, false)
  verify(string[name], name, true)
end
print("string-case IR: ok")
