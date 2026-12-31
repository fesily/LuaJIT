-- Check both the initial and post-overflow PUC 5.1 CallInfo limits.
if arg[1] == "jit" then
  assert(jit.status())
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
local ok, msg = xpcall(function() return recurse(20500) end, debug.traceback)
overflow(ok, msg)
assert(msg:find("stack traceback", 1, true) and msg:find("...", 1, true))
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
print("frame_limit: ok")
