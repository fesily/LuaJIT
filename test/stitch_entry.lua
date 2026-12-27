-- Only record the generated loop. Keep its trace across changes to dispatch.
jit.off(true, true)
local util = require("jit.util")
local n, token = 512, {}
local hooks
local function hook(event)
  if event == "call" and debug.getinfo(2, "f").func == target then
    hooks = hooks + 1
  end
end

local function test(args, initial)
  local loop = assert(loadstring([[
    local f = target
    local function expand(t) return t, nil end
    return function(n, t)
      local sum = 0
      for i = 1, n do sum = sum + f(i, ]]..args..[[) end
      return sum
    end
  ]]))()
  jit.flush()
  configure(initial)
  for i = 1, 8 do loop(n, token) end
  local root = assert(util.traceinfo(1))
  assert(root.linktype == "stitch" and root.link > 1 and util.traceinfo(root.link))
  local _, pc = util.tracemc(1)

  local function run(on, observe)
    configure(on)
    hooks = 0
    if observe then debug.sethook(hook, "c") end
    local sum = loop(n, token)
    if observe then debug.sethook() end
    local calls, wrapped = configure(false)
    assert(calls == n and wrapped == (on and n or 0))
    assert(hooks == (observe and n or 0))
    assert(sum == n*(n+1)/2 + 1000*wrapped)
    local _, current = util.tracemc(1)
    assert(pc == current and util.traceinfo(1).link == root.link)
  end
  run(not initial, false)
  run(initial, true)
  run(not initial, true)
  run(initial, false)
end

for _, args in ipairs({"t, nil", "expand(t)"}) do
  test(args, false)
  test(args, true)
end
