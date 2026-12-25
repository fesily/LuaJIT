-- Enter the loop from the interpreter so the caller's varargs are off-trace.
if jit then jit.off(true) end
local function check(expected, ...)
  assert(select("#", ...) == expected.n)
  for j = 1, expected.n do assert(select(j, ...) == expected[j]) end
  return 1
end

local function forward(expected, unused, ...)
  local sum = 0
  for i = 1, 512 do sum = sum + check(expected, ...) end
  assert(sum == 512)
end

local function pack(expected, ...)
  for i = 1, 512 do
    local t = {...}
    for j = 1, expected.n do assert(t[j] == expected[j]) end
    assert(t[expected.n+1] == nil)
  end
end

local inputs = {
  {n=0}, {n=1, nil}, {n=1, false}, {n=1, true}, {n=2, 7, nil},
  {n=3, 1, 2, 3}, {n=4, "a", nil, {}, nil}, {n=1, 42}
}
for round = 1, 10 do
  for _, v in ipairs(inputs) do
    forward(v, 0, unpack(v, 1, v.n))
    pack(v, unpack(v, 1, v.n))
  end
  forward(inputs[1]) -- Missing fixed parameter.
end

-- More results than the recorder's slot limit must fall back safely.
local many = {n=260, [1]="first", [260]="last"}
forward(many, 0, unpack(many, 1, many.n))

-- Large-arity trace exit with minimal stack headroom (fresh coroutine stack).
do
  local function g(x, y)
    if x == 180 then return "exit" end
    return (x or 0) + (y or 0)
  end
  local function f(n, ...)
    local last
    for i = 1, n do
      local ok, res = pcall(g, i, ...)
      assert(ok)
      last = res
    end
    return last
  end
  local args = {}
  for i = 1, 160 do args[i] = i end
  local co = coroutine.create(function(...)
    return f(200, ...)
  end)
  local ok, res = coroutine.resume(co, unpack(args, 1, 160))
  assert(ok and res == 201)
end
