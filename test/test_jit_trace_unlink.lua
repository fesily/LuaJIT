-- A live caller must retain its target, but not other flushed roots.
jit.off(true, true)
local info = require("jit.util").traceinfo
jit.opt.start("hotloop=128", "hotexit=1000")

local function collect()
  collectgarbage()
  collectgarbage()
end

local function check(mode)
  jit.flush()
  -- Record three loop roots for the same prototype, in order 3 -> 2 -> 1.
  local f = assert(loadstring([[
    return function(k, n)
      local s = 0
      if k == 1 then
        for i = 1, n do s = s + i end
      elseif k == 2 then
        for i = 1, n do s = s + i end
      else
        for i = 1, n do s = s + i end
      end
      return s
    end
  ]]))()
  local caller = assert(loadstring([[
    return function(f, k)
      local s = 0
      for i = 1, 300 do s = s + f(k, 300) end
      return s
    end
  ]]))()
  for i = 1, 3 do
    assert(f(i, 300) == 45150)
    assert(info(i).link == i)
  end
  local target = mode == "middle" and 2 or 3
  assert(caller(f, target) == 300 * 45150)
  assert(info(4).link == target)

  if mode == "middle" then
    jit.flush(target)
    collect()
    assert(info(1) and info(2) and info(3))
  end
  if mode == "off" then jit.off(f) else jit.flush(f) end
  collect()
  assert(info(4).link == target)
  for i = 1, 3 do
    assert((info(i) ~= nil) == (i == target), mode.." root "..i)
  end
  assert(caller(f, target) == 300 * 45150)
  jit.flush(caller)
  collect()
  assert(not info(target) and not info(4))
end

check("flush")
check("off")
check("middle")
