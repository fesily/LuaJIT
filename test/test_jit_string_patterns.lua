local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
jit.off(true)
jit.opt.start("hotloop=5")

local function verify(p, strings, expected)
  jit.flush()
  local function loop()
    local sum = 0
    for i = 1, 2048 do
      local a, b = strings[i%2+1]:find(p)
      sum = sum + (a or 0) + (b or 0)
    end
    return sum
  end
  assert(loop() == expected * 1024)
  local info = assert(util.traceinfo(1), "no trace")
  assert(info.linktype == "loop", "unexpected link: "..info.linktype)
  for i = 1, info.nins do
    local _, ot, _, id = util.traceir(1, i)
    local k = bit.rshift(ot, 8)*6
    if vm.irnames:sub(k+1,k+6) == "CALLN " and
       vm.ircall[id] == "lj_str_find_notchar_end" then return end
  end
  error("missing reverse scan in trace")
end
verify("[^/]*$", {"a/", "x/y"}, 5+6)
verify("[^/]+$", {"abc", "x/y"}, 4+6)
verify("[^/]+$", {"", "abc/"}, 0)
print("string.find IR: ok")
