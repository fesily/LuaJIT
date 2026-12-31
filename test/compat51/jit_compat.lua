-- Run with lua5.1 jit_compat.lua puc to check the same cutoffs on PUC.
local native = arg[1] == "puc"
if native then
  assert(not jit and _VERSION == "Lua 5.1")
elseif arg[1] == "jit" then
  assert(jit.status())
  jit.off(true, true)
else
  assert(not jit.status())
end

local original, original_pairs, original_ipairs = tostring, pairs, ipairs
local function identity(f, s, k) return f, s, k end
local compat = native and {iterator = identity, tostring = original} or jit.compat
if not native then
  assert(require("jit.compat") == compat)
  assert(debug.getinfo(compat.iterator, "S").what == "C")
  assert(debug.getinfo(compat.tostring, "S").what == "C")
  assert(compat.tostring ~= original)
end

-- Install the replacements only in the two test functions' environments.
local function iter(n)
  if n == 0 then return 0 end
  for v in iterator(iter, n-1) do return v+1 end
end
local function stringify(t)
  if t.n == 0 then return tostring("done") end
  t.n = t.n - 1
  return tostring(t)
end
local obj = setmetatable({}, {__tostring = stringify})
local function bind(env)
  setfenv(iter, env)
  setfenv(stringify, env)
end
local function check(n, ok, result, expected)
  if expected then
    assert(ok and result == expected, result)
  else
    assert(not ok and type(result) == "string" and
           result:find("C stack overflow", 1, true), "expected C stack overflow at "..n)
  end
end

-- The CLI and pcall account for three entries. The last iterator call
-- returns at zero, while tostring invokes __tostring even for zero.
bind({iterator = compat.iterator, tostring = compat.tostring})
local line = debug.getinfo(iter, "S").linedefined + 2
for _, n in ipairs({195, 196, 197, 210, 1000, 196, 195}) do
  local ok, v = pcall(iter, n)
  check(n, ok, v, n <= 196 and n)
  if not ok then assert(v:find(":"..line..": C stack overflow", 1, true), v) end
  obj.n = n
  ok, v = pcall(compat.tostring, obj)
  check(n, ok, v, n <= 195 and "done")
  if not ok then assert(v == "C stack overflow", v) end
end
if native then return end

-- Preserve the entire triple and all results (including holes and false).
local state = {}
local function step(s, k)
  assert(s == state)
  if k == false then return 1, nil, false, "four", nil end
  assert(k == 1)
end
local wrapped, s, k = compat.iterator(step, state, false)
assert(debug.getinfo(wrapped, "S").what == "C")
assert(s == state and k == false and compat.iterator(wrapped) == wrapped)
assert(select("#", wrapped(s, k)) == 5 and select("#", wrapped(s, 1)) == 0)
local count = 0
for a, b, c, d, e in wrapped, s, k do
  assert(a == 1 and b == nil and c == false and d == "four" and e == nil)
  count = count + 1
end
assert(count == 1)
local callable = setmetatable({}, {__call = function(_, s, k) return step(s, k) end})
assert(compat.iterator(callable)(state, false) == 1)
local sum = 0
for i, v in compat.iterator(ipairs({4, 5})) do sum = sum + i*v end
assert(sum == 14)

-- No global lookup, extra C boundary or string coercion of a meta result.
local convert = compat.tostring
assert(not pcall(convert) and not pcall(compat.iterator))
assert(convert(nil) == "nil" and convert(false) == "false")
for _, v in ipairs({true, 3.25, "a\0b", {}, iter, coroutine.create(iter)}) do
  assert(convert(v, "ignored") == original(v))
end
local mt = {__metatable = false, __tostring = function() return state, 2 end}
local proxy = setmetatable({}, mt)
assert(convert(proxy) == state and select("#", convert(proxy)) == 1)
mt.__tostring = function() end
assert(select("#", convert(proxy)) == 1 and convert(proxy) == nil)

local function fail() error(state, 0) end
mt.__tostring = fail
local ok, err = pcall(convert, proxy)
assert(not ok and err == state)
local bad = compat.iterator(fail)
ok, err = pcall(bad, nil, nil)
assert(not ok and err == state)
assert(iter(197) == 197)
obj.n = 196
assert(convert(obj) == "done")

-- The same state still has the original unrestricted LuaJIT call paths.
assert(tostring == original and pairs == original_pairs and ipairs == original_ipairs)
bind({iterator = identity, tostring = original})
obj.n = 210
assert(iter(210) == 210 and tostring(obj) == "done")
print("jit.compat: ok")
