-- Milestone 3 Conformance & Stress Test:
-- Polymorphic Inline Caches (PICs) + Adaptive Heterogeneous Table Lookups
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

-- 1. Polymorphic method dispatch across 1..40 distinct classes (> SJPIC_MAX=32)
do
  local function run_n_classes(ncls, iters)
    local classes = {}
    for c = 1, ncls do
      local mt = {}
      mt.__index = mt
      -- Distinct prototype per class via loadstring
      mt.step = assert(loadstring(string.format([[
        return function(self, x)
          self.v = self.v + x * %d + %d
          return self.v
        end
      ]], c, c % 7)))()
      classes[c] = mt
    end
    local objs = {}
    for i = 1, ncls * 4 do
      local c = ((i - 1) % ncls) + 1
      local o = { v = i }
      -- Heterogeneous extra fields
      o["f_" .. (i % 11)] = i
      setmetatable(o, classes[c])
      objs[i] = o
    end
    local sum = 0
    for it = 1, iters do
      for i = 1, #objs do
        sum = sum + objs[i]:step(0.5)
      end
    end
    return sum
  end

  local function expected_n_classes(ncls, iters)
    local total = 0
    for i = 1, ncls * 4 do
      local c = ((i - 1) % ncls) + 1
      local inc = 0.5 * c + (c % 7)
      -- sum_{it=1..iters} (i + it * inc) = iters * i + inc * iters * (iters + 1) / 2
      total = total + iters * i + inc * iters * (iters + 1) / 2
    end
    return total
  end

  -- Check exact deterministic values for 1 (mono), 2 (bi), 3 (PIC promote), 18 (PIC), 40 (>SJPIC_MAX)
  for _, ncls in ipairs({ 1, 2, 3, 18, 40 }) do
    local got = run_n_classes(ncls, 80)
    local exp = expected_n_classes(ncls, 80)
    assert(got == exp, string.format("ncls=%d got=%s exp=%s", ncls, tostring(got), tostring(exp)))
  end
end

-- 2. PROTO_CLC_POLY (kind=2 PIC): many closures created from multiple prototypes
do
  local factories = {}
  for k = 1, 10 do
    factories[k] = assert(loadstring(string.format([[
      return function(bias)
        return function(x) return x * %d + bias end
      end
    ]], k)))()
  end
  local fns = {}
  for i = 1, 80 do
    fns[i] = factories[(i % 10) + 1](i)
  end
  local s = 0
  for rep = 1, 80 do
    for i = 1, #fns do
      s = s + fns[i](rep)
    end
  end
  -- Closed-form check: sum_{rep=1..80} sum_{i=1..80} (rep * ((i%10)+1) + i)
  local expected = 0
  for rep = 1, 80 do
    for i = 1, 80 do
      expected = expected + rep * ((i % 10) + 1) + i
    end
  end
  assert(s == expected, string.format("POLY closure mismatch: %d vs %d", s, expected))
end

-- 3. Mixed Lua + C/builtin functions + tail calls at polymorphic call sites
do
  local funcs = {
    function(x) return x + 1 end,
    function(x) return x + 2 end,
    function(x) return x + 3 end,
    function(x) return x + 4 end,
    math.abs,
    function(x) return x + 5 end,
    math.floor,
    function(x) return x + 6 end,
  }
  local function dispatch_tail(f, x)
    return f(x)
  end
  local s1, s2 = 0, 0
  for rep = 1, 100 do
    for i = 1, #funcs do
      local x = (i == 5) and -rep or (rep + 0.25)
      s1 = s1 + funcs[i](x)
      s2 = s2 + dispatch_tail(funcs[i], x)
    end
  end
  assert(s1 == s2 and s1 > 0, "Mixed Lua+C / tailcall mismatch")
end

-- 4. Exceptions thrown inside PIC-dispatched target (pcall unwind safety)
do
  local handlers = {}
  for k = 1, 8 do
    handlers[k] = assert(loadstring(string.format([[
      return function(x)
        if x == 77 and %d == 5 then error("boom_5") end
        return x + %d
      end
    ]], k, k)))()
  end
  local caught = 0
  local total = 0
  for rep = 1, 120 do
    for k = 1, 8 do
      local ok, res = pcall(handlers[k], rep)
      if ok then
        total = total + res
      else
        assert(tostring(res):find("boom_5", 1, true))
        caught = caught + 1
      end
    end
  end
  assert(caught == 1, "Expected exactly 1 caught error, got " .. caught)
  assert(total > 0)
end

