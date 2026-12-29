-- Run standalone for native round trips, or via arg_bytecode.cmake with a
-- second VM. Both executables must have matching dump versions and FR2.
local mode, prefix = arg[1] or "self", arg[2]
local function implicit(x, y, ...) return arg end
local function explicit(x, y, ...)
  local t = {...}
  t.n = select("#", ...)
  return t
end
local function nested()
  return function(...) return function() return arg end end
end
local function save(name, bytes)
  local f = assert(io.open(prefix..name, "wb"))
  assert(f:write(bytes))
  assert(f:close())
end
local function check(fn, native)
  setfenv(fn, {select = select})
  assert(fn().n == 0)
  local t = fn(1, 2, 42, nil, 7, nil)
  assert(t.n == 4 and t[1] == 42 and t[3] == 7)
  setfenv(fn, {select = function() return 99 end})
  assert(fn(1, 2, nil).n == (native and 1 or 99))
  if native then
    setfenv(fn, {})
    local total = 0
    for i = 1, 1000 do
      total = total + fn(1, 2, i, nil).n + fn(i).n
    end
    assert(total == 2000)
  end
end
for _, strip in ipairs{false, true} do
  local suffix = strip and ".stripped" or ".debug"
  if mode == "peer" then
    -- An unmodified VM must see an executable select call, even after
    -- the new VM has loaded and dumped the same prototype twice.
    local f = assert(loadfile(prefix.."new"..suffix))
    check(f, false)
    save("back"..suffix, string.dump(f, strip))
    save("old"..suffix, string.dump(explicit, strip))
  elseif mode == "verify" then
    check(assert(loadfile(prefix.."back"..suffix)), true)
    check(assert(loadfile(prefix.."old"..suffix)), false)
  else
    check(implicit, true)
    local bytes = string.dump(implicit, strip)
    check(implicit, true) -- Dumping must not undo the live patch.
    for i = 1, 2 do
      local f = assert(loadstring(bytes))
      check(f, true)
      local again = string.dump(f, strip)
      assert(again == bytes)
      check(f, true)
      bytes = again
    end
    -- Same shape and marker, different global. Never bypass user code.
    local other, n = bytes:gsub("select", "custom")
    assert(n >= 1)
    local f = assert(loadstring(other))
    setfenv(f, {custom = function() return 71 end})
    assert(f().n == 71)
    check(assert(loadstring(string.dump(explicit, strip))), false)
    local inner = assert(loadstring(string.dump(nested, strip)))()
    setfenv(inner, {})
    assert(inner(1, nil, nil)().n == 3)
    if mode == "write" then save("new"..suffix, bytes) end
  end
end
