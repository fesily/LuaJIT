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

-- 129-argument root return and numeric forwarding in a fresh coroutine.
do
  local function relay129(...)
    repeat return ... until true
  end
  local params = {}
  for i = 1, 129 do params[i] = "a" .. i end
  local pick129 = assert(loadstring("return function(" .. table.concat(params, ",") ..
                                    ") return a1 + a129 end"))()
  local function fwd129(n, ...)
    local s = 0
    for i = 1, n do
      s = s + pick129(...)
    end
    return s
  end
  local args = {}
  for i = 1, 129 do args[i] = i + 0.5 end
  for i = 1, 100 do
    local res = {relay129(unpack(args, 1, 129))}
    assert(#res == 129 and res[1] == 1.5 and res[129] == 129.5)
  end
  local co = coroutine.create(relay129)
  local out = {coroutine.resume(co, unpack(args, 1, 129))}
  assert(out[1] == true and out[2] == 1.5 and out[130] == 129.5)
  assert(fwd129(100, unpack(args, 1, 129)) == 100 * (1.5 + 129.5))
end
