-- Check both the initial and post-overflow PUC 5.1 CallInfo limits.
if arg[1] == "jit" then
  assert(jit.status())
  -- Match a host that disables compilation for this chunk and its children.
  jit.off(true, true)
  jit.opt.start("hotloop=5")
end

local function recurse(n)
  if n == 0 then return 0 end
  return recurse(n-1) + 1
end

local function mixed(n, depth)
  if n == 0 then return recurse(depth) end
  local s = string.gsub("x", ".", function() return mixed(n-1, depth) end)
  return s
end

local function overflow(ok, message)
  assert(not ok and tostring(message):find("stack overflow", 1, true), message)
end

-- Each gsub callback adds a C frame and a Lua frame. The chunk, CLI entry,
-- pcall and leaf already occupy four records. Avoid extra wrappers here.
assert(pcall(recurse, 16379))
assert(pcall(mixed, 20, 16339))
overflow(pcall(mixed, 20, 16340))
assert(pcall(recurse, 17000))
assert(pcall(recurse, 19995))
overflow(pcall(recurse, 19996))
for i = 1, 3 do
  overflow(pcall(recurse, 20500))
  assert(recurse(2) == 2)
end

local function vararg(n, ...)
  if n == 0 then return 0 end
  return vararg(n-1, ...) + 1
end
assert(pcall(vararg, 19995, true))
overflow(pcall(vararg, 19996, true))

-- PUC allocates a temporary CallInfo even when it replaces a Lua frame.
-- Check the exact failing instruction for both Lua and C tail calls.
local function leaf() return 0 end
local function tail_lua(n)
  if n == 0 then return leaf() end
  return tail_lua(n-1) + 1
end
local function tail_c(n)
  if n == 0 then return math.abs(0) end
  return tail_c(n-1) + 1
end
for _, fn in ipairs({tail_lua, tail_c}) do
  assert(pcall(fn, 19994))
  local ok, msg = pcall(fn, 19995)
  local line = debug.getinfo(fn, "S").linedefined + 1
  assert(not ok and msg:find(":" .. line .. ": stack overflow", 1, true), msg)
end

-- Each nested protected call re-enters the VM. In the CLI two entries
-- precede the outer pcall. Error handling still has room at the limit.
local function nested(n)
  if n == 0 then return 0 end
  local ok, result = pcall(nested, n-1)
  if not ok or type(result) ~= "number" then return result end
  return result + 1
end
local remaining
local function caught(e) return "caught " .. e end
local function xnested()
  if remaining == 0 then return 0 end
  remaining = remaining - 1
  local ok, result = xpcall(xnested, caught)
  if not ok or type(result) ~= "number" then return result end
  return result + 1
end
for _, n in ipairs({196, 197, 220, 196}) do
  local ok, result = pcall(nested, n)
  assert(ok and result == (n == 196 and n or "C stack overflow"), result)
  remaining = n
  ok, result = pcall(xnested)
  assert(ok and result == (n == 196 and n or "caught C stack overflow"), result)
end

-- Metamethods also re-enter through luaD_call, from a Lua source line.
local function index(t, n)
  if n == 0 then return 0 end
  return t[n-1] + 1
end
local object = setmetatable({}, {__index = index})
local function lookup(n) return object[n] end
assert(pcall(lookup, 195))
local ok, msg = pcall(lookup, 196)
local line = debug.getinfo(index, "S").linedefined + 2
assert(not ok and msg:find(":" .. line .. ": C stack overflow", 1, true), msg)

-- A resumed thread inherits the resumer's C depth, even after a yield.
-- The second resume comes through an extra pcall, the third does not.
local co = coroutine.create(function()
  for i = 1, 3 do coroutine.yield(nested(196)) end
end)
local function resume() return coroutine.resume(co) end
local ok1, result = resume()
assert(ok1 and result == 196)
local outer, inner, value = pcall(resume)
assert(outer and inner and value == "C stack overflow", value)
ok1, result = resume()
assert(ok1 and result == 196)

-- Completed calls, failed calls and callback unwinds must give back their
-- entries. At the CLI boundary a single leaked entry changes this result.
local function worker()
  while true do coroutine.yield(nested(196)) end
end
local poll = coroutine.wrap(worker)
local function throw() error("abort", 0) end
local function callback() return poll() end
local function fail() return string.gsub("x", "x", throw) end
local function noop() end
for i = 1, 10 do
  assert(pcall(noop))
  assert(not pcall(false))
  assert(not pcall(fail))
end
assert(poll() == 196)
assert(string.gsub("x", "x", callback) == "C stack overflow")
assert(poll() == 196)
-- A fast function redispatches its existing protected frame to __tostring.
local printable = setmetatable({}, {__tostring = callback})
local success, text = pcall(tostring, printable)
assert(success and text == "C stack overflow", text)
assert(poll() == 196)

-- LuaJIT permits a yield across pcall. Keep that suspended entry while
-- replacing the resumer's contribution on each switch.
local suspended = coroutine.wrap(function()
  local function body()
    for i = 1, 3 do coroutine.yield(nested(195)) end
  end
  assert(pcall(body))
  return nested(196)
end)
assert(suspended() == 195)
success, text = pcall(suspended)
assert(success and text == "C stack overflow", text)
assert(suspended() == 195)
assert(suspended() == 196)

