-- Also runnable with PUC Lua 5.1 (no arguments).
local mode = arg[1] or "puc51"
local puc = mode == "puc51"
local function check(t, n)
    assert(type(t) == "table")
    if mode == "legacy" then assert(t.n == nil) else assert(t.n == n) end
end

local function legacy(x, y, ...) return arg end
local function mixed(...)
    local before = arg
    local first = ...
    return before, arg, first
end
local function dead(...)
    if false then return ... end
    return function() return arg end
end
local function outer(...)
    local function inner(...) return ... end
    return arg, inner("inner")
end
local function shadow(...)
    local arg = {...}
    return arg
end

check(legacy(), 0)
check(legacy(1), 0)
check(legacy(1, 2), 0)
local t, inner = outer(1, nil, 3, nil)
check(t, 4)
assert(t[1] == 1 and t[3] == 3 and inner == "inner")
local explicit = shadow(1, nil, 3)
assert(explicit[3] == 3 and explicit.n == nil)
for i = 1, 2000 do
    local result = legacy(false, true, i, nil, 3, nil)
    check(result, 4)
    assert(result[1] == i and result[3] == 3)
    local before, after, first = mixed(i, nil)
    assert(before == after and first == i)
    if puc then assert(before == nil) else check(before, 2) end
end
local captured = dead(1, nil)()
if puc then assert(captured == nil) else check(captured, 2) end

-- No dependency on the caller's environment, including after serialization.
local restored = assert(loadstring(string.dump(legacy)))
check(restored(1, 2, nil, 4, nil), 3)
local restored_mixed = assert(loadstring(string.dump(mixed)))
local value = restored_mixed(1)
if puc then
    assert(value == nil)
    setfenv(restored, {select = function() return 99 end})
    check(restored(1, 2, nil, 4, nil), 3)
    setfenv(restored, {})
    check(restored(1, 2, nil), 1)
else
    check(value, 1)
end

-- The implicit arg local counts towards the 200-local limit, even if unused.
do
    local names = {}
    for i = 1, 200 do names[i] = "p"..i end
    local params = table.concat(names, ",")
    assert(loadstring("return function("..params..") end"))
    local fixed = table.concat(names, ",", 1, 199)
    local f = assert(loadstring("return function("..fixed..",...) return arg end"))()
    check(f(unpack({}, 1, 201)), 2)
    for _, extra in ipairs({"p201", "..."}) do
        local fn, err = loadstring("return function("..params..","..extra..") end")
        assert(not fn and err:find("more than 200 local variables", 1, true))
    end
end

-- Exercise the recorded count with different call frames on the same trace.
if puc then
    local function count(x, y, ...) return arg.n end
    local total = 0
    for i = 1, 10000 do
        total = total + count(i, false, nil, i) + count(i) + count(i, nil, i)
    end
    assert(total == 30000)
end

-- Varying caller argument counts into a JIT-compiled implicit-arg callee.
do
  local function callee(a, ...)
    return a, arg.n, arg[1], arg[2], arg[3]
  end
  local function dispatch(k)
    if k == 0 then return callee(10)
    elseif k == 1 then return callee(10, 1)
    elseif k == 2 then return callee(10, 1, 2)
    else return callee(10, 1, 2, 3) end
  end
  for i = 1, 400 do
    local k = i % 4
    local a, n, v1, v2, v3 = dispatch(k)
    assert(a == 10)
    if mode == "legacy" then
      assert(n == nil)
    else
      assert(n == k)
    end
    assert(v1 == (k >= 1 and 1 or nil))
    assert(v2 == (k >= 2 and 2 or nil))
    assert(v3 == (k >= 3 and 3 or nil))
  end
end
