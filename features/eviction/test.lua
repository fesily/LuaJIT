-- Milestone 2 Conformance & Stress Test: Selective Cold-Trace Aging / Eviction
-- Must pass in JIT ON, JIT OFF (-joff), source, and .luac modes.

local jit = rawget(_G, "starvejit") or rawget(_G, "jit")
if not jit then
  local ok, m = pcall(require, "starvejit")
  if ok then jit = m else
    ok, m = pcall(require, "jit")
    if ok then jit = m end
  end
end
local jit_on = (jit ~= nil) and jit.status()

local function make_cold_loop(id)
  local src = string.format([[
    return function(n)
      local s = %d
      for i = 1, n do
        if (i %% 5) == 0 then
          s = s + i * 2
        else
          s = s + i
        end
      end
      return s
    end
  ]], id)
  return assert(loadstring(src))()
end

local function make_hot_loop(id)
  local src = string.format([[
    return function(n)
      local s = %d
      for i = 1, n do
        s = s + (i * 3 - 1)
      end
      return s
    end
  ]], id)
  return assert(loadstring(src))()
end

-- 1. Core Scenario: 1,500 cold "startup/worldgen" traces + steady-state hot loops
--    under tight maxtrace=500 -> zero global flushes, zero hot-loop thrashing!
do
  local flushes = 0
  local hot_compiles = 0
  local hot_funcs = {}
  local hot_set = {}
  for i = 1, 16 do
    local f = make_hot_loop(i)
    hot_funcs[i] = f
    hot_set[f] = true
  end

  local cb
  if jit_on then
    jit.flush()
    jit.opt.start("maxtrace=500", "hotloop=20", "hotexit=5")
    cb = function(what, tr, func)
      if what == "flush" then
        flushes = flushes + 1
      elseif what == "stop" and hot_set[func] then
        hot_compiles = hot_compiles + 1
      end
    end
    jit.attach(cb, "trace")
  end

  -- Phase 1: 1,500 cold startup/worldgen traces (retained like loaded DST modules/prefabs!)
  local retained_cold = {}
  local cold_sum = 0
  for i = 1, 1500 do
    local f = make_cold_loop(i)
    retained_cold[i] = f
    cold_sum = cold_sum + f(60)
  end
  assert(cold_sum > 0)

  local function run_hot_tick(reps)
    local s = 0
    for rep = 1, reps do
      for i = 1, 16 do
        s = s + hot_funcs[i](100)
      end
    end
    return s
  end

  -- Phase 2: Warm up 16 steady-state hot loops
  local hot_sum = run_hot_tick(20)
  local compiles_after_warmup = hot_compiles

  -- Phase 3: Interleave steady-state hot loops with 800 more cold traces + GC
  for wave = 1, 16 do
    for c = 1, 50 do
      local f = make_cold_loop(2000 + wave * 100 + c)
      retained_cold[#retained_cold + 1] = f
      cold_sum = cold_sum + f(60)
    end
    hot_sum = hot_sum + run_hot_tick(15)
    collectgarbage("step", 20)
  end
  assert(#retained_cold == 2300)

  if jit_on then
    jit.attach(cb) -- detach
    assert(flushes == 0, "Expected 0 global flushes, got " .. flushes)
    assert(compiles_after_warmup >= 16,
      "Expected all 16 hot loops compiled, got " .. compiles_after_warmup)
    assert(hot_compiles == compiles_after_warmup,
      string.format("Hot loops thrashed! warmup=%d final=%d",
        compiles_after_warmup, hot_compiles))
  end
  assert(hot_sum > 0)
end

-- 2. Same-prototype multiple root traces (pt->trace chain splicing + GC)
do
  local function multi_loop(mode, n)
    local s = 0
    if mode == 1 then
      for i = 1, n do s = s + i end
    elseif mode == 2 then
      for i = 1, n do s = s + i * 2 end
    elseif mode == 3 then
      for i = 1, n do s = s + i * 3 end
    elseif mode == 4 then
      for i = 1, n do s = s + i * 4 end
    else
      for i = 1, n do s = s + i * 5 end
    end
    return s
  end

  -- Compile all 5 loops in the same GCproto
  for m = 1, 5 do
    assert(multi_loop(m, 80) > 0)
  end

  -- Keep modes 2 and 4 hot while churning cold traces + incremental GC
  for wave = 1, 12 do
    for c = 1, 40 do
      make_cold_loop(5000 + wave * 100 + c)(60)
    end
    for rep = 1, 10 do
      assert(multi_loop(2, 80) == 6480)
      assert(multi_loop(4, 80) == 12960)
    end
    collectgarbage("step", 5)
  end
  -- Re-run modes 1, 3, 5 (may have been evicted & unpatched -> must still compute exact results!)
  assert(multi_loop(1, 80) == 3240)
  assert(multi_loop(3, 80) == 9720)
  assert(multi_loop(5, 80) == 16200)
end

-- 3. Stitched traces (pcall / tostring NYI inside trace) + cross-trace links + GC
do
  local function helper_inner(n)
    local s = 0
    for i = 1, n do s = s + i end
    return s
  end
  local function stitched_outer(n)
    local s = 0
    for i = 1, n do
      local ok, v = pcall(helper_inner, 40)
      if ok then s = s + v end
    end
    return s
  end

  for rep = 1, 10 do
    assert(stitched_outer(30) == 30 * 820)
  end

  -- Churn cold traces + aggressive GC steps while executing stitched_outer
  for wave = 1, 10 do
    for c = 1, 60 do
      make_cold_loop(9000 + wave * 100 + c)(60)
    end
    assert(stitched_outer(30) == 30 * 820)
    collectgarbage("step", 10)
  end
  collectgarbage("collect")
  assert(stitched_outer(30) == 30 * 820)
end

-- 4. Tight maxmcode pressure (mcode area reclamation without global flush)
do
  local flushes = 0
  local cb
  local hot = make_hot_loop(42)
  if jit_on then
    jit.flush()
    jit.opt.start("maxtrace=1000", "sizemcode=64", "maxmcode=256", "hotloop=20", "hotexit=5")
    cb = function(what)
      if what == "flush" then flushes = flushes + 1 end
    end
    jit.attach(cb, "trace")
  end

  -- Warm up hot loop first
  for r = 1, 30 do assert(hot(100) == 15092) end

  -- Generate enough retained cold traces to exceed 256KB of mcode
  local retained_mc = {}
  for wave = 1, 15 do
    for c = 1, 40 do
      -- Bigger body to consume more mcode per trace
      local f = assert(loadstring(string.format([[
        return function(n)
          local a, b, c, d = %d, 1, 2, 3
          for i = 1, n do
            a = a + i; b = b + a %% 7; c = c + b %% 11; d = d + c %% 13
            if (i %% 3) == 0 then a = a + 1 else b = b + 2 end
          end
          return a + b + c + d
        end
      ]], wave * 100 + c)))()
      retained_mc[#retained_mc + 1] = f
      assert(f(60) > 0)
    end
    for r = 1, 10 do assert(hot(100) == 15092) end
  end
  assert(#retained_mc == 600)

  if jit_on then
    jit.attach(cb)
    -- Dead mcode areas should have been selectively reclaimed (0 global flushes)
    assert(flushes == 0, "Expected 0 global flushes under tight maxmcode, got " .. flushes)
    -- Restore defaults
    jit.opt.start("maxtrace=1000", "sizemcode=64", "maxmcode=2048", "hotloop=56", "hotexit=10")
  end
end

-- 5. Manual jit.flush(tr) mixed with eviction + tiny maxtrace fail-safe fallback
do
  if jit_on then
    jit.flush()
    jit.opt.start("maxtrace=16", "hotloop=10", "hotexit=3")
  end
  for i = 1, 80 do
    local f = make_cold_loop(12000 + i)
    assert(f(30) > 0)
    if jit_on and (i % 7) == 0 then
      jit.flush(1)
    end
    if (i % 5) == 0 then
      collectgarbage("step", 2)
    end
  end
  if jit_on then
    jit.opt.start("maxtrace=1000", "hotloop=56", "hotexit=10")
    jit.flush()
  end
end

print("CONFORMANCE_TRACE_EVICTION_OK")
