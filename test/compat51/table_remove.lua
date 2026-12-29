-- Runs on both LuaJIT and PUC Lua 5.1.
local remove = table.remove
local function check(a, b, c)
  assert(a == 2 and b == 3 and c == nil)
end

for i = 1, 2000 do
  local t = {1, 2, 3}
  assert(remove(t, 1.9) == 1)
  check(t[1], t[2], t[3])
  assert(#t == 2)
  t = {1, 2, 3}
  assert(remove(t, "2.5") == 2 and t[2] == 3 and t[3] == nil)
  t = {1, 2, 3}
  assert(remove(t, 3.1) == 3 and #t == 2)
  assert(remove(t, nil) == 2 and remove(t) == 1)
  assert(select("#", remove(t)) == 0)
  assert(select("#", remove({1,2}, 0.99)) == 0)
  assert(select("#", remove({1,2}, 3)) == 0)
end
assert(not pcall(remove, false))
assert(not pcall(remove, {}, false))

-- Same call site, changing length, position, arity and element type.
local values = {false, true, "v", {}, function() end, 0, 1.5}
local positions = {1.9, 2.5, -1, "3.1", 0.5, 4.9, 8, 9, 12.5, 32, 1, 63.5}
local function check_result(count, expected, ...)
  assert(select("#", ...) == count and (...) == expected)
end
for r = 1, 3000 do
  local n = r <= 200 and 4 or r%64+1
  local p = positions[r%#positions+1]
  local j = math.floor(tonumber(p))
  local valid = j >= 1 and j <= n
  local t, old = {}, {}
  for i = 1, n do
    t[i] = values[(i+r)%#values+1]
    old[i] = t[i]
  end
  check_result(valid and 1 or 0, old[j], remove(t, p))
  assert(#t == (valid and n-1 or n))
  for i = 1, n do
    assert(t[i] == old[(valid and i >= j) and i+1 or i])
  end
end

-- The two references may alias. A shift reads the first store, invalidates
-- old loads and length, and makes the repeated store necessary.
local function mutate(t, alias, v)
  local n = #t
  local a = t[1]
  t[2] = v
  remove(alias, 1)
  assert(t[1] == v and #t == n-1 and t[2] ~= v)
  t[2] = v
  assert(alias[2] == v)
  alias[n] = a
end
for _, n in ipairs{4, 32} do
  local t = {}
  for i = 1, n do t[i] = i end
  for i = 1, 3000 do mutate(t, t, -i) end
end

-- Raw access to a hole must return one nil and never call metamethods.
local mt = {__index = error, __newindex = error}
for i = 1, 500 do
  local t = setmetatable({1,2,3,4}, mt)
  t[2] = nil
  check_result(1, nil, remove(t, 2))
  assert(t[2] == 3 and t[3] == 4 and rawget(t, 4) == nil)
end
print("table.remove semantics: ok")
if jit then
  local new = require("table.new")
  for r = 1, 100 do
    local t = new(0, 128)
    for i = 1, 100 do t[i] = {i} end
    for n = 100, 1, -1 do
      local pos = math.floor((n+1)/2)
      local v, nextv = t[pos], t[pos+1]
      assert(table.remove(t, pos) == v and t[pos] == nextv and #t == n-1)
      if n%20 == 0 then collectgarbage() end
    end
  end
  print("table.remove hash: ok")

  -- Integer arithmetic overflow on pos must not wrap into [1, #t] under JIT.
  local tobit = bit.tobit
  local function check_overflow(op, x0, y0, x1, y1)
    local t = {10, 20, 30, 40, 50}
    local xs, ys, out = {}, {}, {}
    for i = 1, 100 do
      xs[i] = (i < 70) and x0 or x1
      ys[i] = (i < 70) and y0 or y1
    end
    for i = 1, 100 do
      local a, b = tobit(xs[i]), tobit(ys[i])
      local p = op == "add" and (a + b) or op == "sub" and (a - b) or (a * b)
      out[i] = remove(t, p)
      t[#t+1] = 99
    end
    assert(out[1] == 10 and out[69] == 99)
    assert(out[70] == nil and out[100] == nil and #t == 36)
  end
  check_overflow("add", 0, 1, -2147483648, -2147483647)
  check_overflow("sub", 1, 0, -2147483648, 2147483647)
  check_overflow("mul", 1, 1, 2147483647, 2147483647)
  print("table.remove overflow: ok")

  -- Truncation must not backpropagate across arithmetic (trunc(x + 2) ~= trunc(x) + 2).
  local xs, out = {}, {}
  for i = 1, 100 do
    xs[i] = i <= 70 and 0.5 or (i == 71 and -0.5 or i == 72 and -1.5 or i == 73 and -0.1 or -0.9)
  end
  for i = 1, 100 do
    local t = {10, 20, 30, 40}
    out[i] = remove(t, xs[i] + 2)
  end
  assert(out[70] == 20 and out[71] == 10 and out[72] == nil and out[73] == 10 and out[74] == 10)
  print("table.remove trunc: ok")
end
