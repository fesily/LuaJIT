-- Lua 5.1 standard-library and debug parity checks for the compat build.
local compiled = arg[1] == "jit"
if compiled then assert(jit.status()) end

local function err_of(fn)
  local ok, err = pcall(fn)
  assert(not ok, "expected error")
  return tostring(err)
end

-- Library surface: no LuaJIT extensions in the 5.1-compatible surface.
assert(table.move == nil)
assert(coroutine.isyieldable == nil)
assert(package.searchpath == nil)
assert(package.cpath == "")
assert(debug.getregistry()._PRELOAD == nil)

-- math.log: Lua 5.1 has no base argument and ignores extra arguments.
assert(math.log(8, 2) == math.log(8))
assert(math.log(8, 10) == math.log(8))
assert(math.log(8, "not a number") == math.log(8))
assert(math.log(8, 2, 3) == math.log(8))
assert(err_of(function() math.log("x") end)
  :find("bad argument #1 to 'log' (number expected, got string)", 1, true))

-- math.random: DST's Lua 5.1 PCG32 stream and PUC range checks.
math.randomseed(12345)
local raw = {}
for i = 1, 6 do raw[i] = string.format("%.12g", math.random()) end
assert(table.concat(raw, ",") ==
  "0.524180723942,0.088564525379,0.72995266312,"
  .. "0.824061272858,0.719939164286,0.594584144325")
local range = {}
for i = 1, 4 do range[i] = tostring(math.random(1, 1000)) end
assert(table.concat(range, ",") == "531,19,681,819")
-- Reseeding restarts the same stream shared across coroutines.
math.randomseed(12345)
local draw = coroutine.wrap(function()
  for i = 1, 2 do coroutine.yield(math.random(1, 1000)) end
end)
assert(draw() == 525 and math.random(1, 1000) == 89)
assert(draw() == 730 and math.random(1, 1000) == 825)
math.randomseed(12345)
assert(math.random(1.5) == 1)
local r12 = math.random(1.5, 2.5)
assert(r12 == 1 or r12 == 2)
assert(math.random(1.2, 1.8) == 1)
local r = math.random(-2, 2)
assert(r >= -2 and r <= 2 and r == math.floor(r))
local r2 = math.random(2.9)
assert(r2 == 1 or r2 == 2)
assert(err_of(function() math.random(0) end)
  :find("bad argument #1 to 'random' (interval is empty)", 1, true))
assert(err_of(function() math.random(5, 1) end)
  :find("bad argument #2 to 'random' (interval is empty)", 1, true))
assert(err_of(function() math.random(1, 2, 3) end)
  :find("wrong number of arguments", 1, true))
assert(debug.getinfo(math.random, "u").nups == 0)
assert(debug.getinfo(math.randomseed, "u").nups == 0)

-- Widen the interval before subtracting, including the whole int32 range.
math.randomseed(12345)
assert(math.random(0, 2147483647) == 1125669533)
for i = 1, 200 do
  local x = math.random(-2147483648, 2147483647)
  assert(x >= -2147483648 and x <= 2147483647)
end
local function first(seed)
  math.randomseed(seed)
  return math.random()
end
assert(first(2147483648) ~= first(2147483649))
assert(first(4294967295) == first(-1))
assert(first(4294967297.9) == first(1))
assert(not pcall(math.randomseed, math.huge))
assert(not pcall(math.randomseed, 0/0))

-- string.format: PUC 5.1 option/width/flag validation and missing-arg wording.
if arg[2] ~= "0" then
  assert(not pcall(string.format, "%F", 42))
  assert(not pcall(string.format, "%\0d", 42))
  for _, spec in ipairs({"a", "A", "p"}) do
    local err = err_of(function() string.format("%" .. spec, 1.5) end)
    assert(err:find("invalid option '%" .. spec .. "' to 'format'", 1, true), err)
  end
  assert(err_of(function() string.format("%-", 1.5) end)
    :find("invalid option '%' to 'format'", 1, true))
  assert(err_of(function() string.format("%0", 1.5) end)
    :find("invalid option '%' to 'format'", 1, true))
  assert(err_of(function() string.format("%1", 1.5) end)
    :find("invalid option '%' to 'format'", 1, true))
  assert(err_of(function() string.format("%1000d", 1) end)
    :find("invalid format (width or precision too long)", 1, true))
  assert(err_of(function() string.format("%1.234f", 1) end)
    :find("invalid format (width or precision too long)", 1, true))
  assert(err_of(function() string.format("%------d", 1) end)
    :find("invalid format (repeated flags)", 1, true))
  assert(err_of(function() string.format("%s %a", "a") end)
    :find("invalid option '%a' to 'format'", 1, true))
  assert(err_of(function() string.format("%s") end)
    :find("bad argument #2 to 'format' (string expected, got no value)", 1, true))
  assert(err_of(function() string.format("%d") end)
    :find("bad argument #2 to 'format' (number expected, got no value)", 1, true))
  assert(err_of(function() string.format("%q") end)
    :find("bad argument #2 to 'format' (string expected, got no value)", 1, true))
  assert(string.format("%+d|% d|%-5d|%05d|%#x", 7, 7, 7, 7, 255) ==
         "+7| 7|7    |00007|0xff")
  assert(string.format("a%%b%s", "c") == "a%bc")
