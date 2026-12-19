-- Run with PUC Lua 5.1 or a LUA_COMPAT_STRFMT build.
local fmt = string.format
local calls = 0
local obj = setmetatable({}, {__tostring = function()
  calls = calls + 1
  return "obj"
end})
for _, spec in ipairs({"%s", "%q", "%4.2s"}) do
  assert(not pcall(fmt, spec, nil))
  for _, v in ipairs({false, {}, obj, print, coroutine.create(function() end)}) do
    assert(not pcall(fmt, spec, v))
  end
end
assert(calls == 0)
assert(fmt("%s:%q", 12, 23) == '12:"23"')
assert(fmt("%s|%5s|%-5.3s", "a\0b", "a\0b", "a\0b") == "a|    a|a    ")
local s = "a\0"..string.rep("x", 97)
assert(fmt("%s", s) == "a")
s = s.."x"
assert(fmt("%s", s) == s and fmt("%.99s", s) == "a")

local escapes = {['"'] = '\\"', ['\\'] = '\\\\', ['\n'] = '\\\n',
                 ['\r'] = '\\r', ['\0'] = '\\000'}
for i = 0, 255 do
  local c = string.char(i)
  assert(fmt("%q", c.."7") == '"'..(escapes[c] or c)..'7"', i)
end

-- Exercise both dynamic strings and constant folding on a hot loop.
local inputs = {"a\0b", "\t\r", "ok"}
local expected = {'a:"a\\000b"', '\t\r:"\t\\r"', 'ok:"ok"'}
for i = 1, 2000 do
  local k = i % 3 + 1
  assert(fmt("%s:%q", inputs[k], inputs[k]) == expected[k])
  assert(fmt("%s", inputs[k]) == (k == 1 and "a" or inputs[k]))
  assert(fmt("%q:%s", "\0", "x\0y") == '"\\000":x')
end

-- string.buffer is a LuaJIT extension and keeps its own conversion rules.
local ok, buffer = pcall(require, "string.buffer")
if ok then
  local src = buffer.new():put("a\0b")
  assert(fmt("%s", src) == "a\0b" and fmt("%q", src) == '"a\\0b"')
  local b = buffer.new()
  b:putf("%s:%s:%q", obj, "a\0b", "\t")
  assert(calls == 1 and tostring(b) == 'obj:a\0b:"\\9"')
  assert(not pcall(b.putf, b, "%s", b))
  for i = 1, 1000 do
    b:reset():putf("%s:%q", inputs[1], inputs[2])
    assert(tostring(b) == 'a\0b:"\\9\\13"')
  end
end
print("string_format: ok")
