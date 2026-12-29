-- Exercise small TDUP templates after their temporary parser tables die.
-- Run with and without -DLJ_OPT_HASH_COLO=1, both -jon and -joff.
local new = require("table.new")
local clear = require("table.clear")
local functions = {}
for i = 1, 64 do
  functions[i] = assert(loadstring([[
    local x = ...
    return {a=]]..i..[[, b=x}, {1, 2, a=3, b=x, c=false, d=4}
  ]]))
end
collectgarbage()
collectgarbage()
for pass = 1, 20 do
  for i = 1, #functions do
    local a, b = functions[i](pass)
    assert(a.a == i and a.b == pass)
    assert(b[2] == 2 and b.a == 3 and b.b == pass and b.c == false and b.d == 4)
    a.a = false
    b.d = nil
    for k = 1, 80 do b[k] = k end
    for k = 1, 40 do b["key"..k] = k end
    assert(b[80] == 80 and b.b == pass and b.key40 == 40)
  end
  collectgarbage()
end

-- Array separation must not change the original location of inline nodes.
for _, n in ipairs{0, 1, 15, 16, 64} do
  for h = 0, 5 do
    local t = new(n, h)
    t.x, t.y = 11, 22
    for k = 0, 256 do t[k] = k end
    for k = 1, 128 do t["field"..k] = -k end
    assert(t.x == 11 and t.y == 22 and t.field128 == -128 and t[256] == 256)
    clear(t)
    assert(next(t) == nil)
    t.x = 33
    assert(t.x == 33)
  end
end
collectgarbage()

-- Constructors with up to 16 hash keys: covers every LJ_OPT_HASH_COLO_MAX
-- (4, 8 or 16). Templates must survive collection of the parser tables.
local wide = {}
for nk = 1, 20 do
  local fields = {}
  for k = 1, nk do fields[k] = ("w%d="):format(k)..k end
  wide[nk] = assert(loadstring("local x = ... return {"..
    table.concat(fields, ", ")..", wx=x, 1, 2}"))
end
collectgarbage()
collectgarbage()
for pass = 1, 20 do
  for nk = 1, #wide do
    local t = wide[nk](pass)
    for k = 1, nk do assert(t["w"..k] == k) end
    assert(t.wx == pass and t[1] == 1 and t[2] == 2)
    for k = 1, 64 do t[k] = k end
    for k = 1, 64 do t["extra"..k] = k end
    for k = 1, nk do assert(t["w"..k] == k) end
    assert(t.extra64 == 64 and t[64] == 64)
  end
  collectgarbage()
end