-- Unlike luaD_call, lua_resume tests before adding its own entry.
local function chain(n)
  if n == 0 then return 0 end
  local ok, result = coroutine.resume(coroutine.create(chain), n-1)
  if not ok or type(result) ~= "number" then return result end
  return result + 1
end
assert(chain(198) == 198)
assert(chain(199) == "C stack overflow")

-- The unentered protected callee must never supply a PC to the debugger.
local function handler(err)
  assert(debug.getinfo(1, "f").func == handler)
  return "caught " .. err
end
local function protected()
  local ok, msg = pcall(protected)
  return msg
end
local function xprotected()
  local ok, msg = xpcall(xprotected, handler)
  return msg
end
for i = 1, 2 do
  assert(protected():find("stack overflow", 1, true))
  local msg = xprotected()
  assert(msg:find("caught ", 1, true) and msg:find("stack overflow", 1, true), msg)
  assert(pcall(recurse, 20))
end

-- A traceback and a failing error handler must both unwind cleanly.
ok, msg = xpcall(function() return recurse(20500) end, debug.traceback)
overflow(ok, msg)
assert(msg:find("stack traceback", 1, true) and msg:find("...", 1, true))
-- The temporary CallInfo capacity must survive a live-stack recount.
local function recover(err)
  for i = 1, 205 do
    local success, n = pcall(recurse, 1)
    assert(success and n == 1)
  end
  return "caught " .. err
end
ok, msg = xpcall(function() return recurse(20500) end, recover)
local recurse_line = debug.getinfo(recurse, "S").linedefined + 2
assert(not ok and msg:find("caught ", 1, true) and
  msg:find(":" .. recurse_line .. ": stack overflow", 1, true), msg)
overflow(pcall(recurse, 19996))
ok, msg = xpcall(function() return recurse(20500) end, function() error("handler") end)
assert(not ok and msg:find("error in error handling", 1, true), msg)
assert(recurse(2) == 2)

-- Wide vararg frames use the escape encoding for the next-frame distance.
local function wide(n, ...)
  assert(debug.getinfo(1, "fl").func == wide)
  local name, value = debug.getlocal(1, 1)
  assert(name == "n" and value == 42)
  return n + select("#", ...)
end
assert(wide(42, unpack({}, 1, 1024)) == 1066)

-- Keep enough locals live to put the leaf well beyond 65535 stack slots.
local function deep(n)
  local a,b,c,d,e,f,g,h = 1,2,3,4,5,6,7,8
  if n == 0 then
    for i = 1, 3 do
      local info = debug.getinfo(i, "fl")
      assert(info.func == deep and info.currentline > 0)
      local name, value = debug.getlocal(i, 1)
      assert(name == "n" and value == i-1)
    end
    return 0
  end
  return deep(n-1) + a+b+c+d+e+f+g+h
end
assert(deep(7000) == 7000*36)

if arg[1] == "jit" then
  -- A separately loaded function can still record a loop above 150 stack
  -- slots. Keeping the caller interpreted must not inhibit this trace.
  local hot = assert(loadstring([[
    local function inc(i) return i+1 end
    local obj = setmetatable({}, {__index = function(_, i) return i+1 end})
    return function()
      local sum = 0
      for i = 1, 1000 do
        local ok, v = pcall(inc, i)
        sum = sum + v + obj[i]
      end
      return sum
    end
  ]], "@frame_limit_hot.lua"))()
  local function outer(n)
    if n == 0 then return hot() end
    return outer(n-1) + 1
  end
  local recorded = false
  local function observe(event, _, fn)
    if event == "stop" and fn == hot then recorded = true end
  end
  local attached, why = pcall(jit.attach, observe, "trace")
  assert(outer(100) == 1003100)
  if attached then
    jit.attach(observe)
    assert(recorded, "ordinary loop failed to compile under interpreted callers")
  else
    assert(why:find("vmevent API disabled", 1, true), why)
  end

  -- Exit a separate module's trace with a live pcall or __index above
  -- the trace base. The blacklisted poll must inherit that entry exactly once.
  local protected_exit, meta_exit = assert(loadstring([[
    local poll = ...
    local function step(i)
      if i % 10 == 0 then return poll() end
      return i+1
    end
    local obj = setmetatable({}, {__index = function(_, i) return step(i) end})
    return function()
      local ok, v
      for i = 1, 300 do ok, v = pcall(step, i) end
      assert(ok)
      return v
    end, function()
      local v
      for i = 1, 300 do v = obj[i] end
      return v
    end
  ]], "@frame_limit_resume.lua"))(poll)
  for i = 1, 6 do
    assert(protected_exit() == "C stack overflow")
    assert(poll() == 196)
    assert(meta_exit() == "C stack overflow")
    assert(poll() == 196)
  end

  -- A deep trace can exit above the first frame limit. The next interpreted
  -- call must see the materialized frames, even after a previous overflow.
  local from_trace = assert(loadstring([[
    local leaf = ...
    local function dive(n)
      if n == 0 then return leaf() + 1 end
      return dive(n-1) + 1
    end
    return dive
  ]], "@frame_limit_exit.lua"))(leaf)
  assert(pcall(from_trace, 19994))
  overflow(pcall(from_trace, 19995))
  assert(recurse(2) == 2)
end
print("frame_limit: ok")
