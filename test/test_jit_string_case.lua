-- Run from src with this build's jit/vmdef.lua.
local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
local enabled = arg[2] ~= "off"
jit.off(true)
jit.opt.start("hotloop=5")
local input = {"Abc", "xYz"}
local function verify(op, name, mode)
  jit.flush()
  local concat, invariant = mode == "concat", mode == "invariant"
  local function loop(s)
    local sum = 0
    for i = 1, 2048 do
      if not invariant then s = input[i%2+1] end
      if concat then
        sum = sum + #("pre/"..op(s)..".lua")
      else
        sum = sum + #op(s) + #op(s)
      end
    end
    return sum
  end
  assert(loop(input[1]) == 2048*(concat and 11 or 6))
  local trace = assert(util.traceinfo(1))
  assert(trace.linktype == "loop", trace.linktype)
  local fast, put, buffers, results = 0, false, 0, 0
  local prefast
  for i = 1, trace.nins do
    local _, ot, _, id = util.traceir(1, i)
    local k = bit.rshift(ot, 8)*6
    local ins = vm.irnames:sub(k+1,k+6)
    if ins == "CALLA " and vm.ircall[id] == "lj_str_"..name.."_fast" then fast = fast+1 end
    if ins == "CALLL " and vm.ircall[id] == "lj_buf_putstr_"..name then put = true end
    if ins == "LOOP  " then prefast, fast, buffers, results = fast, 0, 0, 0 end
    if ins == "BUFHDR" then buffers = buffers+1 end
    if ins == "BUFSTR" then results = results+1 end
  end
  if concat or not enabled then
    assert(put and prefast == 0 and fast == 0, name.." created an intermediate string")
    if invariant then
      assert(results == 0, name.." recreated an invariant string")
    else
      assert(buffers == 1 and results == 1, "expected one fused buffer")
    end
  else
    assert(fast == (invariant and 0 or 1), name.." repeated "..mode.." conversion in loop")
    assert(prefast == 1 and not put, name.." expected one fast call before loop")
  end
end
for _,name in ipairs{"lower","upper"} do
  verify(string[name], name, "dynamic")
  verify(string[name], name, "invariant")
  verify(string[name], name, "concat")
end
print("string-case IR: ok")