-- 5. Heterogeneous table layouts (HREFK -> HREF) for loads, stores, missing keys, metatables
do
  local base_mt = { __index = { fallback_val = 42 } }
  local tabs = {}
  for i = 1, 200 do
    local t = { id = i, score = i * 2 }
    -- Vary key count & hash size across 0..20 extra keys (hmask = 1, 3, 7, 15, 31)
    for e = 1, (i % 19) do
      t["k_" .. e .. "_" .. (i % 5)] = e
    end
    if (i % 2) == 0 then t.tag_a = true end
    if (i % 3) == 0 then t.tag_b = true end
    if (i % 5) == 0 then t.bonus = 10 end
    setmetatable(t, base_mt)
    tabs[i] = t
  end
  local sum = 0
  for rep = 1, 80 do
    for i = 1, #tabs do
      local t = tabs[i]
      t.score = t.score + 1
      local v = t.score + (t.tag_a and 1 or 0) + (t.tag_b and 2 or 0) + (t.bonus or t.fallback_val)
      sum = sum + v
    end
  end
  -- Verify against exact values
  local check = 0
  for i = 1, #tabs do
    assert(tabs[i].score == i * 2 + 80)
    check = check + tabs[i].score
  end
  assert(sum > 0 and check == 200 * 80 + 200 * 201)
end

