-- Typed block IR, register allocation and precise exit recovery.
local b = require("jit.bbv")
jit.off(true)
assert(select(2, b.status()))
assert(not b.keepir() and not pcall(b.keepir, 1))
local count = 0
local function test(name, fn)
  jit.off(fn)
  b.on(1, 4)
  b.flush()
  assert(b.keepir(true))
  fn()
  assert(b.stats().failures == 0, "compilation failed in " .. name)
  count = count+1
  print("ok " .. count .. " - " .. name)
end
jit.off(test)

test("typed IR and opt-in retention", function()
  local function f(x)
    local y = x + 1.25
    return y * 2.5
  end
  assert(f(3.5) == 11.875 and f(1.5) == 6.875)
  local v = b.versions(f, 1)[1]
  local ir = b.ir(f, 1)
  assert(v.guards == 1 and v.slots[0] == "number" and v.hits == 2)
  assert(#ir == 3 and ir[1].op == "ADD" and ir[2].op == "MUL")
  assert(ir[1].type == "number" and ir[2].x == "number")
  assert(ir[3].op == "RET" and ir[3].pc == 3)
  assert(not next(ir[2].checks) and v.elided >= 2)
  assert(v.nreg == 3 and v.snapshots > 0 and b.stats().irins == 3)
  assert(f("3.5") == 11.875 and not b.ir(f, 1, 2))
  assert(not b.ir(f, 999) and not b.ir(f, 1, 0))
  ir[1].op = "changed"
  assert(b.ir(f, 1)[1].op == "ADD")
  assert(not b.keepir(false) and b.ir(f, 1))
  jit.flush(f)
  assert(not b.ir(f, 1) and f(3.5) == 11.875 and not b.ir(f, 1))
  assert(b.keepir(true))
end)

test("folded branch and unknown field specialization", function()
  local function choose(x) if x then return 7 else return 11 end end
  assert(choose(nil) == 11 and choose(false) == 11 and choose(0) == 7)
  for i=1,3 do assert(b.ir(choose, 1, i)[1].op == "JMP") end
  local function field(t)
    local y = t.x + 1.25
    return y * 2.5
  end
  local t = {x=3.5}
  assert(field(t) == 11.875)
  local ir = b.ir(field, 1)
  assert(ir[1].op == "TGET")
  if #ir == 1 then
    assert(ir[1].type == "unknown" and b.versions(field, 1)[1].deferred)
    assert(b.versions(field, 2)[1].slots[1] == "number")
  else
    assert(ir[1].type == "number" and b.versions(field, 1)[1].loadchecks == 1)
    assert(not next(ir[2].checks) and not next(ir[3].checks))
  end
  t.x = "3.5"
  assert(field(t) == 11.875)
  t.x = false
  assert(not pcall(field, t))
  t.x = 1.5
  assert(field(t) == 6.875)
end)

test("numeric field updates reuse a live element and recover on a miss", function()
  -- Generic versions also guard the second operand at the arithmetic op.
  b.on(1,1)
  local function update(t,y) t.x=t.x+y return t.x end
  local t = {x=3.25}
  assert(update(t,1.5) == 4.75 and t.x == 4.75)
  local ir = b.ir(update,1)
  assert(ir[1].type == "number" and ir[2].checks[1] == "number")
  assert(ir[3].op == "TSET" and ir[3].reuse)
  assert(ir[4].op == "MOV" and ir[4].reuse)
  assert(b.stats().reused == 2 and b.stats().loadchecks == 1)
  t.x = "1.5"
  assert(update(t,1.25) == 2.75 and t.x == 2.75)
  local adds = 0
  local y = setmetatable({}, {__add=function(a)
    adds = adds+1
    assert(a == 2.75)
    for i=1,128 do t["key"..i] = true end
    return 5.25
  end})
  assert(update(t,y) == 5.25 and adds == 1 and t.x == 5.25)
  local reads, writes = 0,0
  local mt = {
    __index=function() reads=reads+1 return 4.5 end,
    __newindex=function(obj,k,v)
      writes=writes+1
      rawset(obj,k,v+0.25)
    end
  }
  local proxy = setmetatable({},mt)
  assert(update(proxy,1.5) == 6.25 and reads == 1 and writes == 1)
  assert(update(proxy,1.5) == 7.75 and reads == 1 and writes == 1)
  local function alias(a,k)
    k = a[k]+1.5
    a[k] = k
    return a[k]
  end
  local a = {1.5,false,false}
  assert(alias(a,1) == 3 and a[1] == 1.5 and a[3] == 3)
  for _,ins in ipairs(b.ir(alias,1)) do
    if ins.op == "TSET" then assert(not ins.reuse) end
  end
end)

test("integer registers preserve tags and overflow inputs", function()
  local function inc(x)
    x = x + 2
    x = x - 1
    return x
  end
  assert(inc(7) == 8 and inc(2147483646) == 2147483647)
  assert(inc(2147483647) == 2147483648)
  assert(inc(1.25) == 2.25)
  local v = b.versions(inc, 1)[1]
  local gp = v.slots[0] == "integer" and jit.os ~= "Windows"
  if gp then
    assert(v.ngp > 0 and type(v.registers[0]) == "string")
    assert(v.elided > 0 and b.stats().exits > 0)
  end
  -- Exercise short and full-width immediates near the int32 limits.
  local function large(x)
    return x+2147483647, x-2147483647, x*2147483647, x+(-2147483647)
  end
  for _,i in ipairs({0,1,-1,2,-2}) do
    local a,b,c,d = large(i)
    assert(a==i+2147483647 and b==i-2147483647)
    assert(c==i*2147483647 and d==i-2147483647)
  end
  local function f(t,x,n)
    for i=1,n do
      x=x+1
      t[i]=x
    end
    return x,t[2],t[n]
  end
  local t = {}
  for i=1,64 do t[i] = false end
  local x,y,z = f(t,2147483620,64)
  assert(x == 2147483684 and y == 2147483622 and z == x)
  for i=1,64 do assert(t[i] == 2147483620+i) end
  local function mixed(n)
    local s,i=0.5,1
    while i<=n do s=s+i i=i+1 end
    return s,i
  end
  local sum, i = mixed(2000)
  assert(sum == 2001000.5 and i == 2001)
  for _,ver in ipairs(b.versions(mixed)) do
    local gprs, used = 0, {}
    for _,r in pairs(ver.registers) do
      assert(not used[r])
      used[r] = true
      if type(r) == "string" then gprs=gprs+1 end
    end
    assert(ver.ngp == gprs)
  end
end)

test("signed integer comparisons and power-of-two remainder", function()
  local function masks(x)
    return x%1, x%8, x%65536, x%1073741824
  end
  local function cmp(x,y)
    local m = 0
    if x <  y then m=m+1 end
    if x <= y then m=m+2 end
    if x >  y then m=m+4 end
    if x >= y then m=m+8 end
    if x == y then m=m+16 end
    if x ~= y then m=m+32 end
    if x == -1 then m=m+64 end
    if y ~= 2147483647 then m=m+128 end
    return m
  end
  local values = {7, -1, -2147483648, 2147483647, -8, 0, -0.0, 1.5, -2.5}
  local divisors = {1, 8, 65536, 1073741824}
  for _,x in ipairs(values) do
    local actual = {masks(x)}
    for j,k in ipairs(divisors) do
      local ref = x%k
      assert(actual[j] == ref and 1/actual[j] == 1/ref)
    end
    for _,y in ipairs(values) do
      local ref = (x < y and 35 or x > y and 44 or 26)
      if x == -1 then ref=ref+64 end
      if y ~= 2147483647 then ref=ref+128 end
      assert(cmp(x,y) == ref)
    end
  end
  local v = b.versions(masks, 1)[1]
  if v and v.slots[0] == "integer" then
    local ir = b.ir(masks,1)
    for i=1,4 do
      assert(ir[i].op == "MODPOW2")
      assert(ir[i].type == (jit.arch == "arm64" and "integer" or "number"))
    end
  end
end)

test("wide slots and register pressure", function()
  local names, args = {}, {}
  for i=1,40 do names[i] = "p"..i; args[i] = i+0.25 end
  local prefix = "return function(" .. table.concat(names,",") .. ") "
  local wide = assert(loadstring(prefix ..
    "p38=p38+0.5 p38=p38*2 p38=p38+1 return p38 end"))()
  assert(wide(unpack(args)) == 78.5)
  local v = b.versions(wide,1)[1]
  assert(v.registers[37] and v.slots[37] == "number" and v.elided >= 2)
  local many = assert(loadstring(prefix ..
    "return " .. table.concat(names,"+") .. " end"))()
  assert(many(unpack(args)) == 830)
  v = b.versions(many,1)[1]
  local seen, actual = {}, 0
  for slot, reg in pairs(v.registers) do
    assert(slot >= 0 and not seen[reg])
    seen[reg], actual = true, actual+1
    if jit.os == "Windows" then assert(reg < 6) end
  end
  assert(v.nreg == actual and actual < 40 and actual > 0)
  assert(#b.versions(many) >= 2)
end)

test("native loop carries dirty registers and hoists constants", function()
  local function calc(n)
    local s = 0.5
    for i=0.5,n,1.25 do s = s+i*1.25+2.5 end
    return s
  end
  local ref = assert(loadstring(string.dump(calc)))
  jit.off(ref)
  assert(calc(1250.5) == ref(1250.5))
  assert(calc(0.5) == ref(0.5) and calc(-2) == ref(-2))
  local s = b.stats()
  assert(s.loopregs > 0 and s.executed > 990)
  if jit.os ~= "Windows" then assert(s.hoisted >= 2) end
  local total = 0
  for _,v in ipairs(b.versions(calc)) do
    local n = 0
    for slot,reg in pairs(v.loopslots) do
      assert(v.registers[slot] == reg)
      n = n+1
    end
    assert(n == v.loopregs)
    total = total+n
  end
  assert(total == s.loopregs)
end)

test("dirty registers travel in both directions around a while loop", function()
  b.on(8,4)
  local function sum(n)
    local i,s = 0.5,0.25
    while i<=n do s=s+i i=i+1 end
    return s
  end
  assert(sum(512.25) == 131072.25 and sum(4.25) == 8.25)
  local stats = b.stats()
  assert(stats.forwarded >= 2 and stats.reglinks >= stats.forwarded)
  local count, slots = 0, {}
  for _,v in ipairs(b.versions(sum)) do
    if v.hits > 500 then
      for k=1,2 do
        assert(v.slots[k] == "number" and v.out[k] == "number")
        assert(v.accept[k] and v.accept[k] == v.pending[k])
        if slots[k] then assert(v.accept[k] == slots[k]) end
        slots[k] = v.registers[k]
      end
      count = count+1
    end
  end
  assert(count == 2)
  assert(sum(-1) == 0.25 and sum(0/0) == 0.25)
  assert(not pcall(sum, false))
  assert(sum(512.25) == 131072.25)
  jit.flush(sum)
  assert(#b.versions(sum) == 0 and sum(512.25) == 131072.25)
end)

test("guard before the first write restores the previous iteration", function()
  local function sum(t, out, n)
    local s = 0.5
    for i=1,n do
      local x = t[i]
      s = s+x
      out[i] = s
    end
    return s
  end
  local calls = 0
  local mt = {__index = function(_,i)
    calls = calls+1
    assert(i == 47)
    return 2.5
  end}
  jit.off(mt.__index)
  local t, out, expected = {}, {}, {}
  local s = 0.5
  for i=1,128 do
    t[i], out[i] = i+0.5, false
    s = s+((i == 47 or i == 92) and 2.5 or t[i])
    expected[i] = s
  end
  t[47], t[92] = nil, "2.5"
  setmetatable(t, mt)
  assert(sum(t,out,128) == s and calls == 1)
  for i=1,128 do assert(out[i] == expected[i]); out[i] = false end
  t[65] = false
  assert(not pcall(sum, t, out, 128) and calls == 2)
  for i=1,64 do assert(out[i] == expected[i]) end
  for i=65,128 do assert(out[i] == false) end
  assert(b.stats().exits > 0 and b.stats().snapshots > 0)
end)

test("a table and a boolean flow across an intervening branch", function()
  local function choose(t, flag, n)
    local s = t.x
    if flag then
      if n > 0 then s = s+1 end
    else
      s = s+3.5
    end
    return s+t.x
  end
  assert(choose({x=4.5},true,1) == 10)
  local found = false
  for _,v in ipairs(b.versions(choose)) do
    if v.ncarry >= 2 and v.slots[0] == "table" and v.slots[1] == "true" then
      found = true
    end
  end
  assert(found and b.stats().direct > 0)
  assert(choose({x=4.5},false,1) == 12.5)
  assert(choose({x=4.5},true,-1) == 9)
  assert(choose({x="4.5"},true,1) == 10)
  assert(not pcall(choose, {}, false, 2))
end)

test("an untyped store reads the live-in before its redefinition", function()
  local function save(t, n)
    local x = 0.5
    for i=1,n do
      t[1] = x
      x = i+1.25
    end
    return t[1], x
  end
  for _,cap in ipairs({4,1}) do
    b.on(1,cap)
    local t = {false}
    local a,c = save(t, 1000)
    assert(a == 1000.25 and c == 1001.25)
    a,c = save(t,1)
    assert(a == 0.5 and c == 2.25)
  end
end)

test("exit maps preserve negative zero and intermediate stack values", function()
  local function run(x, obj)
    local a = -x
    local v = x*1.5
    v = v+0.5
    local z = obj.foo
    return a, v, z, v+z
  end
  local calls = 0
  local function index()
    calls = calls+1
    return 1.25
  end
  jit.off(index)
  local obj = setmetatable({}, {__index=index})
  local a,v,z,r = run(0, obj)
  assert(1/a == -math.huge and v == 0.5 and z == 1.25 and r == 1.75)
  a,v,z,r = run(-0.0, obj)
  assert(1/a == math.huge and v == 0.5 and r == 1.75)
  a,v,z,r = run(3.5, obj)
  assert(a == -3.5 and v == 5.75 and z == 1.25 and r == 7)
  assert(calls == 3)
end)

if debug.upvaluejoin then
  test("an open upvalue observes the latest register value", function()
    local up
    local function run(fn)
      local x = 0.5
      local function get() return x end
      debug.upvaluejoin(fn, 1, get, 1)
      local s = 0.5
      for i=1,1000 do
        x = x+1.25
        s = s+up
      end
      return s
    end
    assert(run(run) == 626125.5)
  end)
end
test("a guard at the start of a long block still backs off", function()
  local f = assert(loadstring("return function(n,t) local s=0.5 " ..
    "for i=1,n do local y=t.x " .. ("s=s+0.125 "):rep(14) ..
    "s=s+y end return s end", "=long-guard"))()
  local function missing() return 0.25 end
  jit.off(missing)
  local t = setmetatable({x=0.25}, {__index=missing})
  assert(f(500,t)==1000.5)
  local long = false
  for _,v in ipairs(b.versions(f)) do
    if v.nins>=15 and v.hits>400 then long=true end
  end
  assert(long)
  t.x=nil
  local before=b.stats()
  assert(f(6000,t)==12000.5)
  local after=b.stats()
  assert(after.backoffs>before.backoffs and after.exits-before.exits<6000)
  t.x=0.5
  assert(f(6000,t)==13500.5 and b.stats().executed-after.executed>5000)
end)
b.off()
b.keepir(false)
assert(b.stats().metadata == 0)
print("1.." .. count)
