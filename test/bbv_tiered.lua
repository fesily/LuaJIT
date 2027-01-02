-- Native BBV backedges must respect Trace's counters, guards and lifecycle.
local b = require("jit.bbv")
local hasutil, u = pcall(require, "jit.util")
jit.off(true)
local count = 0
local function test(name, fn)
  jit.off(fn)
  jit.flush()
  b.tiered(4, 4)
  jit.opt.start("hotloop=96", "hotexit=3", "maxrecord=4000")
  fn()
  assert(b.stats().failures == 0)
  count = count+1
  print("ok " .. count .. " - " .. name)
end
jit.off(test)

test("first-tier warmup, native backedge and promotion", function()
  for _,v in ipairs({-1, 0.5, 65536, "bad"}) do assert(not pcall(b.tiered,v)) end
  assert(not pcall(b.tiered,4,0))
  b.start("tiered", "4", "4")
  assert(b.status() and b.stats().tiered and not b.stats().hybrid)
  assert(b.stats().tierwarm == 4 and b.stats().hotloop == 96)
  local function sum(n)
    local s = 0.5
    for i=1,n do s = s+i end
    return s
  end
  local dump = string.dump(sum)
  assert(sum(12) == 78.5)
  local a = b.stats()
  assert(a.executed > 0 and a.handoffs == 0 and a.promotions == 0)
  assert(#b.versions(sum) > 0 and (not hasutil or not u.traceinfo(1)))
  assert(sum(300000) == 45000150000.5)
  local s = b.stats()
  assert(s.handoffs == 1 and s.promotions == 1 and s.executed < 500)
  assert(s.executed > a.executed and #b.versions(sum) == 0)
  assert(s.trace_mapped > 0 and (not hasutil or u.traceinfo(1)))
  assert(sum(300000) == 45000150000.5 and b.stats().executed == s.executed)
  assert(dump == string.dump(sum))
  if hasutil then
    local _, addr = u.tracemc(1)
    b.flush()
    assert(select(2, u.tracemc(1)) == addr)
    b.hybrid()
    assert(select(2, u.tracemc(1)) == addr)
    b.tiered()
    assert(select(2, u.tracemc(1)) == addr)
    jit.flush(1)
    assert(sum(300000) == 45000150000.5 and b.stats().promotions >= 1)
  end
end)

test("Trace starts on the same iteration with and without BBV", function()
  local function loop(n, state)
    local sum = 0.5
    for i=1,n do
      state[1] = i
      sum = sum+i
    end
    return sum
  end
  local state, observed = {0}
  local function watch(ev, _, fn)
    if ev == "start" and fn == loop and not observed then
      observed = state[1]
    end
  end
  jit.off(watch)
  if not pcall(jit.attach, watch, "trace") then return end
  -- Use the same prototype, and reset the VM's biased counters each time.
  for _,hot in ipairs({7, 27, 56, 99}) do
    local first
    for mode=1,2 do
      jit.flush()
      if mode == 1 then b.off() else b.tiered(1) end
      jit.opt.start("hotloop="..hot)
      state[1], observed = 0, nil
      assert(loop(2000, state) == 2001000.5 and state[1] == 2000)
      assert(observed and observed > 0)
      if mode == 1 then
        first = observed
      else
        assert(observed == first)
        assert(b.stats().handoffs == 1 and b.stats().promotions == 1)
      end
    end
  end
  jit.attach(watch)
end)

test("a lower Trace threshold can bypass BBV", function()
  b.on(3,4)
  assert(b.stats().hotloop == 3)
  b.off()
  assert(b.stats().hotloop == 96)
  b.tiered(128)
  jit.opt.start("hotloop=4")
  local function sum(n)
    local s = 0.5
    for i=1,n do s = s+i end
    return s
  end
  assert(sum(1000) == 500500.5)
  assert(b.stats().compiled == 0 and b.stats().trace_mapped > 0)
end)

test("while loop, side branches and explicit prototype controls", function()
  local function f(n, flag)
    local s, i = 0.5, 0
    while i < n do
      i = i+1
      if flag then s=s+i else s=s-i end
    end
    return s
  end
  jit.off(f)
  assert(f(2000,true) == 2001000.5)
  assert(#b.versions(f) == 0 and b.stats().trace_mapped == 0)
  jit.on(f)
  jit.opt.start("hotloop=64")
  assert(f(2000,true) == 2001000.5)
  assert(b.stats().handoffs > 0 and b.stats().promotions > 0)
  for i=1,100 do
    local sign = i%2 == 0 and 1 or -1
    assert(f(2000,sign == 1) == 0.5 + sign*2001000)
  end
  jit.flush(f)
  assert(#b.versions(f) == 0 and f(12,true) == 78.5)
end)

test("warm function entries promote with missing arguments", function()
  local function add(x,y) return x+(y or 1.5) end
  assert(add(2) == 3.5)
  for i=1,8000 do assert(add(i) == i+1.5) end
  assert(add(4,3) == 7)
  local s = b.stats()
  assert(s.executed > 0 and s.promotions > 0 and s.trace_mapped > 0)
end)

test("retry penalties and eventual blacklisting retain BBV", function()
  b.tiered(1)
  jit.opt.start("maxrecord=32")
  local n, copies = 180000, 96
  local f = assert(loadstring("return function(n) local s=0.5 for i=1,n do " ..
               ("s=s+i "):rep(copies) .. "end return s end"))()
  assert(f(n) == 0.5+copies*n*(n+1)/2)
  local a = b.stats()
  assert(a.executed > n and a.promotions == 0 and #b.versions(f) > 0)
  assert(a.handoffs > 1 and a.handoffs < 100)
  assert(f(n) == 0.5+copies*n*(n+1)/2)
  local s = b.stats()
  assert(s.executed > a.executed+n and s.handoffs == a.handoffs)
  jit.on(f)
  assert(#b.versions(f) == 0)
  jit.opt.start("maxrecord=4000", "hotloop=56")
  assert(f(10000) == 0.5+copies*50005000)
  assert(b.stats().promotions > 0)
end)

test("a terminal side trace may use BBV and rejoin the root", function()
  jit.opt.start("hotloop=128","hotexit=4","maxside=0")
  -- Deliberately run out of side traces. Keep this root across BBV flushes
  -- and mode changes to exercise the VM's conditional dispatch marker.
  local function f(n)
    local s = 0.5
    for i=1,n do
      if i%2==0 then
        s=s+1 s=s+2 s=s+3 s=s+4 s=s+5 s=s+6
      else
        s=s+0.25
      end
    end
    return s
  end
  local function check()
    assert(f(20000) == 212500.5)
  end
  jit.off(check)
  check()
  local s = b.stats()
  assert(s.promotions == 1 and s.sideprobes > 9000)
  assert(s.tracejoins > 9000 and s.backoffs == 0)
  assert(#b.versions(f)>0)
  if hasutil then assert(u.traceinfo(2).linktype == "interpreter") end
  local addr = hasutil and select(2,u.tracemc(1))
  b.flush()
  assert(#b.versions(f)==0)
  check()
  s = b.stats()
  assert(s.promotions==0 and s.sideprobes==10000 and s.executed>9900)
  b.off()
  check()
  assert(b.stats().executed == 0)
  b.hybrid()
  check()
  assert(b.stats().sideprobes == 0 and b.stats().executed == 0)
  b.tiered(1)
  local ticks = 0
  debug.sethook(function() ticks=ticks+1 end, "", 1)
  check()
  debug.sethook()
  assert(ticks>0 and b.stats().sideprobes == 0)
  check()
  assert(b.stats().sideprobes==10000 and b.stats().tracejoins>=10000)
  if hasutil then assert(select(2,u.tracemc(1))==addr) end
  -- With a regular side trace available the original link takes priority.
  jit.flush()
  jit.opt.start("maxside=100","hotloop=128")
  check()
  if hasutil then assert(u.traceinfo(2).linktype~="interpreter") end
  assert(b.stats().sideprobes==0)
end)

test("a short arithmetic side exit avoids the BBV probe", function()
  jit.opt.start("hotloop=128","hotexit=4","maxside=0")
  local function f(n)
    local x = 0.5
    for i=1,n do
      if i%2==0 then x=x+1 x=x+2 x=x+3 else x=x+0.25 end
    end
    return x
  end
  assert(f(20000)==62500.5)
  if hasutil then assert(u.traceinfo(2).linktype=="interpreter") end
  assert(b.stats().sideprobes==0)
  jit.opt.start("maxside=100")
end)

test("exhausted side retries use BBV without repeating table writes", function()
  jit.opt.start("hotloop=128","hotexit=4","maxrecord=48","tryside=2")
  local f = assert(loadstring("return function(n,t) local x=0.5 " ..
    "for i=1,n do if i%2==0 then " .. ("x=x+0.5 "):rep(96) ..
    "t[1]=t[1]+1 else x=x+0.25 end end return x end", "=retry"))()
  local t = {0.5}
  assert(f(20000,t)==482500.5 and t[1]==10000.5)
  local s = b.stats()
  assert(s.sideprobes>9000 and s.tracejoins>9000)
  assert(s.executed > 27000 and #b.versions(f)>=3)
  jit.flush(f)
  assert(#b.versions(f)==0 and f(2,t)==48.75 and t[1]==10001.5)
  jit.opt.start("tryside=4")
end)

test("completed side prefixes survive the handoff to closure creation", function()
  -- The recorder cannot compile FNEW. Keep default recording limits and
  -- vary just the length of the work done before that instruction.
  b.tiered(8,4)
  jit.opt.start("hotloop=56","hotexit=10","maxside=100","tryside=4")
  for _,copies in ipairs({3,12}) do
    jit.flush()
    local f = assert(loadstring("return function(n) local s,last=0.5 " ..
      "for i=1,n do if i%2==0 then " .. ("s=s+0.125 "):rep(copies) ..
      "local saved=s last=function() return saved end " ..
      "else s=s+0.25 end end return s,last end", "=closure"))()
    local expected = 10000*(copies*0.125+0.25)
    local v, first = f(4000)
    assert(v==0.5+expected/5 and first()==v)
    local before = b.stats()
    local result, last = f(20000)
    assert(result==0.5+expected and last()==result and first()==v)
    local stats = b.stats()
    assert(stats.sideprobes-before.sideprobes==10000)
    local exits = stats.fallbacks-before.fallbacks
    if copies==3 then
      assert(stats.backoffs>before.backoffs and exits>0 and exits<10000)
    else
      assert(stats.backoffs==before.backoffs and exits==10000)
      assert(stats.executed-before.executed>=10000)
    end
    if hasutil then assert(u.traceinfo(2).linktype=="interpreter") end
  end
end)

test("debug hooks and global pause bypass BBV probes", function()
  b.tiered(1)
  local function calc(x) return (x+1.25)*2.5 end
  assert(calc(3.5) == 11.875 and #b.versions(calc) == 1)
  local n, ticks = b.stats().executed, 0
  debug.sethook(function() ticks = ticks+1 end, "", 1)
  assert(calc(3.5) == 11.875)
  debug.sethook()
  assert(ticks > 0 and b.stats().executed == n)
  jit.off()
  assert(calc(3.5) == 11.875 and b.stats().executed == n)
  jit.on()
  assert(calc(3.5) == 11.875 and b.stats().executed > n)
end)

b.off()
jit.flush()
print("1.." .. count)