-- 6. Interaction between PIC Hubs (M3) + Selective Cold-Trace Eviction (M2) + GC!
do
  if jit_on then
    jit.flush()
    jit.opt.start("maxtrace=120", "sizemcode=64", "maxmcode=256", "hotloop=15", "hotexit=4")
  end
  local retained = {}
  local grand = 0
  for wave = 1, 12 do
    -- Build a fresh 10-class polymorphic hub each wave (forces PIC creation + eviction!)
    local cls = {}
    for c = 1, 10 do
      local mt = {}
      mt.__index = mt
      mt.run = assert(loadstring(string.format(
        "return function(s, v) s.x = s.x + v + %d; return s.x end", wave * 10 + c)))()
      cls[c] = mt
      retained[#retained + 1] = mt
    end
    local objs = {}
    for i = 1, 20 do
      objs[i] = setmetatable({ x = i }, cls[((i - 1) % 10) + 1])
    end
    local runner = assert(loadstring([[
      return function(objs)
        local s = 0
        for r = 1, 30 do
          for i = 1, #objs do
            s = s + objs[i]:run(1)
          end
        end
        return s
      end
    ]]))()
    retained[#retained + 1] = runner
    grand = grand + runner(objs)
    collectgarbage("step", 15)
  end
  collectgarbage("collect")
  assert(grand > 0 and #retained > 100)
  if jit_on then
    jit.opt.start("maxtrace=1000", "sizemcode=64", "maxmcode=2048", "hotloop=56", "hotexit=10")
    jit.flush()
  end
end

-- 7. Regression for STARVEJIT-3B + siblings:
--    Wide child traces (topslot > parent->topslot) attached to SJPIC hubs
--    (kind=2 PROTO_CLC_POLY & kind=1 monomorphic) failing asm_stack_check in
--    fresh coroutines must NEVER clobber parent->snap[exitno].sj_pic_reg, and
--    bimorphic hubs must NOT close prematurely when an already-installed child
--    exits via its head stack check. Also exercises root asm_calldepth_check.
do
  local box = { k = 1 }

  local function make_wide_pic_fn(k, poly)
    local lines = {}
    if poly then
      lines[#lines+1] = "return function(bias)"
      lines[#lines+1] = "  return function(x, a1, a2)"
    else
      lines[#lines+1] = "return function(x, a1, a2)"
    end
    -- 90 locals + string.gsub stitch -> final snapshot topslot ~118 >> parent_top (~19)
    for i = 1, 90 do
      lines[#lines+1] = string.format("    local v%d = %s + %d",
        i, (i == 1) and "(x + a1[1] + a2[1])" or "v1", i + k)
    end
    lines[#lines+1] = "    local kk = string.gsub('a', 'a', 'b')"
    if poly then
      lines[#lines+1] = "    return v1 + v90 + bias + (kk and 1 or 0)"
      lines[#lines+1] = "  end"
      lines[#lines+1] = "end"
      local fac = assert(loadstring(table.concat(lines, "\n")))()
      -- Create 4 closures so pt->flags >= PROTO_CLC_POLY (sj_pic_kind == 2)
      local fa, _b, _c, _d = fac(k), fac(k + 10), fac(k + 20), fac(k + 30)
      return fa
    else
      lines[#lines+1] = string.format("    return v1 + v90 + %d + (kk and 1 or 0)", k)
      lines[#lines+1] = "end"
      return assert(loadstring(table.concat(lines, "\n")))()
    end
  end

  local function run_3b_case(poly)
    local c1a, c1b, c1c, c1d
    if poly then
      local fac1 = assert(loadstring(
        "return function(b) return function(x, a1, a2) return x + a1[1] + a2[1] + b end end"))()
      c1a, c1b, c1c, c1d = fac1(1), fac1(2), fac1(3), fac1(4)
    else
      c1a = function(x, a1, a2) return x + a1[1] + a2[1] + 1 end
      c1b, c1c, c1d = c1a, c1a, c1a
    end

    local funcs = { c1a, c1b }
    for k = 2, 6 do
      funcs[#funcs + 1] = make_wide_pic_fn(k, poly)
    end

    local driver = assert(loadstring([[
      local box = ...
      return function(list, n, t1, t2)
        local s = 0
        for it = 1, n do
          for i = 1, #list do
            local x = (box.k == 2) and -it or (it + 0.5)
            s = s + list[i](x, t1, t2)
          end
        end
        return s
      end
    ]]))(box)

    local t1, t2 = { 1 }, { 2 }
    -- Warm up root trace on tiny c1a..c1d (small parent_top)
    driver({ c1a, c1b, c1c, c1d }, 60, t1, t2)
    -- Warm up active SJPIC hub on main stack (both prologue & loop body exits)
    local rotated = { funcs[3], funcs[4], funcs[5], funcs[6], funcs[7], c1a, c1b }
    local exp_rot2 = driver(rotated, 2, t1, t2)
    driver(funcs, 120, t1, t2)
    driver(rotated, 120, t1, t2)

    -- Run in 60 fresh coroutines so rotated[1] hits prologue SJPIC exit -> wide
    -- child asm_stack_check fails repeatedly (> hotexit) without corrupting sj_pic_reg!
    for co_i = 1, 60 do
      local co = coroutine.create(function()
        local p1, p2, p3, p4, p5, p6, p7, p8 = 1, 2, 3, 4, 5, 6, 7, 8
        return driver(rotated, 2, t1, t2) + p1 + p8
      end)
      local ok, res = coroutine.resume(co)
      assert(ok, "3B coroutine failed: " .. tostring(res))
      assert(res == exp_rot2 + 9,
        string.format("3B mismatch (poly=%s, co=%d): got=%s exp=%s",
          tostring(poly), co_i, tostring(res), tostring(exp_rot2 + 9)))
    end
  end

  -- 7a: kind=2 (PROTO_CLC_POLY, exact STARVEJIT-3B crash path)
  run_3b_case(true)
  -- 7b: kind=1 (monomorphic closures)
  run_3b_case(false)

  -- 7c: Bimorphic hub (curPic->stub == NULL) survival after repeated child stack-check exits
  do
    local fac1 = assert(loadstring(
      "return function(b) return function(x, a1, a2) return x + a1[1] + a2[1] + b end end"))()
    local c1a, c1b, c1c, c1d = fac1(1), fac1(2), fac1(3), fac1(4)
    local w2 = make_wide_pic_fn(2, true)
    local w3 = make_wide_pic_fn(3, true)
    local w4 = make_wide_pic_fn(4, true)
    local driver = assert(loadstring([[
      local box = ...
      return function(list, n, t1, t2)
        local s = 0
        for it = 1, n do
          for i = 1, #list do
            local x = (box.k == 2) and -it or (it + 0.5)
            s = s + list[i](x, t1, t2)
          end
        end
        return s
      end
    ]]))(box)
    local t1, t2 = { 1 }, { 2 }
    driver({ c1a, c1b, c1c, c1d }, 60, t1, t2)
    -- Only 1 side class (w2) -> bimorphic SJPIC (stub == NULL)
    local bi_list = { w2, c1a }
    local exp_bi = driver(bi_list, 2, t1, t2)
    driver(bi_list, 100, t1, t2)
    for co_i = 1, 50 do
      local co = coroutine.create(function() return driver(bi_list, 2, t1, t2) end)
      local ok, res = coroutine.resume(co)
      assert(ok and res == exp_bi, "bimorphic coroutine mismatch: " .. tostring(res))
    end
    -- Now promote bimorphic -> active PIC hub with w3, w4
    local poly_list = { w2, w3, w4, c1a }
    local exp_poly = driver(poly_list, 2, t1, t2)
    local got_poly = driver(poly_list, 100, t1, t2)
    assert(got_poly > exp_poly)
  end

  -- 7d: Root-trace asm_calldepth_check on snap[0] under deep call stack (sj_deep_active > 0)
  do
    local fns = {}
    for k = 1, 6 do
      fns[k] = assert(loadstring(string.format(
        "return function(x) return x + %d end", k)))()
    end
    local function poly_loop(n)
      local s = 0
      for i = 1, n do
        s = s + fns[((i - 1) % 6) + 1](i)
      end
      return s
    end
    -- Warm up at shallow depth first, then run at depth > 1200 (sj_deep_active > 0)
    local exp = poly_loop(120)
    local function descend(d)
      if d > 0 then return descend(d - 1) + 0 end
      return poly_loop(120)
    end
    assert(descend(1500) == exp, "deep calldepth PIC mismatch")
  end
end

print("CONFORMANCE_POLYMORPHIC_PIC_OK")
