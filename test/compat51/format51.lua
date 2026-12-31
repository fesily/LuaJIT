local compiled = arg[1] == "jit"
assert(compiled == not not (jit and jit.status()))

local function err_of(fn)
  local ok, err = pcall(fn)
  assert(not ok, "expected error")
  return tostring(err)
end

-- string.format: PUC 5.1 option/width/flag validation and missing-arg wording.
for _, spec in ipairs({"a", "A", "p", "F", "\1"}) do
  local err = err_of(function() string.format("%" .. spec, 1.5) end)
  assert(err:find("invalid option '%" .. spec .. "' to 'format'", 1, true), err)
end
assert(err_of(function() string.format("%\0d", 42) end)
  :find("invalid option '%' to 'format'", 1, true))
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
assert(string.format("%-----d", 1) == "1")
assert(string.format("%99.99d", 1) == string.rep("0", 98) .. "1")
-- Validate the option first. Keep DST's typed error for a missing value.
assert(err_of(function() string.format("%s %a", "a") end)
  :find("invalid option '%a' to 'format'", 1, true))
for _, spec in ipairs({"s", "q", "d", "i", "u", "x", "X", "o", "c",
                       "f", "e", "E", "g", "G"}) do
  local want = (spec == "s" or spec == "q") and "string" or "number"
  local prefix = "bad argument #2 to 'format' (" .. want .. " expected, got "
  local fmt = "%" .. spec
  local function missing() string.format(fmt) end
  -- Reset penalties and hot counters so each conversion reaches the recorder.
  if compiled then
    jit.flush()
    jit.opt.start("hotloop=4")
  end
  for i = 1, compiled and 16 or 1 do
    local msg = err_of(missing)
    assert(msg:find(prefix .. "no value)", 1, true), msg)
  end
  local explicit = err_of(function() string.format(fmt, nil) end)
  assert(explicit:find(prefix .. "nil)", 1, true), explicit)
end
assert(string.format("%+d|% d|%-5d|%05d|%#x", 7, 7, 7, 7, 255) ==
       "+7| 7|7    |00007|0xff")
assert(string.format("a%%b%s", "c") == "a%bc")

-- Warm the recorder before leaving a successful call for a missing argument.
local function render(...)
  local text = string.format("%s %d", ...)
  return text
end
for i = 1, 1000 do assert(render("x", i) == "x " .. i) end
-- Make each failing call site hot enough to reach the recorder itself.
for i = 1, 200 do
  local ok, msg = pcall(render, "x")
  assert(not ok and msg:find("bad argument #3 to 'format' (number expected, got no value)", 1, true), msg)
end
for i = 1, 200 do
  local ok, msg = pcall(string.format, "%s %a", "x", i)
  assert(not ok and msg:find("invalid option '%a' to 'format'", 1, true), msg)
end

-- buffer:putf keeps the extended conversions used by jit.dump.
if package.preload["string.buffer"] then
  local buf = require("string.buffer").new()
  local t = {}
  local ptr = assert(tostring(t):match("0x%x+"))
  assert(buf:putf("%p %+a %F", t, 1.5, 0.5):get() == ptr .. " +0x1.8p+0 0.500000")
end
print("format51: ok")
