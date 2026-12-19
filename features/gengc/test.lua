-- Brutal Generational / Minor GC Correctness Stress Tests
-- Tests write barriers (interpreter + JIT + C API), weak tables (k/v/kv),
-- __gc finalizers + resurrection, coroutines & open/closed upvalues,
-- JIT traces + trace exits during minor GC, cyclic old-gen reclamation,
-- string interning grow/shrink, and full Lua 5.1 collectgarbage API parity.

local function force_old()
  collectgarbage("collect")
end

-- Allocate enough short-lived garbage to trigger multiple minor GC cycles
-- (uses an escaping 1-slot ring so JIT allocation sinking cannot elide allocs).
local _churn_sink = {}
local function trigger_minor_gcs(rounds)
  rounds = rounds or 6
  local acc = 0
  for r = 1, rounds do
    for i = 1, 2000 do
      local t = { a = i, b = i + 1, c = "churn_" .. r .. "_" .. i }
      _churn_sink[1] = t
      acc = acc + t.a
    end
  end
  _churn_sink[1] = nil
  collectgarbage("step", 0)
  assert(acc > 0)
end

-- =========================================================================
-- 1. Old -> Young mutations: Tables (array, hash, newkey, TSETM, table.insert, rawset)
--    Exercises both interpreter (vm_x64.dasc) and JIT (IR_TBAR)
-- =========================================================================
do
  local old_arr = {}
  local old_hash = {}
  local old_mix = {}
  for i = 1, 200 do
    old_arr[i] = i
    old_hash["init_" .. i] = i
  end
  force_old()

  -- Store young objects into old tables in hot JIT-eligible loops
  for round = 1, 20 do
    for i = 1, 200 do
      -- Array store (BC_TSETV / IR_ASTORE + IR_TBAR)
      old_arr[i] = {
        id = i,
        round = round,
        tag = "arr_" .. round .. "_" .. i,
        nested = { deep = { val = round * 1000 + i } },
      }
      -- Hash store with existing string key (BC_TSETS / IR_HSTORE + IR_TBAR)
      old_hash["init_" .. i] = { v = i + round, s = "hs_" .. round .. "_" .. i }
      -- Hash store with brand new young key AND young value (lj_tab_newkey)
      old_mix["dyn_" .. round .. "_" .. i] = { k = i, r = round }
    end
    -- Also test table.insert and rawset into old tables
    local young_ins = { ins = round, s = "ins_" .. round }
    table.insert(old_arr, young_ins)
    rawset(old_hash, "raw_" .. round, { raw = round, txt = "rawtxt_" .. round })

    trigger_minor_gcs(2)

    -- Verify every young object stored into old tables survived!
    for i = 1, 200 do
      local a = old_arr[i]
      assert(a.id == i and a.round == round and a.tag == "arr_" .. round .. "_" .. i)
      assert(a.nested.deep.val == round * 1000 + i)
      local h = old_hash["init_" .. i]
      assert(h.v == i + round and h.s == "hs_" .. round .. "_" .. i)
      local m = old_mix["dyn_" .. round .. "_" .. i]
      assert(m.k == i and m.r == round)
    end
    assert(old_arr[#old_arr].ins == round and old_arr[#old_arr].s == "ins_" .. round)
    assert(old_hash["raw_" .. round].raw == round)
    assert(old_hash["raw_" .. round].txt == "rawtxt_" .. round)
  end

  -- Clear dynamic entries and verify full GC reclaims cleanly
  old_mix = {}
  force_old()
end

-- =========================================================================
-- 2. Old -> Young mutations: Closed Upvalues (BC_USETV, BC_USETS, JIT IR_OBAR,
--    debug.setupvalue, debug.upvaluejoin)
-- =========================================================================
do
  local function make_holder()
    local val = "initial"
    local str_val = "initial_str"
    local function set_val(v) val = v end
    local function get_val() return val end
    local function set_str(s) str_val = s end
    local function get_str() return str_val end
    return set_val, get_val, set_str, get_str
  end

  local setters, getters, ssetters, sgetters = {}, {}, {}, {}
  for i = 1, 50 do
    setters[i], getters[i], ssetters[i], sgetters[i] = make_holder()
  end
  force_old() -- Closures and their closed upvalues are now OLD (BLACK)!

  -- Mutate old closed upvalues repeatedly in a JIT-compiled loop (IR_OBAR)
  for round = 1, 30 do
    for i = 1, 50 do
      local young_t = { r = round, i = i, payload = "uv_" .. round .. "_" .. i }
      setters[i](young_t)
      ssetters[i]("s_uv_" .. round .. "_" .. i)
    end
    trigger_minor_gcs(2)
    for i = 1, 50 do
      local got = getters[i]()
      assert(got.r == round and got.i == i and got.payload == "uv_" .. round .. "_" .. i)
      assert(sgetters[i]() == "s_uv_" .. round .. "_" .. i)
    end
  end

  -- Test debug.setupvalue on old closure storing a brand new young table & string
  local fn_dbg = getters[1]
  force_old()
  debug.setupvalue(fn_dbg, 1, { dbg_ok = true, s = "dbg_young_" .. tostring(12345) })
  trigger_minor_gcs(4)
  local res_dbg = fn_dbg()
  assert(res_dbg.dbg_ok == true and res_dbg.s == "dbg_young_12345")

  -- Test debug.upvaluejoin: join OLD closure to a YOUNG open upvalue and YOUNG closed upvalue
  if debug.upvaluejoin then
    local old_fn1, old_fn2
    do
      local a, b = 1, 2
      old_fn1 = function() return a end
      old_fn2 = function() return b end
    end
    force_old()

    -- Join old_fn1 to a young CLOSED upvalue
    do
      local young_closed = { kind = "closed_join", s = "cj_" .. tostring(99) }
      local yfn = function() return young_closed end
      debug.upvaluejoin(old_fn1, 1, yfn, 1)
    end
    trigger_minor_gcs(4)
    assert(old_fn1().kind == "closed_join" and old_fn1().s == "cj_99")

    -- Join old_fn2 to a young OPEN upvalue (still on stack during minor GC, then closed!)
    do
      local young_open = { kind = "open_join_1" }
      local yfn = function() return young_open end
      debug.upvaluejoin(old_fn2, 1, yfn, 1)
      trigger_minor_gcs(3)
      assert(old_fn2().kind == "open_join_1")
      -- Mutate open upvalue to a brand new young table BEFORE closing!
      young_open = { kind = "open_join_2", txt = "oj2_" .. tostring(77) }
      trigger_minor_gcs(3)
      assert(old_fn2().kind == "open_join_2" and old_fn2().txt == "oj2_77")
    end -- young_open closes here via lj_gc_closeuv!
    trigger_minor_gcs(4)
    assert(old_fn2().kind == "open_join_2" and old_fn2().txt == "oj2_77")
  end
end

-- =========================================================================
-- 3. Old -> Young mutations: setmetatable (tab + udata) and setfenv (fn + thread)
-- =========================================================================
do
  local old_t = { x = 10 }
  local old_u = newproxy(true)
  local old_f = function() return secret_env_val end
  local old_co = coroutine.create(function() return 1 end)
  force_old()

  for round = 1, 15 do
    -- setmetatable on old table with young metatable
    local ymt_t = { __index = { magic = "mt_t_" .. round } }
    setmetatable(old_t, ymt_t)
    -- setmetatable on old userdata with young metatable (forward barrier!)
    local ymt_u = { __index = { magic = "mt_u_" .. round } }
    debug.setmetatable(old_u, ymt_u)
    -- setfenv on old function with young env table (forward barrier!)
    setfenv(old_f, { secret_env_val = "env_f_" .. round })
    -- setfenv on old coroutine with young env table
    debug.setfenv(old_co, { co_val = "env_co_" .. round })

    trigger_minor_gcs(2)

    assert(old_t.magic == "mt_t_" .. round)
    assert(old_u.magic == "mt_u_" .. round)
    assert(old_f() == "env_f_" .. round)
    assert(debug.getfenv(old_co).co_val == "env_co_" .. round)
  end
end

-- =========================================================================
-- 4. Weak Tables (__mode = "k", "v", "kv") + Dynamic Mode Transitions
-- =========================================================================
do
  -- 4a. Old weak-value table
  local wv = setmetatable({}, { __mode = "v" })
  local pin_old = { name = "pinned_old" }
  wv.old_live = pin_old
  wv.old_dead = { name = "old_dead" }
  force_old() -- wv is now in oldweak, old_live & old_dead promoted!

  -- Drop old_dead only after it was promoted to old
  local pin_young = { name = "pinned_young" }
  wv.young_live = pin_young
  wv.young_dead = { name = "young_dead_1" }
  wv[1] = { name = "young_dead_arr" }
  wv.young_str = "weak_val_str_" .. tostring(123456) -- strings are strong in Lua 5.1!

  trigger_minor_gcs(4)
  assert(wv.old_live == pin_old)
  assert(wv.young_live == pin_young)
  assert(wv.young_dead == nil, "dead young value not cleared from old weak-v table in minor GC")
  assert(wv[1] == nil, "dead young array value not cleared from old weak-v table in minor GC")
  assert(wv.young_str == "weak_val_str_123456", "string value wrongly cleared from weak-v table")

  -- Full GC must collect old_dead too
  collectgarbage("collect")
  assert(wv.old_dead == nil, "dead old value not cleared from weak-v table in major GC")
  assert(wv.old_live == pin_old and wv.young_live == pin_young)

  -- 4b. Old weak-key table
  local wk = setmetatable({}, { __mode = "k" })
  local old_k_live = { id = "old_k_live" }
  wk[old_k_live] = { v = "init" }
  force_old()

  -- Store young value under OLD live key (must survive minor GC!)
  wk[old_k_live] = { v = "young_val_for_old_key", s = "yv_" .. tostring(42) }
  local young_k_live = { id = "young_k_live" }
  wk[young_k_live] = { v = "young_val_for_young_key" }
  -- Dead young key
  wk[{ id = "dead_young_key" }] = { v = "dead_val" }
  -- String key (strings are strong in Lua 5.1!)
  local str_key = "weak_key_str_" .. tostring(654321)
  wk[str_key] = { v = "str_key_val" }

  trigger_minor_gcs(4)
  assert(wk[old_k_live] and wk[old_k_live].v == "young_val_for_old_key" and wk[old_k_live].s == "yv_42")
  assert(wk[young_k_live] and wk[young_k_live].v == "young_val_for_young_key")
  assert(wk[str_key] and wk[str_key].v == "str_key_val")
  local wk_count = 0
  for k, _ in pairs(wk) do wk_count = wk_count + 1 end
  assert(wk_count == 3, "dead young key not cleared from old weak-k table, count=" .. wk_count)

  -- 4c. Old weak-kv table
  local wkv = setmetatable({}, { __mode = "kv" })
  force_old()
  local kv_k = { k = 1 }
  local kv_v = { v = 1 }
  wkv[kv_k] = kv_v
  wkv[kv_k] = kv_v
  wkv[{ dead = 1 }] = kv_v
  wkv[kv_k] = kv_v
  wkv["k_str_" .. tostring(777)] = { dead_v = 1 }
  local live_k2 = { k = 2 }
  wkv[live_k2] = "v_str_" .. tostring(888)
  trigger_minor_gcs(4)
  assert(wkv[kv_k] == kv_v)
  assert(wkv[live_k2] == "v_str_888")
  local wkv_cnt = 0
  for _ in pairs(wkv) do wkv_cnt = wkv_cnt + 1 end
  assert(wkv_cnt == 2, "wkv count mismatch: " .. wkv_cnt)

  -- 4d. Dynamic weak mode transitions on OLD tables:
  -- (i) Old strong table -> becomes weak via setmetatable
  local dyn1 = {}
  force_old()
  setmetatable(dyn1, { __mode = "v" })
  dyn1.dead = { x = 1 }
  local pin_d1 = { x = 2 }
  dyn1.live = pin_d1
  trigger_minor_gcs(4)
  assert(dyn1.dead == nil and dyn1.live == pin_d1)

  -- (ii) Old strong table whose existing old metatable gets __mode = "v" later
  local dyn2_mt = {}
  local dyn2 = setmetatable({}, dyn2_mt)
  force_old()
  dyn2_mt.__mode = "v"
  dyn2.dead = { y = 1 }
  local pin_d2 = { y = 2 }
  dyn2.live = pin_d2
  trigger_minor_gcs(4)
  assert(dyn2.dead == nil and dyn2.live == pin_d2)

  -- (iii) Old weak table -> becomes strong (setmetatable nil) -> must keep young values!
  local dyn3 = setmetatable({}, { __mode = "v" })
  force_old()
  setmetatable(dyn3, nil)
  dyn3.kept = { z = "must_survive", s = "kept_" .. tostring(999) }
  trigger_minor_gcs(4)
  assert(dyn3.kept and dyn3.kept.z == "must_survive" and dyn3.kept.s == "kept_999")
  collectgarbage("collect")
  assert(dyn3.kept and dyn3.kept.z == "must_survive" and dyn3.kept.s == "kept_999")
end

-- =========================================================================
-- 5. __gc Finalizers + Resurrection (into old table AND old closed upvalue)
-- =========================================================================
do
  local fin_count = 0
  local resurrected_tab = {}
  local resurrected_uv = nil
  local function set_res_uv(x) resurrected_uv = x end
  local function get_res_uv() return resurrected_uv end
  force_old()

  -- 5a. Young userdata dying in minor GC runs __gc!
  for i = 1, 20 do
    local u = newproxy(true)
    local mt = getmetatable(u)
    mt.__gc = function(self)
      fin_count = fin_count + 1
    end
  end
  trigger_minor_gcs(4)
  assert(fin_count == 20, "expected 20 young __gc calls in minor GC, got " .. fin_count)

  -- 5b. Resurrection into an OLD table inside __gc (must run __gc ONLY ONCE!)
  local res1_calls = 0
  local weak_v_fin = setmetatable({}, { __mode = "v" })
  local weak_k_fin = setmetatable({}, { __mode = "k" })
  force_old()
  do
    local u = newproxy(true)
    local mt = getmetatable(u)
    mt.marker = "resurrected_into_table"
    mt.__gc = function(self)
      res1_calls = res1_calls + 1
      resurrected_tab.saved = self
      -- Also allocate young objects and mutate old table inside __gc!
      resurrected_tab.extra = { created_in_gc = true, s = "in_gc_" .. res1_calls }
    end
    weak_v_fin.u = u
    weak_k_fin[u] = "still_in_wk"
  end
  trigger_minor_gcs(4)
  assert(res1_calls == 1, "expected 1 __gc call, got " .. res1_calls)
  assert(resurrected_tab.saved ~= nil)
  assert(getmetatable(resurrected_tab.saved).marker == "resurrected_into_table")
  assert(resurrected_tab.extra.created_in_gc == true and resurrected_tab.extra.s == "in_gc_1")
  -- Finalized userdata is dropped from weak-value table, kept in weak-key table while resurrected!
  assert(weak_v_fin.u == nil, "finalized udata must be dropped from weak-v table")
  assert(weak_k_fin[resurrected_tab.saved] == "still_in_wk", "resurrected udata must stay in weak-k table")

  -- Must stay alive across more minor GCs AND full major GC, and NOT re-run __gc!
  trigger_minor_gcs(4)
  collectgarbage("collect")
  assert(res1_calls == 1)
  assert(getmetatable(resurrected_tab.saved).marker == "resurrected_into_table")
  assert(resurrected_tab.extra.s == "in_gc_1")

  -- Now drop resurrected udata -> must be freed WITHOUT calling __gc a second time!
  resurrected_tab.saved = nil
  trigger_minor_gcs(4)
  collectgarbage("collect")
  assert(res1_calls == 1, "__gc called twice on resurrected userdata!")

  -- 5c. Resurrection into an OLD closed upvalue inside __gc!
  local res2_calls = 0
  do
    local u = newproxy(true)
    local mt = getmetatable(u)
    mt.marker = "resurrected_into_uv"
    mt.__gc = function(self)
      res2_calls = res2_calls + 1
      set_res_uv(self)
    end
  end
  trigger_minor_gcs(4)
  assert(res2_calls == 1)
  assert(get_res_uv() ~= nil and getmetatable(get_res_uv()).marker == "resurrected_into_uv")
  trigger_minor_gcs(4)
  collectgarbage("collect")
  assert(res2_calls == 1 and getmetatable(get_res_uv()).marker == "resurrected_into_uv")
  set_res_uv(nil)
  collectgarbage("collect")
  assert(res2_calls == 1)

  -- 5d. Old userdata dying in major GC runs __gc!
  local old_fin_calls = 0
  local hold_old_u = newproxy(true)
  getmetatable(hold_old_u).__gc = function() old_fin_calls = old_fin_calls + 1 end
  force_old()
  hold_old_u = nil
  collectgarbage("collect")
  assert(old_fin_calls == 1, "old userdata __gc did not run on full collect")
end

-- =========================================================================
-- 6. Coroutines (lua_State) & Open/Closed Upvalues
-- =========================================================================
do
  -- 6a. Old suspended coroutine holding ONLY-reachable young values on its stack
  local co = coroutine.create(function()
    for round = 1, 15 do
      local only_on_co_stack = {
        round = round,
        msg = "co_local_" .. round,
        sub = { a = round * 7 },
      }
      coroutine.yield(round)
      assert(only_on_co_stack.round == round)
      assert(only_on_co_stack.msg == "co_local_" .. round)
      assert(only_on_co_stack.sub.a == round * 7)
    end
    return "co_done"
  end)
  force_old() -- co is now in oldthreads!

  for round = 1, 15 do
    local ok, r = coroutine.resume(co)
    assert(ok and r == round)
    trigger_minor_gcs(3)
  end
  local ok, done = coroutine.resume(co)
  assert(ok and done == "co_done")

  -- 6b. DEAD young coroutine whose OPEN upvalue is STILL held by an OLD closure!
  --     When minor sweep frees the dead coroutine, lj_state_free closes the live
  --     GRAY open upvalue via lj_gc_closeuv -> must turn BLACK and keep value alive!
  local old_closures = {}
  force_old()

  for iter = 1, 25 do
    do
      local dead_co = coroutine.create(function()
        local captured = { iter = iter, s = "from_dead_co_" .. iter }
        old_closures[iter] = {
          get = function() return captured end,
          set = function(v) captured = v end,
        }
        coroutine.yield()
      end)
      assert(coroutine.resume(dead_co))
      -- dead_co is now suspended with `captured` OPEN on dead_co's stack,
      -- and we drop all references to dead_co!
    end
    -- Trigger minor GCs so dead_co is swept while its upvalue is still referenced by old_closures[iter]!
    trigger_minor_gcs(3)
    local got = old_closures[iter].get()
    assert(got.iter == iter and got.s == "from_dead_co_" .. iter,
           "open upvalue from dead coroutine corrupted at iter " .. iter)

    -- Now overwrite that newly-closed upvalue with a brand new young table!
    old_closures[iter].set({ iter = iter + 1000, s = "after_close_" .. iter })
    trigger_minor_gcs(3)
    local got2 = old_closures[iter].get()
    assert(got2.iter == iter + 1000 and got2.s == "after_close_" .. iter,
           "barrier on upvalue closed by dead coroutine failed at iter " .. iter)
  end

  -- 6c. Open upvalues on mainthread captured by dead young closures (must be swept, no leak!)
  do
    local main_local = 42
    for i = 1, 5000 do
      local dead_fn = function() return main_local + i end
      assert(dead_fn() == 42 + i)
    end
    trigger_minor_gcs(3)
  end
end

-- =========================================================================
-- 7. JIT Traces (lj_gc_barriertrace) & Trace Exits on Minor GC
-- =========================================================================
do
  local old_sink = {}
  local old_uv_val = { v = 0 }
  local function jit_worker(n)
    local sum = 0
    for i = 1, n do
      -- Allocate young tables + strings inside hot JIT loop while writing
      -- into old table (IR_TBAR) and old closed upvalue (IR_OBAR)
      local tmp = { x = i, y = i * 2 }
      if i % 64 == 0 then
        old_sink[(i % 256) + 1] = { idx = i, nested = tmp }
        old_uv_val = { v = i }
      end
      sum = sum + tmp.x + old_uv_val.v
    end
    return sum
  end
  force_old() -- jit_worker proto & old_sink & old_uv_val are all OLD!

  -- Now compile root + side traces on old proto and force many minor GCs on trace!
  local s1 = jit_worker(20000)
  trigger_minor_gcs(3)
  old_uv_val = { v = 0 }
  local s2 = jit_worker(20000)
  assert(s1 == s2 and s1 > 0)
  assert(old_uv_val.v == 20000 - (20000 % 64))
  for k, v in pairs(old_sink) do
    assert(v.nested and v.nested.x == v.idx and v.nested.y == v.idx * 2)
  end
end

-- =========================================================================
-- 8. Cyclic Garbage Across Old/Young Generations & Automatic Major GC Fallback
-- =========================================================================
do
  -- 8a. Explicit major collection reclaims cross-generation cycles
  collectgarbage("collect")
  local base_kb = collectgarbage("count")
  do
    local cycles = {}
    for i = 1, 5000 do
      local a = { id = i }
      local b = { id = -i, ref = a }
      a.ref = b
      cycles[i] = a
    end
    -- Promote cycles to old via minor GC
    trigger_minor_gcs(3)
    -- Attach young cycle nodes to old cycle nodes!
    for i = 1, 5000 do
      local c = { young_link = cycles[i] }
      cycles[i].ref.young = c
    end
    trigger_minor_gcs(2)
  end -- All 5,000 old+young cycles are now unreachable!
  collectgarbage("collect")
  local after_kb = collectgarbage("count")
  assert(after_kb < base_kb + 128,
         string.format("cyclic garbage leaked: base=%.1f KB after=%.1f KB", base_kb, after_kb))

  -- 8b. Sustained old-generation cyclic garbage growth MUST trigger automatic Major GC fallback!
  collectgarbage("collect")
  local start_kb = collectgarbage("count")
  local peak_kb = start_kb
  -- Repeatedly promote cyclic garbage into old gen (via 1-round delay ring buffer),
  -- then drop it WITHOUT ever calling collectgarbage("collect")!
  local ring = {}
  for round = 1, 80 do
    local batch = {}
    for i = 1, 1500 do
      local a = { payload = "cyc_" .. round .. "_" .. i }
      local b = { ref = a }
      a.ref = b
      batch[i] = a
    end
    -- Keep batch alive across a minor GC so it promotes to OLD, then overwrite previous slot
    ring[(round % 3) + 1] = batch
    local kb = collectgarbage("count")
    if kb > peak_kb then peak_kb = kb end
  end
  ring = nil
  -- Total allocated across 80 rounds is >40 MB of promoted old cycles;
  -- automatic major GC must have bounded peak memory well below 25 MB!
  assert(peak_kb < start_kb + 25000,
         string.format("automatic major GC did not bound sustained old-gen cycle growth! peak=%.1f KB", peak_kb))
  collectgarbage("collect")
end

-- =========================================================================
-- 9. String Interning Grow / Shrink + Live Old & Young Strings Under Minor GC
-- =========================================================================
do
  local kept_old_strs = {}
  for i = 1, 1000 do
    kept_old_strs[i] = "permanent_str_" .. i .. "_xyz"
  end
  force_old()

  local kept_young_strs = {}
  for round = 1, 5 do
    -- Allocate 25,000 transient unique strings to force string table growth
    for i = 1, 25000 do
      local tmp = "transient_str_" .. round .. "_" .. i .. "_abcdef"
      if i <= 100 then
        kept_young_strs[i] = tmp
      end
    end
    trigger_minor_gcs(2)
    -- Verify old and kept young strings survived intact (including equality/interning!)
    for i = 1, 1000 do
      assert(kept_old_strs[i] == "permanent_str_" .. i .. "_xyz")
    end
    for i = 1, 100 do
      assert(kept_young_strs[i] == "transient_str_" .. round .. "_" .. i .. "_abcdef")
    end
  end
  collectgarbage("collect")
  for i = 1, 1000 do
    assert(kept_old_strs[i] == "permanent_str_" .. i .. "_xyz")
  end
end

-- =========================================================================
-- 10. Lua 5.1 collectgarbage API compatibility
-- =========================================================================
do
  local c1 = collectgarbage("count")
  assert(type(c1) == "number" and c1 > 0)

  collectgarbage("stop")
  local t_stopped = {}
  for i = 1, 2000 do t_stopped[i] = { i } end
  local c_stopped = collectgarbage("count")
  assert(c_stopped > c1)
  t_stopped = nil
  collectgarbage("restart")

  local old_pause = collectgarbage("setpause", 150)
  assert(type(old_pause) == "number")
  assert(collectgarbage("setpause", 200) == 150)

  local old_mul = collectgarbage("setstepmul", 300)
  assert(type(old_mul) == "number")
  assert(collectgarbage("setstepmul", 200) == 300)

  -- Aggressive setpause(0) + step stress
  collectgarbage("setpause", 0)
  collectgarbage("setstepmul", 1000)
  local acc = {}
  for i = 1, 300 do
    acc[i] = { k = i, s = "p0_" .. i }
    if i % 10 == 0 then
      local done = collectgarbage("step", 20)
      assert(type(done) == "boolean")
    end
  end
  for i = 1, 300 do
    assert(acc[i].k == i and acc[i].s == "p0_" .. i)
  end
  collectgarbage("setpause", 200)
  collectgarbage("setstepmul", 200)
  collectgarbage("collect")
end

print("CONFORMANCE_GC_GENERATIONAL_OK")