end

-- debug.getinfo: no Lua 5.2 fields and no 't' option.
local function sample(a, b, ...) return a end
local info = debug.getinfo(sample, "nSluf")
assert(info.nparams == nil and info.isvararg == nil)
assert(err_of(function() debug.getinfo(sample, "t") end)
  :find("bad argument #2 to 'getinfo' (invalid option)", 1, true))

assert(debug.getinfo(999, "t") == nil)
assert(err_of(function() debug.getinfo({}, "t") end):find("#1", 1, true))
local function inspect_varargs(...)
  assert(debug.getlocal(1, -1) == nil)
end
inspect_varargs(123)

-- debug.getlocal: Lua 5.1 argument order, no function overload.
assert(err_of(function() debug.getlocal({}) end)
  :find("bad argument #1 to 'getlocal' (number expected, got table)", 1, true))
assert(err_of(function() debug.getlocal(sample, 1) end)
  :find("bad argument #1 to 'getlocal' (number expected, got function)", 1, true))
assert(err_of(function() debug.getlocal(1, {}) end)
  :find("bad argument #2 to 'getlocal' (number expected, got table)", 1, true))

-- string.len is a C function and reports the caller location/name.
assert(string.len(123) == 3)
assert(debug.getinfo(string.len, "S").what == "C")
assert(err_of(function() string.len({}) end)
  :find("bad argument #1 to 'len' (string expected, got table)", 1, true))
assert(err_of(function() string.len() end)
  :find("bad argument #1 to 'len' (string expected, got no value)", 1, true))

-- A library tail call keeps its Lua caller, including after a trace exit.
if arg[4] ~= "0" then
  local function len(x) return string.len(x) end
  local function expanded(...) return string.len(...) end
  local function log(x) return math.log(x) end
  local function random(x) return math.random(x) end
  local function fmt() return string.format("%s") end
  local function info() return debug.getinfo(1, "t") end
  local function check(fn, input, expected)
    local ok, msg = pcall(fn, input)
    local line = debug.getinfo(fn, "S").linedefined
    assert(not ok and msg:find(":" .. line .. ": " .. expected, 1, true), msg)
  end
  for i = 1, 1000 do assert(len("abc") == 3 and log(1) == 0) end
  for _, fn in ipairs({len, expanded}) do
    check(fn, {}, "bad argument #1 to 'len' (string expected, got table)")
  end
  check(log, false, "bad argument #1 to 'log' (number expected, got boolean)")
  check(random, 0, "bad argument #1 to 'random' (interval is empty)")
  check(info, nil, "bad argument #2 to 'getinfo' (invalid option)")
  if arg[2] ~= "0" then
    check(fmt, nil, "bad argument #2 to 'format' (string expected, got no value)")
  end
end

-- NaN sign parity (strtod +NaN vs -NaN; LuaJIT canonical arithmetic NaN).
assert(tostring(tonumber("nan")) == "nan")
assert(tostring(tonumber("-nan")) == "-nan")
local negnan = tonumber("-nan")
assert(string.format("%g|%G|%+g|% g", negnan, negnan, negnan, negnan) ==
       "-nan|-NAN|-nan|-nan")
local posnan = tonumber("nan")
assert(string.format("%g|%G", posnan, posnan) == "nan|NAN")

-- PUC 5.1 constant-table -0 dedup: first zero constant in a function wins.
local function negzero_first()
  local a, b = -0, 0
  return tostring(a), tostring(b)
end
local a, b = negzero_first()
assert(a == "-0" and b == "-0", tostring(a) .. "," .. tostring(b))
local function poszero_first()
  local a, b = 0, -0
  return tostring(a), tostring(b)
end
a, b = poszero_first()
assert(a == "0" and b == "0", tostring(a) .. "," .. tostring(b))

local function scalar() return -0 end
local function zeros()
  local t = {-0, 0, x=0, y=-0}
  return t[1], t[2], t.x, t.y
end
local function keyed()
  local t = {[-0]=true, x=0, y=-0}
  return t.x, t.y
end
for _, fn in ipairs{scalar, zeros, keyed} do
  for _, mode in ipairs{"", "s", "d", "sd"} do
    local copy = assert(loadstring(string.dump(fn, mode)))
    for _, val in ipairs{copy()} do assert(1/val == -math.huge) end
  end
end

if compiled and arg[3] == "1" then
  local util = require("jit.util")
  local len, random = string.len, math.random
  local text = {"1", "abc", "abcde", "1234567"}
  local function lengths()
    local sum = 0
    for i = 1, 10000 do sum = sum + len(text[i%4+1]) end
    return sum
  end
  local function draws()
    local sum = 0
    for i = 1, 10000 do sum = sum + random() end
    return sum
  end
  local function bounded()
    local sum = 0
    for i = 1, 10000 do sum = sum + random(-i, i) end
    return sum
  end
  jit.opt.start("hotloop=5")
  for _, fn in ipairs{lengths, draws, bounded} do
    jit.off(fn)
    math.randomseed(12345)
    local expected = fn()
    jit.on(fn)
    jit.flush()
    math.randomseed(12345)
    assert(fn() == expected)
    assert(util.traceinfo(1).linktype == "loop")
  end
end
print("puc51_surface: ok")
