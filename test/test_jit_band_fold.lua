-- From src/ with the matching generated jit/vmdef.lua:
-- ./luajit ../test/test_jit_band_fold.lua on   (XCFLAGS=-DLJ_OPT_BAND_FOLD=1)
-- ./luajit ../test/test_jit_band_fold.lua off  (default build)
local util = require("jit.util")
local names = require("jit.vmdef").irnames
local band = bit.band
assert(arg[1] == "on" or arg[1] == "off", "specify expected mode: on or off")
local enabled = arg[1] == "on"
jit.off(true)
jit.opt.start("hotloop=5")

-- Inspect only comparisons of BAND results, ignoring loop and type guards.
local function check(loop, required, redundant)
  jit.flush()
  assert(loop() == 1000)
  local trace = assert(util.traceinfo(1), "loop did not compile")
  local masks, seen = {}, {}
  for i = 1, trace.nins do
    local _, ot, a, b = util.traceir(1, i)
    local idx = bit.rshift(ot, 8) * 6
    local op = names:sub(idx+1, idx+6)
    if op == "BAND  " then
      masks[i] = util.tracek(1, b)
    elseif (op == "EQ    " or op == "NE    ") and masks[a] then
      local cmp = op == "EQ    " and " == " or " ~= "
      seen[masks[a]..cmp..util.tracek(1, b)] = true
    end
  end
  for _, m in ipairs(required) do
    assert(seen[m], "missing required guard for mask "..m)
  end
  for _, m in ipairs(redundant) do
    assert((not seen[m]) == enabled, "unexpected guard for mask "..m)
  end
end

check(function()
  local n = 0
  for i = 7, 8000, 8 do
    if band(i, 3) == 3 and band(i, 1) ~= 0 and band(i, 2) == 2
       and band(i, 4) ~= 0 then n = n+1 end
  end
  return n
end, {"3 == 3", "4 ~= 0"}, {"1 ~= 0", "2 == 2"})

check(function()
  local n = 0
  for i = 3, 4000, 4 do
    if band(i, 1) ~= 0 and band(i, 3) ~= 0
       and band(i+1, 3) == 0 and band(i, 2) ~= 0 then n = n+1 end
  end
  return n
end, {"1 ~= 0", "2 ~= 0", "3 == 0"}, {"3 ~= 0"})
print("band-fold IR: ok ("..arg[1]..")")
