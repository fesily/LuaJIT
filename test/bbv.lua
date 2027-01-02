-- Integration tests for the basic block versioning backend.
-- Run from the repository root with src/luajit test/bbv.lua.
local bbv = require("jit.bbv")
local hasutil, util = pcall(require, "jit.util")
local _, available = bbv.status()
assert(available, "this build has no BBV backend")
assert(jit.bbv == bbv)

-- Keep the harness out of per-function counts. The nested kernels are hot.
jit.off(true)
local count = 0
local function test(name, run)
  jit.off(run)
  bbv.on(1, 4)
  bbv.flush()
  run()
  assert(bbv.stats().failures == 0, "compilation failed in " .. name)
  count = count + 1
  print("ok " .. count .. " - " .. name)
end
jit.off(test)

local function checkhits(...)
  local hits = 0
  for _,fn in ipairs({...}) do
    for _,v in ipairs(bbv.versions(fn)) do hits = hits + v.hits end
  end
  assert(hits > 0 and bbv.stats().executed == hits)
end
jit.off(checkhits)

test("options, hot counters and invalid arguments", function()
  for _, pair in ipairs({{-2}, {65536}, {1.5}, {0/0}, {1,0},
                         {1,17}, {1,1.2}, {1,2^32+1}, {0,"xx"}}) do
    assert(not pcall(bbv.on, unpack(pair)))
  end
  assert(bbv.stats().hotloop == 1 and bbv.stats().maxversions == 4)
  local function add(x) return x + 3 end
  bbv.start("on", "8", "2")
  assert(add(4) == 7 and #bbv.versions(add) == 0)
  for i = 1, 20 do assert(add(i) == i+3) end
  assert(#bbv.versions(add) > 0)
  bbv.start("off")
  assert(not bbv.status() and bbv.stats().compiled == 0)
  bbv.on(-1, 4)
  jit.opt.start("hotloop=7")
  assert(bbv.stats().hotloop == 7)
  jit.opt.start("hotloop=56")
end)

test("native numeric loop, register reuse and bytecode stability", function()
  local function sum(n)
    local s = 0
    for i = 1, n do s = s + i end
    return s
  end
  local dump = string.dump(sum)
  assert(sum(100000) == 5000050000)
  assert(string.dump(sum) == dump)
  assert(assert(loadstring(dump))(999) == 499500)
  local stats = bbv.stats()
  assert(stats.enabled and stats.available and stats.compiled >= 2)
  assert(stats.executed >= 100000 and stats.direct >= 1)
  assert(stats.bytes > 0 and stats.mapped >= stats.bytes)
  assert(stats.metadata > 0 and stats.protos >= 2)
  local hot = false
  for _, v in ipairs(bbv.versions(sum)) do
    if v.hits > 50000 then
      hot = true
      assert(v.nins >= 2 and v.size > 0)
      if hasutil then
        local code, addr, offset = bbv.mcode(sum, v.pc, v.id)
        assert(#code == v.size and addr > 0 and offset < #code)
      end
    end
  end
  assert(hot)
  if hasutil then assert(not util.traceinfo(1)) end
  assert(bbv.mcode(sum, 999) == nil)
end)

test("loop-carried facts survive both branches and new input types", function()
  local function loop(n)
    local i, s = 1.5, 0.5
    while i <= n do
      s = s+i
      i = i+1
    end
    return s
  end
  assert(loop(100.5) == 5100.5)
  local carried = 0
  for _, v in ipairs(bbv.versions(loop)) do
    if v.carried ~= 0 then carried = carried + 1 end
  end
  assert(carried >= 2 and bbv.stats().reglinks >= 2)
  assert(loop(0) == 0.5 and loop(3) == 4.5)
  assert(not pcall(loop, "invalid") and not pcall(loop, nil))
  assert(loop(100.5) == 5100.5)
  checkhits(loop)
end)

test("lazy versions, branch folding and bounded generic context", function()
  bbv.on(1, 3)
  local function truth(x, unused)
    if x then return 1 else return 0 end
  end
  assert(truth(false, {}) == 0)
  assert(#bbv.versions(truth, 1) == 1)
  assert(truth(false, 20) == 0)
  assert(#bbv.versions(truth, 1) == 1) -- Unused argument types do not matter.
  assert(truth(7) == 1 and truth(0) == 1)
  assert(truth(nil) == 0 and truth({}) == 1 and truth("") == 1)
  assert(truth(true) == 1 and truth(truth) == 1 and truth(false) == 0)
  local v = bbv.versions(truth, 1)
  assert(#v == 3 and v[1].slots[0] == "false" and v[1].slots[1] == nil)
  assert(v[1].hits == 3 and v[2].hits == 2)
  assert(v[3].generic and v[3].guards == 0 and v[3].hits == 5)
  assert(bbv.stats().misses > 0 and bbv.stats().generic > 0)
  bbv.on(1, 1)
  assert(truth(true) == 1 and truth(nil) == 0)
  v = bbv.versions(truth, 1)
  assert(#v == 1 and v[1].generic)
end)

test("many contexts share the final generic version", function()
  bbv.on(1, 16)
  local function swap(a, b) return b, a end
  local values = {false, true, 1, "x", {}, swap}
  for _, x in ipairs(values) do
    for _, y in ipairs(values) do
      local a, b = swap(x, y)
      assert(a == y and b == x)
    end
  end
  local v = bbv.versions(swap, 1)
  assert(#v == 16 and v[16].generic and v[16].hits == 21)
  assert(v[16].guards == 0 and v[1].guards == 2)
  checkhits(swap)
end)

test("polymorphic join and short circuit copies", function()
  local function merge(select_left, a, b)
    local v
    if select_left then v = a else v = b end
    return not v, v and 37, v or 42
  end
  for i = 1, 200 do
    local a, b, c = merge(i % 2 == 0, "text", false)
    if i % 2 == 0 then
      assert(a == false and b == 37 and c == "text")
    else
      assert(a == true and b == false and c == 42)
    end
  end
  local joins = {}
  for _, v in ipairs(bbv.versions(merge)) do
    if v.pc > 1 then joins[v.pc] = (joins[v.pc] or 0) + 1 end
    assert(v.id <= 4)
  end
  for _, n in pairs(joins) do if n > 1 then return end end
  error("expected a join with more than one incoming context")
end)

test("large stack offsets and constants outside immediate load range", function()
  local names = {}
  for i=1,190 do names[i] = "x"..i end
  local wide = assert(loadstring("return function(n) local " ..
    table.concat(names,",") .. " x190=n for i=1,100 do x190=x190+i end " ..
    "return x1,x180,x190 end"))()
  local a,b,c = wide(5)
  assert(a == nil and b == nil and c == 5055)

  -- Skip the large branch at run time. Its constants force ISEQN to
  -- reference integers beyond 2048 and doubles beyond 4096 on ARM64.
  local src = {"return function(x, build) if build then"}
  for i=1,5000 do
    src[#src+1] = "x=" .. (100000+i)
    if i == 3000 then
      src[#src+1] = "end if not build and x==91000 then return 123 end if build then"
    end
  end
  src[#src+1] = "end if x==1000000 then return 11 end return x==0.75 end"
  local compare = assert(loadstring(table.concat(src,"\n")))()
  assert(compare(91000) == 123 and compare(0.75))
  assert(compare(1000000) == 11 and compare(0) == false)
  assert(#bbv.versions(compare) >= 3 and bbv.stats().executed >= 105)
end)

test("loops, signed steps, NaN and overflow", function()
  local function sum(a, b, step)
    local s = 0
    for i = a, b, step do s = s + i end
    return s
  end
  assert(sum(10, -4, -2) == 24)
  assert(sum(2.25, 1.25, -.25) == 8.75)
  assert(sum(5, 1, 1) == 0 and sum(1, 5, -1) == 0)
  assert(sum("1", "4", "1") == 10)
  assert(sum(2147483646, 2147483647, 1) == 4294967293)
  assert(sum(-2147483647, -2147483648, -1) == -4294967295)
  local nan = 0/0
  assert(sum(nan, 4, 1) == 0 and sum(2, nan, 1) == 0)
  local function compare(a, b)
    return a < b, a <= b, a >= b, a > b, a == b, a ~= b
  end
  local t = {compare(nan, 1)}
  for i = 1, 6 do assert(t[i] == (i == 6)) end
  local function arith(x, y)
    return 8-x, 8/x, x-y, x+y, x*y, x%y, 7%x, -x
  end
  local a,b,c,d,e,f,g,h = arith(-2, 3)
  assert(a == 10 and b == -4 and c == -5 and d == 1 and e == -6)
  assert(f == 1 and g == -1 and h == 2)
  assert(1/select(8, arith(0, 2)) == -math.huge)
  assert(select(4, arith(2147483647, 1)) == 2147483648)
  assert(select(5, arith(100000, 100000)) == 1e10)
  local function nested(n)
    local i, s = 0, 0
    while i < n do
      local j = 3
      repeat
        s = s + i + j
        j = j - 1
      until j == 0
      i = i + 1
    end
    return s
  end
  assert(nested(1000) == 1504500)
end)

test("bit bytecodes use VM shift and conversion semantics", function()
  local function bits(x, y)
    return ~x, x & y, x | y, x ~ y, x << y, x >> y, x ~>> y
  end
  for _, x in ipairs({0, 1, -3, 0.5, 2.5, 2^31, 2^32+7}) do
    for _, y in ipairs({-33, -1, 0, 3, 31, 32, 64}) do
      local a,b,c,d,e,f,g = bits(x, y)
      assert(a == bit.bnot(x) and b == bit.band(x,y) and c == bit.bor(x,y))
      assert(d == bit.bxor(x,y) and e == bit.lshift(x,y))
      assert(f == bit.rshift(x,y) and g == bit.arshift(x,y))
    end
  end
end)

test("safe navigation, coalescing, short functions and continue", function()
  const lookup = x -> x?.inner?.v ?? "absent"
  local same = |a, b| -> (a != b) && "different" || "equal"
  for i=1,10 do
    assert(lookup(nil) == "absent" and lookup({}) == "absent")
    assert(lookup({inner={v=false}}) == false)
    assert(lookup({inner={v=0}}) == 0)
    assert(same(1, 1) == "equal" and same("1", 1) == "different")
  end
  local function odd(n)
    local sum = 0
    for i = 1, n do
      if (i & 1) == 0 then continue end
      sum = sum + i
    end
    return sum
  end
  assert(odd(1000) == 250000)
  assert(#bbv.versions(lookup) > 0 and #bbv.versions(odd) > 0)
end)

test("array and hash mutation, rehash and environments", function()
  local function update(t, k, x)
    t[1] = t[1] + x
    t[k] = t[k] + t[1]
    t.total = t[k] - t.total
    return t.total, t[1], t[k]
  end
  local t = {1, 2, total=3, field=5}
  assert(update(t, 2, 4) == 4 and t[1] == 5 and t[2] == 7)
  for i = 1, 2000 do t["k" .. i] = i end
  assert(update(t, "field", 2) == 8 and t.field == 12)
  t[-1], t[1.5] = 10, 7
  assert(update(t, -1, 1) == 10)
  assert(update(t, 1.5, 0) == 5)
  local function global(x)
    bbv_test_global = bbv_test_global + x
    return bbv_test_global
  end
  setfenv(global, {bbv_test_global=2})
  assert(global(3) == 5)
  setfenv(global, {bbv_test_global=7})
  assert(global(4) == 11)
  assert(bbv.stats().exits > 0)
end)

test("missing keys, sparse hash entries and metamethod cache invalidation", function()
  local function lookup(t, k)
    return t.absent, t[k], t[7]
  end
  local function change(mt, f) mt.__index = f end
  local t = {}
  for i = 1, 10 do
    local a,b,c = lookup(t, i%2 == 0 and 10000 or "dynamic")
    assert(a == nil and b == nil and c == nil)
  end
  assert(bbv.stats().exits == 0)
  t[10000] = "hash"
  assert(select(2, lookup(t, 10000)) == "hash")
  local mt = {__index=false}
  mt.__index = nil
  setmetatable(t, mt)
  assert(lookup(t, "none") == nil)
  change(mt, function(_, k) return k end)
  local a,b,c = lookup(t, "none")
  assert(a == "absent" and b == "none" and c == 7)
  change(mt, nil)
  assert(lookup(t, "none") == nil)
  change(mt, {absent=5, [7]=9})
  a,b,c = lookup(t, 10000)
  assert(a == 5 and b == "hash" and c == 9)
end)

test("string and table lengths match the VM across holes and growth", function()
  local function length(t) return #t end
  local function reference(t) return #t end
  jit.off(reference)
  assert(length("") == 0 and length("a\0b") == 3)
  local t = {}
  for i = 1, 2048 do
    t[i] = i
    assert(length(t) == i)
  end
  for i = 2048, 1, -3 do
    t[i] = nil
    assert(length(t) == reference(t))
  end
  t.field = true
  t[2048] = 2
  assert(length(t) == reference(t))
  setmetatable(t, {__len=function() return 37 end})
  assert(length(t) == reference(t))
  assert(#bbv.versions(length, 1) == 2)
end)

test("pairs, sparse tables and changing iterator implementations", function()
  local function total(t)
    local s, n = 0, 0
    for k, v in pairs(t) do
      s, n = s + v, n + 1
    end
    return s, n
  end
  local t = {a=1, b=3, [0]=10, [-2]=9}
  local expect = 23
  for i = 1, 500 do
    if i % 5 ~= 0 then t[i] = i; expect = expect+i end
  end
  local s, n = total(t)
  assert(n == 404 and s == expect and total({}) == 0)
  assert(bbv.stats().executed > 400)
  -- ISNEXT changes the old ITERN to ITERC on this invocation.
  local function iter(t, i)
    i = i + 1
    if i <= 3 then return i, t[i] end
  end
  setfenv(total, {pairs=function(t) return iter, t, 0 end})
  s, n = total(t)
  assert(n == 3 and s == 6)
  setfenv(total, {pairs=pairs})
  s, n = total(t)
  assert(n == 404 and s == expect)
end)

test("deferred specialization observes new data, never an old slot", function()
  local function lookup(t, k, x)
    local key = k.value
    return t[key] == x
  end
  local t, k = {42, key=false}, {value=1}
  for i = 1, 100 do
    k.value = i % 2 == 0 and 1 or "key"
    assert(lookup(t, k, t[k.value]))
    assert(not lookup(t, k, nil))
  end
  assert(bbv.stats().deferred > 0)
  local changed = false
  for _, v in ipairs(bbv.versions(lookup)) do
    if v.id > 1 and v.pc > 1 then changed = true end
  end
  assert(changed)
end)

test("side exits preserve prior writes and metamethods run once", function()
  local calls, writes = 0, 0
  local o = setmetatable({}, {
    __index = function(_, k) calls = calls + 1; return k == "n" and 7 or 8 end,
    __newindex = function(_, _, v) writes = writes + v end,
    __add = function(_, b) calls = calls + 1; return b * 3 end,
    __len = function() return 12 end,
  })
  local function access(t, x)
    t[1] = t[1] + 1
    local v = x.n
    x.answer = v
    return x + t[1]
  end
  local t = {0}
  for i = 1, 50 do assert(access(t, o) == 3*i) end
  assert(calls == 100 and writes == 350 and t[1] == 50)
  local function coercion(x) return x*2 + 1 end
  assert(coercion(3) == 7 and coercion("3") == 7 and coercion(4) == 9)
  local ok, message = pcall(coercion, {})
  assert(not ok and message:match("arithmetic"))
  local mt = {__eq = function(a, b) return a.id == b.id end}
  local function same(a, b) return a == b end
  assert(same(setmetatable({id=5}, mt), setmetatable({id=5}, mt)))
end)

local hasffi, ffi = pcall(require, "ffi")
if hasffi then
  test("cdata comparisons and Lua callbacks through the FFI", function()
    local function compare(t)
      return t[1] == nil, t[1] == 42, t[1] ~= nil
    end
    local a,b,c = compare({ffi.new("void *")})
    assert(a and not b and not c)
    a,b,c = compare({ffi.new("int64_t", 42)})
    assert(not a and b and c)
    a,b,c = compare({"42"})
    assert(not a and not b and c)
    local cb = ffi.cast("int (*)(int)", function(i) return i+1 end)
    local function run(f, n)
      local total = 0
      for i=1,n do total = total + f(i) end
      return total
    end
    assert(run(cb, 200) == 20300)
    cb:free()
    assert(#bbv.versions(compare) > 0 and #bbv.versions(run) > 0)
  end)
end

test("closures, varargs, multiple returns and coroutines", function()
  local function maker(v)
    return function(x) return v + x end
  end
  local a, b = maker(3), maker(5)
  assert(a(1) == 4 and b(1) == 6)
  local function pack(x, ...) return x+1, ... end
  local function unpacked(x) return pack(x, a(x), b(x), "end") end
  local x, y, z, s = unpacked(2)
  assert(x == 3 and y == 5 and z == 7 and s == "end")
  local function take(x, y, ...)
    local a, b, c = ...
    return x, y, a, b, c
  end
  local x1, y1, a1, b1, c1 = take(2, 3, 4, 5, 6, 7)
  assert(x1 == 2 and y1 == 3 and a1 == 4 and b1 == 5 and c1 == 6)
  x1, y1, a1, b1, c1 = take(1)
  assert(x1 == 1 and y1 == nil and a1 == nil and b1 == nil and c1 == nil)
  x1, y1, a1, b1, c1 = take(1, 2, 3)
  assert(x1 == 1 and y1 == 2 and a1 == 3 and b1 == nil and c1 == nil)
  assert(#bbv.versions(take, 1) > 0 and #bbv.versions(pack, 1) > 0)
  local function run(n)
    local sum = 0
    for i = 1, n do
      sum = sum + i
      if i % 10 == 0 then coroutine.yield(sum) end
    end
    return sum
  end
  local co = coroutine.wrap(run)
  assert(co(30) == 55)
  collectgarbage()
  assert(co() == 210)
  jit.flush(run)
  assert(co() == 465 and co() == 465)
end)

test("open and closed upvalues, aliasing and GC barriers", function()
  local function counter(start)
    local value = start
    local function add(x)
      value = value + x
      return value
    end
    local function replace(x) value = x end
    local function get() return value end
    assert(add(1) == start+1) -- Open.
    return add, replace, get
  end
  local add, replace, get = counter(2)
  assert(add(2) == 5 and get() == 5) -- Closed.
  for i = 1, 1000 do
    replace({value=i})
    collectgarbage("step", 1)
    assert(get().value == i)
  end
  collectgarbage()
  assert(get().value == 1000)
  if debug.upvaluejoin then
    local v
    local function alias(fn)
      local x = 10
      local function read() return x end
      debug.upvaluejoin(fn, 1, read, 1)
      local s = 0
      for i = 1, 20 do
        s = s + x
        v = i
        s = s + x
      end
      return s
    end
    assert(alias(alias) == 410)
  end
end)

test("native return cache, nested calls, recursion and invalidation", function()
  local function pair(x) return x, x+2 end
  local function run(n)
    local s = 0
    for i = 1, n do
      local x, y = pair(i)
      s = s+x+y
    end
    return s
  end
  assert(run(1000) == 1003000 and bbv.stats().returns >= 999)
  checkhits(run, pair)
  local function recurse(n)
    if n == 0 then return 1 end
    return recurse(n-1) + 1
  end
  assert(recurse(500) == 501)
  local function four(x, y, z) return x, y, z, -x end
  local function unpacked(v)
    local a,b,c,d = four(7, pair(v))
    local e,f,g,h,i = four(v)
    return a==7 and b==v and c==v+2 and d==-7 and e==v and
           f==nil and g==nil and h==-v and i==nil
  end
  assert(unpacked(6))
  local function call(fn, x)
    local y = fn(x)
    return y + 1
  end
  assert(call(function(x) jit.flush(call); return x+1 end, 5) == 7)
  assert(call(function(x) bbv.flush(); return x+2 end, 5) == 8)
  assert(call(function(x) bbv.off(); return x+3 end, 5) == 9)
  bbv.on(1)
  assert(call(setmetatable({}, {__call=function(_,x) return x+4 end}),5) == 10)
  assert(call(math.abs, -10) == 11)
  assert(not pcall(call, error, "expected failure"))
  assert(call(pair, 55) == 56)
end)

test("hot calls with changing signatures and stack growth", function()
  local function invoke(fn)
    local s = 0
    for i = 1, 200 do s = s+fn(i) end
    return s
  end
  local function fixed(x) return x+1 end
  local function none() return 4 end
  local function missing(x, y, z)
    if y ~= nil or z ~= nil then error("stale argument") end
    return x+2
  end
  local function vararg(x, ...)
    local y = ...
    return x+(y or 3)
  end
  -- Keep the same compiled call site while changing the callee header.
  assert(invoke(fixed) == 20300 and bbv.stats().returns >= 199)
  assert(invoke(missing) == 20500)
  assert(invoke(none) == 800)
  assert(invoke(vararg) == 20700)
  assert(invoke(math.abs) == 20100)
  jit.off(fixed)
  assert(invoke(fixed) == 20300 and #bbv.versions(fixed) == 0)
  jit.on(fixed)
  assert(invoke(fixed) == 20300 and #bbv.versions(fixed) > 0)
  local function deep(n)
    if n == 0 then return 0 end
    return 1+deep(n-1)
  end
  local ok, err = pcall(deep, 100000)
  assert(not ok and tostring(err):find("stack overflow", 1, true))
  assert(deep(100) == 100 and invoke(fixed) == 20300)
end)

test("tail calls reuse frames and forward open result lists", function()
  local function sum(n, s)
    if n == 0 then return s end
    return sum(n-1, s+n)
  end
  -- Keep the accumulator a double even in dual-number builds.
  assert(sum(100000, 0.5) == 5000050000.5)
  assert(bbv.stats().tailcalls == 100000)
  assert(sum(100000, 0) == 5000050000) -- Also exercise integer overflow.
  checkhits(sum)
  local function count(...) return select("#", ...), ... end
  local function relay(f, g, x) return f(x, g(x)) end
  local function pass(f, g) return f(g()) end
  local function none() end
  local function three(x) return x+1, x+2, x+3 end
  local function many(f)
    return f(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)
  end
  local n,a,b,c,d = relay(count, three, 10)
  assert(n == 4 and a == 10 and b == 11 and c == 12 and d == 13)
  assert(pass(count, none) == 0 and many(count) == 12)
  assert(select(13, many(count)) == 12)
  assert(relay(math.abs, none, -8) == 8)
  local function enter(f, x) return f(x) end
  local co = coroutine.create(function()
    return enter(function(x) coroutine.yield(x) return x+1 end, 42)
  end)
  local ok, v = coroutine.resume(co)
  assert(ok and v == 42)
  bbv.flush()
  ok, v = coroutine.resume(co)
  assert(ok and v == 43)
end)

test("debug hooks, engine suspension and prototype invalidation", function()
  local function kernel(n)
    local x = 0
    for i = 1, n do x = x + i end
    return x
  end
  assert(kernel(1000) == 500500)
  local before = bbv.stats().executed
  local ticks = 0
  debug.sethook(function() ticks = ticks+1 end, "", 3)
  local result = kernel(1000)
  debug.sethook()
  assert(result == 500500 and ticks > 100 and bbv.stats().executed == before)
  jit.off()
  assert(not bbv.status() and not jit.status())
  assert(kernel(200) == 20100 and bbv.stats().executed == before)
  jit.on()
  assert(bbv.status() and kernel(100) == 5050 and bbv.stats().executed > before)
  jit.off(kernel)
  assert(#bbv.versions(kernel) == 0 and kernel(100) == 5050)
  assert(#bbv.versions(kernel) == 0)
  jit.on(kernel)
  assert(kernel(100) == 5050 and #bbv.versions(kernel) > 0)
  jit.flush(kernel)
  assert(#bbv.versions(kernel) == 0)
  kernel(100)
  jit.flush()
  assert(bbv.stats().mapped == 0 and bbv.stats().versions == 0)
end)

local hasprofile, profile = pcall(require, "jit.profile")
if hasprofile then
  test("profile start and stop preserve independent block versions", function()
    local function sum(n)
      local x = 0
      for i = 1, n do x = x+i end
      return x
    end
    assert(sum(1000) == 500500)
    local before = bbv.stats()
    profile.start("li10", function() end)
    local value = sum(10000)
    profile.stop()
    local after = bbv.stats()
    assert(value == 50005000 and before.compiled > 0)
    assert(after.executed >= before.executed + 9990)
    assert(#bbv.versions(sum) > 0)
    jit.flush()
    assert(bbv.stats().compiled == 0)
  end)
end

test("temporary backoff after short exits, followed by native recovery", function()
  local function loop(t, n)
    local s = 0
    for i = 1, n do s = s+t.x end
    return s
  end
  local t = setmetatable({}, {__index=function() return 4 end})
  assert(loop(t, 6000) == 24000)
  local before = bbv.stats()
  assert(before.backoffs > 0 and before.exits < 6000)
  t.x = 7
  assert(loop(t, 6000) == 42000)
  assert(bbv.stats().executed - before.executed > 5000)
end)

test("code budget exhaustion and recovery", function()
  local function sum(n)
    local s = 0
    for i = 1, n do s = s+i end
    return s
  end
  local limit = bbv.stats().maxmcode
  jit.opt.start("maxmcode=0")
  assert(sum(1000) == 500500)
  local blocked = bbv.stats()
  assert(blocked.failures > 0 and blocked.failures < 20)
  assert(blocked.mapped == 0 and blocked.metadata == 0 and blocked.compiled == 0)
  jit.opt.start("maxmcode="..limit)
  assert(sum(1000) == 500500 and bbv.stats().executed >= 999)
end)

test("a one-page cache can evict a suspended native caller", function()
  local function leaf(x) return x+10 end
  local function call(fn, x)
    local y = fn(x)
    return y+1
  end
  local limit = bbv.stats().maxmcode
  assert(leaf(10) == 20)
  local page = bbv.stats().mapped
  assert(page > 0)
  jit.opt.start("maxmcode="..page/1024)
  assert(call(leaf, 3) == 14)
  assert(bbv.stats().evictions == 1 and #bbv.versions(call) == 0)
  assert(#bbv.versions(leaf) > 0 and bbv.stats().mapped == page)
  for i = 1, 3000 do assert(call(leaf, i) == i+11) end
  local s = bbv.stats()
  assert(s.evictions > 1 and s.evictions < 100 and s.failures == 0)
  assert(s.mapped == page and s.protos == 1)
  jit.opt.start("maxmcode="..limit)
end)

test("weak prototypes and reused addresses", function()
  collectgarbage()
  local function generate(i)
    local f = assert(loadstring("return function(x) return x+"..i.." end"))()
    assert(f(1) == i+1)
    assert(#bbv.versions(f) == 1)
  end
  jit.off(generate)
  for i=1,500 do
    generate(i)
    if i % 10 == 0 then collectgarbage() end
  end
  collectgarbage()
  collectgarbage()
  local s = bbv.stats()
  assert(s.protos == 0 and s.blocks == 0 and s.versions == 0)
  assert(s.metadata == 0 and s.bytes == 0 and s.mapped == 0)
end)

test("switching to and from an existing trace", function()
  local function kernel(n)
    local x = 0
    for i = 1, n do x = x + i end
    return x
  end
  bbv.off()
  assert(not bbv.status() and jit.status())
  jit.flush()
  assert(kernel(2000) == 2001000)
  if hasutil then assert(util.traceinfo(1)) end
  bbv.on(1)
  assert(kernel(2000) == 2001000)
  if hasutil then assert(not util.traceinfo(1)) end
  assert(#bbv.versions(kernel) > 0)
  bbv.off()
  assert(kernel(2000) == 2001000)
  if hasutil then assert(util.traceinfo(1)) end
end)

print("1.." .. count)
