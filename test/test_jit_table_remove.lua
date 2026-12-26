-- Run with the matching generated jit/vmdef.lua from the build tree.
local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
local remove = table.remove
jit.off(true)
jit.opt.start("hotloop=5")
local function trace(n, pos, expected)
  local t = {}
  for i = 1, n do t[i] = i end
  jit.flush()
  local function run()
    local sum = 0
    for i = 1, 2048 do
      local x = remove(t, pos)
      t[n] = x
      sum = sum + x
    end
    return sum
  end
  local first = pos and math.floor(pos) or n
  assert(run() == 2048*(first+n)/2)
  local info = assert(util.traceinfo(1), "no trace")
  assert(info.linktype == "loop", "unexpected trace link: "..info.linktype)
  local calls, cleared = {}, false
  for i = 1, info.nins do
    local _, ot, _, b = util.traceir(1, i)
    local k = bit.rshift(ot, 8)*6
    local op = vm.irnames:sub(k+1,k+6)
    if op == "CALLS " then calls[vm.ircall[b]] = true end
    if op == "ASTORE" and b < 0 and util.tracek(1, b) == nil then
      cleared = true
    end
  end
  if expected then
    assert(calls[expected], "missing "..expected)
  else
    assert(not next(calls) and cleared, "expected inline removal")
  end
end
trace(8, nil)
trace(8, 8.9)
trace(8, 7.9)
local stub
for id, name in pairs(vm.ircall) do
  if name == "lj_vm_tab_remove_shift" then stub = util.ircalladdr(id) ~= 0 end
end
trace(8, 1.9, stub and "lj_vm_tab_remove_shift" or "lj_tab_remove_shift")
trace(128, 1, "lj_tab_remove_shift")
print("table.remove IR: ok")
