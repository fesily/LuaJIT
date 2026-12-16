/* ---- Public C Zone Hooks (called from DST C++ & Lua) -------------------- */

LUA_API void starvejit_profiler_set_static_range(uintptr_t base, size_t size)
{
  sj_platform_init();
  g_sjprof.ro_base = base;
  g_sjprof.ro_end = base + size;
  if (g_sjprof.exe_base == 0) {
    g_sjprof.exe_base = base;
    g_sjprof.exe_end = base + size;
  } else if (base + size > g_sjprof.exe_end) {
    g_sjprof.exe_end = base + size;
  }
}

LUA_API void starvejit_profiler_set_host_info(const char *proc_name, uintptr_t exe_base)
{
  sj_platform_init();
  if (proc_name && proc_name[0])
    snprintf(g_sjprof.proc_name, sizeof(g_sjprof.proc_name), "%s", proc_name);
  if (exe_base) {
    g_sjprof.exe_base = exe_base;
    if (g_sjprof.ro_end > exe_base && g_sjprof.ro_end > g_sjprof.exe_end)
      g_sjprof.exe_end = g_sjprof.ro_end;
  }
}

LUA_API void starvejit_profiler_lua_enter(lua_State *L)
{
  UNUSED(L);
  sj_inc_rlx(&g_sjprof.lua_depth);
}

LUA_API void starvejit_profiler_lua_leave(lua_State *L)
{
  UNUSED(L);
  int32_t d = __atomic_sub_fetch(&g_sjprof.lua_depth, 1, __ATOMIC_RELAXED);
  if (d < 0) __atomic_store_n(&g_sjprof.lua_depth, 0, __ATOMIC_RELAXED);
}

/* Optional, diagnostic-only network phase observer. Only the engine's
   main thread, outside Lua, can run it. Never enter Lua with in_hook held:
   host calls from the observer can emit their own nested profiler zones. */
static void sj_observe_network(int entering)
{
  lua_State *L;
  if (g_sjprof.network_observer <= 0 || g_sjprof.observing_network ||
      !sj_load_acq(&g_sjprof.active) || !g_sjprof.g) return;
  L = mainthread(g_sjprof.g);
  if (L->cframe || L->status || !lua_checkstack(L, 2)) {
    g_sjprof.observer_errors++;
    return;
  }
  g_sjprof.observing_network = 1;
  lua_rawgeti(L, LUA_REGISTRYINDEX, g_sjprof.network_observer);
  lua_pushboolean(L, entering);
  if (lua_pcall(L, 1, 0, 0) != 0) {
    lua_pop(L, 1);
    g_sjprof.observer_errors++;
  }
  g_sjprof.observing_network = 0;
}

LUA_API void starvejit_profiler_zone_push(const char *name, const char *file,
                                          int line, uint8_t cat)
{
  UNUSED(file);
  UNUSED(line);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_active_flag))) return;
  /* Automatic frames use the engine's paired zone hooks even if the
     caller disabled recording individual zones. */
  SJProfThread *th = sj_prof_get_thread();
  if (LJ_UNLIKELY(!th || (!g_sjprof.opt_zones && !th->is_main))) return;

  sj_inc_seq(&th->in_hook);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  sj_thread_prepare_session(th, g_sjprof.session_gen);

  if (th->depth >= SJ_PROF_MAX_DEPTH) {
    th->overflow++;
    sj_dec_seq(&th->in_hook);
    return;
  }

  uint32_t name_id = sj_str_intern_cstr(th, name ? name : "(null)");
  SJProfStackFrame *f = &th->stack[th->depth];
  f->name_id = name_id;
  f->cat = cat;
  f->is_lua_update = (th->is_main &&
                      (name_id == g_sjprof.lua_update_id ||
                       name_id == g_sjprof.lua_wall_update_id ||
                       name_id == g_sjprof.lua_post_phys_id)) ? 1 : 0;
  /* Snapshot frame baseline at depth-0 frame_zone entry so pre-frame or
     inter-frame work (e.g. console commands) never leaks into this frame's
     lua/gc/jit/compile counters. */
  if (th->is_main && th->depth == 0 && name_id == g_sjprof.frame_zone_id &&
      g_sjprof.frame_zone_id != 0) {
    g_sjprof.prev_frame_lua_ns = g_sjprof.cum_lua_wall_ns;
    g_sjprof.prev_frame_gc_ns = g_sjprof.gc_total_wall_ns;
    g_sjprof.prev_frame_jit_ns = g_sjprof.jit_compile_wall_ns;
    g_sjprof.prev_frame_alloc_bytes = g_sjprof.alloc_total_bytes;
    g_sjprof.prev_frame_rec_abort_ns = g_sjprof.jit_rec_abort_wall_ns;
    g_sjprof.prev_frame_rec_work_ns = g_sjprof.jit_rec_ok_work_ns + g_sjprof.jit_rec_abort_work_ns;
    g_sjprof.prev_frame_compiles = g_sjprof.jit_compiles;
    g_sjprof.prev_frame_aborts = g_sjprof.jit_aborts;
    g_sjprof.prev_frame_flushes = g_sjprof.jit_flushes;
    g_sjprof.prev_frame_evicts = g_sjprof.jit_evicts;
    g_sjprof.prev_frame_texits = g_sjprof.jit_total_exits;
  }
  f->measure_cpu = (!sj_prof_cpu_is_coarse() ||
                    (th->is_main && th->depth == 0 &&
                     g_sjprof.frame_zone_id != 0 && name_id == g_sjprof.frame_zone_id)) ? 1 : 0;
  f->start_wall_ns = sj_wall_ns();
  f->start_cpu_ns = f->measure_cpu ? sj_prof_thread_cpu_ns() : 0;
  f->child_wall_ns = 0;
  f->child_cpu_ns = 0;
  th->depth++;
  sj_thread_update_snap(th);

  int observe = th->is_main && th->depth == 2 && g_sjprof.network_zone_id &&
                name_id == g_sjprof.network_zone_id;
  sj_dec_seq(&th->in_hook);
  if (observe) sj_observe_network(1);
}

LUA_API void starvejit_profiler_zone_pop(void)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_active_flag))) return;
  /* Automatic frames use the engine's paired zone hooks even if the
     caller disabled recording individual zones. */
  SJProfThread *th = sj_prof_get_thread();
  if (LJ_UNLIKELY(!th || (!g_sjprof.opt_zones && !th->is_main))) return;

  sj_inc_seq(&th->in_hook);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  if (th->session_gen != g_sjprof.session_gen) {
    sj_dec_seq(&th->in_hook);
    return;
  }
  if (th->overflow > 0) {
    th->overflow--;
    sj_dec_seq(&th->in_hook);
    return;
  }
  if (th->depth <= 0) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  uint64_t end_wall = sj_wall_ns();
  th->depth--;
  SJProfStackFrame f = th->stack[th->depth];
  uint64_t end_cpu = f.measure_cpu ? sj_prof_thread_cpu_ns() : 0;
  sj_thread_update_snap(th);

  uint64_t dur_wall = (end_wall >= f.start_wall_ns) ? (end_wall - f.start_wall_ns) : 0;
  uint64_t dur_cpu  = (end_cpu  >= f.start_cpu_ns)  ? (end_cpu  - f.start_cpu_ns)  : 0;
  uint64_t self_wall = (dur_wall >= f.child_wall_ns) ? (dur_wall - f.child_wall_ns) : 0;
  uint64_t self_cpu  = (dur_cpu  >= f.child_cpu_ns)  ? (dur_cpu  - f.child_cpu_ns)  : 0;

  int is_rec = 0;
  int gc_active_nest = (th->is_main && g_sjprof.gc_nest > 0) ? g_sjprof.gc_nest : 0;
  int attributed_to_gc = 0;
  if (gc_active_nest > 0 && gc_active_nest <= SJ_PROF_MAX_GC_NEST &&
      th->depth == g_sjprof.gc_base_depth[gc_active_nest - 1]) {
    g_sjprof.gc_child_wall_ns[gc_active_nest - 1] += dur_wall;
    g_sjprof.gc_child_cpu_ns[gc_active_nest - 1]  += dur_cpu;
    attributed_to_gc = 1;
  }
  if (th->depth > 0) {
    int d;
    if (!attributed_to_gc) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    for (d = th->depth - 1; d >= 0; d--) {
      if (th->stack[d].name_id == f.name_id) { is_rec = 1; break; }
    }
  }

  if (g_sjprof.opt_zones)
    sj_thread_record_zstat(th, f.name_id, f.cat, dur_wall, self_wall, dur_cpu, self_cpu, is_rec);

  if (g_sjprof.opt_zones && dur_wall >= g_sjprof.opt_min_zone_ns) {
    SJProfEvent ev;
    ev.ts_ns = (f.start_wall_ns >= g_sjprof.start_wall_ns)
                 ? (f.start_wall_ns - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = dur_wall;
    ev.cpu_ns = dur_cpu;
    ev.name_id = f.name_id;
    ev.arg_id = 0;
    ev.aux = 0;
    ev.depth = (uint16_t)(th->depth + gc_active_nest +
                          ((th->is_main && g_sjprof.jit_rec_active) ? 1 : 0));
    ev.kind = SJ_PROF_EV_ZONE;
    ev.cat = f.cat;
    sj_thread_emit_event(th, &ev);
  }

  if (th->is_main) {
    if (f.is_lua_update)
      g_sjprof.cum_lua_wall_ns += dur_wall;
    if (th->depth == 0 && f.name_id == g_sjprof.frame_zone_id && g_sjprof.frame_zone_id != 0)
      sj_record_frame_snapshot(end_wall, dur_wall, dur_cpu);
  }

  int observe = th->is_main && th->depth == 1 && g_sjprof.network_zone_id &&
                f.name_id == g_sjprof.network_zone_id;
  sj_dec_seq(&th->in_hook);
  if (observe) sj_observe_network(0);
}

/* ---- Helper: Format source location without Lua allocations ------------- */

static const char *sj_find_path_segment(const char *s, const char *seg)
{
  const char *p = s;
  size_t seg_len = strlen(seg);
  while ((p = strstr(p, seg)) != NULL) {
    if (p == s || p[-1] == '/' || p[-1] == '\\')
      return p;
    p += seg_len;
  }
  return NULL;
}

static void sj_format_proto_loc(GCproto *pt, BCLine line, char *buf, size_t sz)
{
  if (!pt) {
    snprintf(buf, sz, "<unknown>");
    return;
  }
  GCstr *cn = proto_chunkname(pt);
  const char *s = strdata(cn);
  size_t len = cn->len;

  if (pt->firstline == ~(BCLine)0) {
    snprintf(buf, sz, "[builtin:%.*s]", (int)(len < 60 ? len : 60), s);
    return;
  }
  int is_path = 0;
  if (*s == '@' || *s == '=') {
    s++;
    len--;
    is_path = 1;
  } else if (len >= 4 && memcmp(s + len - 4, ".lua", 4) == 0 &&
             memchr(s, '\n', len) == NULL && memchr(s, '\r', len) == NULL) {
    /* DST's kleiloadlua passes filenames without leading '@' (e.g. "scripts/update.lua"
       or full mod paths >120 chars). */
    is_path = 1;
  }
  if (is_path) {
    /* Keep compact DST-friendly relative tail: check mods/ BEFORE scripts/
       at path-segment boundaries so .../mods/workshop-123/scripts/components/foo.lua
       preserves its mod prefix without false-matching my_mods/ or my_scripts/. */
    const char *sub = sj_find_path_segment(s, "mods/");
    if (!sub) sub = sj_find_path_segment(s, "mods\\");
    if (!sub) sub = sj_find_path_segment(s, "scripts/");
    if (!sub) sub = sj_find_path_segment(s, "scripts\\");
    if (sub) {
      s = sub;
      len = strlen(s);
    } else if (len > 64) {
      s += len - 64;
      len = 64;
    }
    snprintf(buf, sz, "%.*s:%d", (int)len, s, (int)(line >= 0 ? line : pt->firstline));
  } else {
    size_t i;
    for (i = 0; i < len && i < 36; i++)
      if ((unsigned char)s[i] < ' ') break;
    snprintf(buf, sz, "[str \"%.*s\"]:%d", (int)i, s,
             (int)(line >= 0 ? line : pt->firstline));
  }
}

/* ---- VM Internal Hooks: GC ---------------------------------------------- */

uint64_t sj_prof_gc_begin(global_State *g, int kind)
{
  UNUSED(kind);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return 0;
  if (g != g_sjprof.g) return 0;
  int lvl = g_sjprof.gc_nest;
  if (lvl >= 0 && lvl < SJ_PROF_MAX_GC_NEST) {
    g_sjprof.gc_base_depth[lvl] = g_sjprof.main_thread ? g_sjprof.main_thread->depth : 0;
    g_sjprof.gc_child_wall_ns[lvl] = 0;
    g_sjprof.gc_child_cpu_ns[lvl] = 0;
  }
  g_sjprof.gc_nest++;
  return sj_wall_ns();
}

static void sj_prof_gc_end_impl(global_State *g, int kind,
                                uint64_t t0_wall, uint64_t t0_cpu,
                                size_t bytes_before,
                                const SJProfMinorGCStats *mstats)
{
  if (t0_wall == 0) return;
  if (g != g_sjprof.g) return;
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_vm_flag) || !sj_load_acq(&g_sjprof.active))) {
    if (g_sjprof.gc_nest > 0) g_sjprof.gc_nest--;
    return;
  }

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  size_t bytes_after = (size_t)g->gc.total;
  uint64_t freed = (bytes_before > bytes_after) ? (uint64_t)(bytes_before - bytes_after) : 0;

  if (g_sjprof.gc_nest > 0) g_sjprof.gc_nest--;
  int lvl = g_sjprof.gc_nest;
  uint64_t child_w = 0, child_c = 0;
  if (lvl >= 0 && lvl < SJ_PROF_MAX_GC_NEST) {
    child_w = g_sjprof.gc_child_wall_ns[lvl];
    child_c = g_sjprof.gc_child_cpu_ns[lvl];
    g_sjprof.gc_child_wall_ns[lvl] = 0;
    g_sjprof.gc_child_cpu_ns[lvl] = 0;
  }
  uint64_t self_wall = (dur_wall >= child_w) ? (dur_wall - child_w) : 0;
  uint64_t self_cpu  = (dur_cpu  >= child_c) ? (dur_cpu  - child_c) : 0;
  if (lvl == 0) {
    g_sjprof.gc_total_wall_ns += dur_wall;
    if (g_sjprof.jit_rec_active) {
      g_sjprof.jit_rec_gc_wall_ns += dur_wall;
      g_sjprof.jit_rec_gc_cpu_ns  += dur_cpu;
    }
    if (g_sjprof.jit_rec_sess_active) {
      g_sjprof.jit_rec_sess_gc_wall_ns += dur_wall;
    }
  } else if (lvl - 1 < SJ_PROF_MAX_GC_NEST) {
    g_sjprof.gc_child_wall_ns[lvl - 1] += dur_wall;
    g_sjprof.gc_child_cpu_ns[lvl - 1]  += dur_cpu;
  }

  if (bytes_before > g_sjprof.gc_peak_bytes)
    g_sjprof.gc_peak_bytes = bytes_before;
  if (bytes_after > g_sjprof.gc_peak_bytes)
    g_sjprof.gc_peak_bytes = bytes_after;

  const char *zname = "GC:step";
  switch (kind) {
  case SJ_PROF_GC_MINOR:
    zname = "GC:minor";
    g_sjprof.gc_minor_count++;
    g_sjprof.gc_minor_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_minor_max_ns) g_sjprof.gc_minor_max_ns = dur_wall;
    g_sjprof.gc_minor_freed += freed;
    if (mstats) {
      g_sjprof.gc_minor_nursery_scanned += mstats->nursery_scanned;
      g_sjprof.gc_minor_remset_scanned += mstats->remset_scanned;
      g_sjprof.gc_minor_remset_bytes += mstats->remset_bytes;
      g_sjprof.gc_minor_oldweak_scanned += mstats->oldweak_scanned;
      g_sjprof.gc_minor_oldthreads_scanned += mstats->oldthreads_scanned;
      g_sjprof.gc_minor_str_dirty_buckets += mstats->str_dirty_buckets;
      g_sjprof.gc_minor_promoted_bytes += mstats->promoted_bytes;
      g_sjprof.gc_minor_promoted_objs += mstats->promoted_objs;
      g_sjprof.gc_minor_freed_bytes += (mstats->freed_bytes > freed) ? mstats->freed_bytes : freed;
      g_sjprof.gc_minor_freed_objs += mstats->freed_objs;
    } else {
      g_sjprof.gc_minor_freed_bytes += freed;
    }
    break;
  case SJ_PROF_GC_ATOMIC:
    zname = "GC:atomic";
    g_sjprof.gc_atomic_count++;
    g_sjprof.gc_atomic_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_atomic_max_ns) g_sjprof.gc_atomic_max_ns = dur_wall;
    break;
  case SJ_PROF_GC_FULL:
    zname = "GC:full";
    g_sjprof.gc_full_count++;
    g_sjprof.gc_full_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_full_max_ns) g_sjprof.gc_full_max_ns = dur_wall;
    break;
  case SJ_PROF_GC_MAJOR_STEP:
  default:
    zname = "GC:major_step";
    g_sjprof.gc_major_step_count++;
    g_sjprof.gc_major_step_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_major_step_max_ns) g_sjprof.gc_major_step_max_ns = dur_wall;
    break;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint32_t name_id = sj_str_intern_cstr(th, zname);
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_GC, dur_wall, self_wall, dur_cpu, self_cpu, 0);
    if (g_sjprof.gc_nest == 0 && th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    if (dur_wall >= g_sjprof.opt_min_zone_ns) {
      SJProfEvent ev;
      ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = dur_wall;
      ev.cpu_ns = dur_cpu;
      ev.name_id = name_id;
      ev.arg_id = 0;
      if (kind == SJ_PROF_GC_MINOR && mstats && dur_wall >= 200000ULL) {
        char det[160];
        snprintf(det, sizeof(det),
                 "nursery=%llu remset=%llu(%lluKB) prom=%lluKB freed=%lluKB",
                 (unsigned long long)mstats->nursery_scanned,
                 (unsigned long long)mstats->remset_scanned,
                 (unsigned long long)(mstats->remset_bytes >> 10),
                 (unsigned long long)(mstats->promoted_bytes >> 10),
                 (unsigned long long)(freed >> 10));
        ev.arg_id = sj_str_intern_th(th, det, strlen(det));
      }
      ev.aux = (uint32_t)(freed >> 10);  /* Freed KB */
      ev.depth = (uint16_t)(th->depth + g_sjprof.gc_nest + (g_sjprof.jit_rec_active ? 1 : 0));
      ev.kind = SJ_PROF_EV_ZONE;
      ev.cat = SJ_PROF_CAT_VM_GC;
      sj_thread_emit_event(th, &ev);
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_gc_end(global_State *g, int kind, uint64_t t0_wall, uint64_t t0_cpu,
                    size_t bytes_before)
{
  sj_prof_gc_end_impl(g, kind, t0_wall, t0_cpu, bytes_before, NULL);
}

void sj_prof_gc_minor_end(global_State *g, uint64_t t0_wall, uint64_t t0_cpu,
                          size_t bytes_before, const SJProfMinorGCStats *mstats)
{
  sj_prof_gc_end_impl(g, SJ_PROF_GC_MINOR, t0_wall, t0_cpu, bytes_before, mstats);
}

/* Safe frame function check: verifies LJ_FR2 tag before dereferencing frame_gc. */
static inline int sj_frame_is_func(lua_State *L, cTValue *frame)
{
#if LJ_FR2
  if (!tvisfunc(frame - 1)) return 0;
#endif
  GCobj *fo = frame_gc(frame);
  return (fo != NULL && fo != obj2gco(L) && fo->gch.gct == ~LJ_TFUNC);
}

/* ---- VM Internal Hooks: JIT --------------------------------------------- */

#if LJ_HASJIT

static inline uint16_t sj_trace_gen(uint32_t traceno)
{
  return (g_sjprof.trace_meta && traceno < SJ_PROF_MAX_TRACES)
           ? g_sjprof.trace_meta[traceno].gen : 0u;
}

static uint32_t sj_hash_ptr32(uintptr_t v)
{
  uint64_t x = (uint64_t)v;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  uint32_t h = (uint32_t)(x ^ (x >> 32));
  return h ? h : 1u;
}

static SJProfTExitEntry *sj_texit_find(uint32_t traceno, uint32_t exitno,
                                       uint16_t gen, int create, int *is_new)
{
  if (is_new) *is_new = 0;
  if (!g_sjprof.texits) return NULL;
  uint32_t mask = SJ_PROF_TEXIT_SLOTS - 1u;
  uint32_t slot = ((traceno * 2654435761u) ^ (exitno * 2246822519u) ^
                   ((uint32_t)gen * 3266489917u)) & mask;
  uint32_t i;
  for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
    SJProfTExitEntry *te = &g_sjprof.texits[(slot + i) & mask];
    if (te->count == 0 && te->abort_count == 0) {
      if (!create) return NULL;
      memset(te, 0, sizeof(*te));
      te->traceno = traceno;
      te->exitno = exitno;
      te->gen = gen;
      if (is_new) *is_new = 1;
      return te;
    }
    if (te->traceno == traceno && te->exitno == exitno && te->gen == gen)
      return te;
  }
  return NULL;
}

static void sj_texit_record_key(SJProfTExitEntry *te, uintptr_t key)
{
  if (!te || key == 0) return;
  uint32_t kh = sj_hash_ptr32(key);
  if (!te->key_overflow) {
    uint32_t n = te->distinct_keys < 16u ? (uint32_t)te->distinct_keys : 16u;
    uint32_t i;
    for (i = 0; i < n; i++) {
      if (te->key_slots[i] == kh) return;
    }
    if (n < 16u) {
      te->key_slots[n] = kh;
      te->distinct_keys++;
      uint32_t bit = kh & 255u;
      te->key_bloom[bit >> 6] |= (1ULL << (bit & 63u));
      return;
    }
    te->key_overflow = 1;
  }
  {
    uint32_t bit = kh & 255u;
    uint64_t mask = 1ULL << (bit & 63u);
    if ((te->key_bloom[bit >> 6] & mask) == 0) {
      te->key_bloom[bit >> 6] |= mask;
      if (te->distinct_keys < 65535u) te->distinct_keys++;
    }
  }
}

static uintptr_t sj_extract_exit_poly_key(lua_State *L, const BCIns *pc, uint8_t pic_kind)
{
  if (!L || !pc || !tvref(L->stack) || !L->base) return 0;
  cTValue *lim = tvref(L->maxstack);
  if (L->base >= lim) return 0;
  BCOp op = bc_op(*pc);
  switch (op) {
  case BC_CALL: case BC_CALLT: case BC_CALLM: case BC_CALLMT: {
    BCReg a = bc_a(*pc);
    if (L->base + a < lim) {
      cTValue *tv = L->base + a;
      if (tvisfunc(tv)) {
        GCfunc *fn = funcV(tv);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
      if (tvistab(tv) && tabref(tabV(tv)->metatable))
        return (uintptr_t)tabref(tabV(tv)->metatable);
    }
    break;
  }
  case BC_ITERC: case BC_ITERN: {
    BCReg a = bc_a(*pc);
    if (a >= 3 && L->base + (a - 3) < lim) {
      cTValue *tv = L->base + (a - 3);
      if (tvisfunc(tv)) {
        GCfunc *fn = funcV(tv);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
    }
    break;
  }
  case BC_TGETV: case BC_TGETS: case BC_TGETB: case BC_TGETR:
  case BC_TSETV: case BC_TSETS: case BC_TSETB: case BC_TSETR: {
    BCReg b = bc_b(*pc);
    if (L->base + b < lim) {
      cTValue *tv = L->base + b;
      if (tvistab(tv)) {
        GCtab *t = tabV(tv);
        GCtab *mt = tabref(t->metatable);
        if (mt) return (uintptr_t)mt;
        return ((uintptr_t)(t->hmask + 1u) << 16) ^ (uintptr_t)(t->asize + 1u);
      } else if (tvisudata(tv)) {
        GCtab *mt = tabref(udataV(tv)->metatable);
        if (mt) return (uintptr_t)mt;
      }
    }
    break;
  }
  default:
    if (op >= BC_FUNCF && L->base > tvref(L->stack) + LJ_FR2) {
      if (sj_frame_is_func(L, L->base - 1)) {
        GCfunc *fn = frame_func(L->base - 1);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
    }
    break;
  }
  return 0;
}

static void sj_emit_rec_span(uint64_t t0_wall, uint64_t dur_ns, uint64_t work_ns,
                             uint32_t traceno, uint32_t parent, uint32_t exitno,
                             uint32_t loc_id, uint32_t reason_id,
                             uint32_t nins, uint32_t nsnap, uint32_t bc_count,
                             uint32_t retries, uint8_t outcome)
{
  if (!g_sjprof.rec_spans || g_sjprof.num_rec_spans >= g_sjprof.rec_spans_cap)
    return;
  SJProfJitRecSpan *sp = &g_sjprof.rec_spans[g_sjprof.num_rec_spans++];
  sp->ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
  sp->dur_ns = dur_ns;
  sp->work_ns = work_ns;
  sp->traceno = traceno;
  sp->parent = parent;
  sp->exitno = exitno;
  sp->loc_str_id = loc_id;
  sp->reason_str_id = reason_id;
  sp->nins = (nins > 65535u) ? 65535u : (uint16_t)nins;
  sp->nsnap = (nsnap > 65535u) ? 65535u : (uint16_t)nsnap;
  sp->bc_count = (bc_count > 65535u) ? 65535u : (uint16_t)bc_count;
  sp->retries = (retries > 255u) ? 255u : (uint8_t)retries;
  sp->outcome = outcome;
}

static void sj_populate_trace_meta(jit_State *J, GCtrace *T, SJProfThread *th,
                                   int is_new_compile)
{
  if (!T || !g_sjprof.trace_meta) return;
  TraceNo tr = T->traceno;
  if (tr == 0 || tr >= SJ_PROF_MAX_TRACES) return;

  SJProfTraceMeta *tm = &g_sjprof.trace_meta[tr];
  if (is_new_compile && tm->seen)
    tm->gen++;
  char loc[160];
  GCproto *pt = gcref(T->startpt) ? &gcref(T->startpt)->pt : NULL;
  const BCIns *spc = mref(T->startpc, const BCIns);
  BCLine line = (pt && spc && spc >= proto_bc(pt) && spc < proto_bc(pt) + pt->sizebc)
                  ? lj_debug_line(pt, proto_bcpos(pt, spc))
                  : (pt ? pt->firstline : 0);
  sj_format_proto_loc(pt, line, loc, sizeof(loc));

  tm->loc_str_id = sj_str_intern_th(th, loc, strlen(loc));
  tm->parent = T->root ? (uint32_t)T->root : 0;
  tm->imm_parent = J->parent;
  tm->exitno = (uint16_t)J->exitno;
  tm->linktype = T->linktype;
  tm->pic_hub = T->sj_pic ? 1 : 0;
  tm->nins = (uint32_t)(T->nins > REF_BIAS ? (T->nins - REF_BIAS) : 0);
  tm->szmcode = (uint32_t)T->szmcode;
  tm->last_abort_reason_id = 0;
  tm->last_abort_err = 0;
  /* If this is a side-trace LJ_TRLINK_INTERP fallback stub, link its parent exit's last abort reason
     and mark the parent exit's final frozen state (since the stub jumps straight to vm_exit_interp!). */
  if (is_new_compile && J->parent != 0 && T->linktype == LJ_TRLINK_INTERP) {
    SJProfTExitEntry *pte = sj_texit_find(J->parent, J->exitno, sj_trace_gen(J->parent), 0, NULL);
    if (pte) {
      if (pte->last_abort_reason_id != 0) {
        tm->last_abort_reason_id = pte->last_abort_reason_id;
        tm->last_abort_err = pte->last_abort_err;
      }
      GCtrace *R = (T->root && T->root < J->sizetrace) ? traceref(J, T->root) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside])
        pte->exit_state = SJ_PROF_EXIT_MAXSIDE;
      else if (pte->abort_count > 0)
        pte->exit_state = SJ_PROF_EXIT_SNAP_DONE_ABORT;
      else
        pte->exit_state = SJ_PROF_EXIT_SNAP_DONE_TAIL;
    }
  }
  tm->seen = 1;
}

void sj_prof_trace_record_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  uint64_t now = sj_wall_ns();
  g_sjprof.jit_rec_sess_active = 1;
  g_sjprof.jit_rec_is_side = J->parent ? 1 : (J->exitno ? 2 : 0);
  g_sjprof.jit_rec_cur_retries = 0;
  g_sjprof.jit_rec_cur_traceno = J->cur.traceno;
  g_sjprof.jit_rec_cur_parent = J->parent;
  g_sjprof.jit_rec_cur_exitno = J->exitno;
  g_sjprof.jit_rec_cur_bc_count = 0;
  g_sjprof.jit_rec_sess_start_wall = now;
  g_sjprof.jit_rec_sess_end_wall = 0;
  g_sjprof.jit_rec_sess_gc_wall_ns = 0;
  g_sjprof.jit_rec_sess_work_ns = 0;
  g_sjprof.jit_rec_step_t0 = now;
  g_sjprof.jit_rec_cur_loc_id = 0;

  SJProfThread *th = g_sjprof.main_thread;
  if (th && sj_load_acq(&g_sjprof.active)) {
    GCproto *pt = J->pt;
    const BCIns *pc = J->pc;
    if (!pt && gcref(J->cur.startpt)) {
      pt = &gcref(J->cur.startpt)->pt;
      pc = mref(J->cur.startpc, const BCIns);
    }
    if (pt) {
      char loc[160];
      BCLine line = (pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc)
                      ? lj_debug_line(pt, proto_bcpos(pt, pc))
                      : pt->firstline;
      sj_format_proto_loc(pt, line, loc, sizeof(loc));
      g_sjprof.jit_rec_cur_loc_id = sj_str_intern_th(th, loc, strlen(loc));
    }
  }
}

void sj_prof_trace_record_setup_end(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_rec_step_t0 != 0) {
    uint64_t now = sj_wall_ns();
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
}

void sj_prof_trace_record_step_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_step_t0 = sj_wall_ns();
}

void sj_prof_trace_record_step_end(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_rec_step_t0 != 0) {
    uint64_t now = sj_wall_ns();
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_cur_bc_count++;
}

void sj_prof_trace_compile_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  uint64_t now = sj_wall_ns();
  if (g_sjprof.jit_rec_step_t0 != 0) {
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_sess_end_wall = now;
  g_sjprof.jit_rec_active = 1;
  g_sjprof.jit_rec_start_wall = now;
  g_sjprof.jit_rec_start_cpu  = sj_prof_fast_cpu_ns();
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;
}

void sj_prof_trace_compile_cancel(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_retries++;
  if (g_sjprof.jit_rec_sess_active) {
    g_sjprof.jit_rec_cur_retries++;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }
  if (g_sjprof.jit_rec_active) {
    uint64_t now_wall = sj_wall_ns();
    uint64_t d = (now_wall >= g_sjprof.jit_rec_start_wall)
                   ? (now_wall - g_sjprof.jit_rec_start_wall) : 0;
    uint64_t self_d = (d >= g_sjprof.jit_rec_gc_wall_ns)
                        ? (d - g_sjprof.jit_rec_gc_wall_ns) : 0;
    g_sjprof.jit_compile_wall_ns += self_d;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_sess_work_ns += self_d;
    g_sjprof.jit_rec_active = 0;
    g_sjprof.jit_rec_gc_wall_ns = 0;
    g_sjprof.jit_rec_gc_cpu_ns  = 0;
  }
}

void sj_prof_trace_retry(jit_State *J, TraceError e)
{
  UNUSED(e);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_retries++;
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_cur_retries++;
}

void sj_prof_pic_event(jit_State *J, TraceNo hub, ExitNo exitno,
                       uint8_t ev_kind, uint16_t pic_count)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  switch (ev_kind) {
  case SJ_PROF_PIC_EV_ARM:
    g_sjprof.jit_pic_armed++;
    if (g_sjprof.trace_meta && hub > 0 && hub < SJ_PROF_MAX_TRACES)
      g_sjprof.trace_meta[hub].pic_hub = 1;
    break;
  case SJ_PROF_PIC_EV_PROMOTE:
    g_sjprof.jit_pic_promoted++;
    g_sjprof.jit_pic_inserts += 2;
    if (g_sjprof.trace_meta && hub > 0 && hub < SJ_PROF_MAX_TRACES)
      g_sjprof.trace_meta[hub].pic_hub = 1;
    break;
  case SJ_PROF_PIC_EV_INSERT:
    g_sjprof.jit_pic_inserts++;
    break;
  case SJ_PROF_PIC_EV_FULL:
    break;
  case SJ_PROF_PIC_EV_CLOSE:
    break;
  default:
    break;
  }
  SJProfTExitEntry *te = sj_texit_find(hub, exitno, sj_trace_gen(hub), 0, NULL);
  if (te) {
    te->pic_count = pic_count;
    if (ev_kind == SJ_PROF_PIC_EV_PROMOTE || ev_kind == SJ_PROF_PIC_EV_INSERT ||
        ev_kind == SJ_PROF_PIC_EV_FULL)
      te->pic_has_stub = 1;
    if (ev_kind == SJ_PROF_PIC_EV_ARM)
      te->exit_state = SJ_PROF_EXIT_PIC_WARMING;
    else if (ev_kind == SJ_PROF_PIC_EV_PROMOTE)
      te->exit_state = SJ_PROF_EXIT_PIC_MISS;
    else if (ev_kind == SJ_PROF_PIC_EV_FULL)
      te->exit_state = SJ_PROF_EXIT_PIC_FULL;
    else if (ev_kind == SJ_PROF_PIC_EV_CLOSE)
      te->exit_state = SJ_PROF_EXIT_PIC_CLOSED;
  }
}

void sj_prof_trace_stop(jit_State *J, GCtrace *T)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t t0_wall = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_start_wall : t1_wall;
  uint64_t t0_cpu  = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_start_cpu  : t1_cpu;
  uint64_t gc_sub_w = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_gc_wall_ns : 0;
  uint64_t gc_sub_c = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_gc_cpu_ns  : 0;
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  uint64_t self_wall = (dur_wall >= gc_sub_w) ? (dur_wall - gc_sub_w) : 0;
  uint64_t self_cpu  = (dur_cpu  >= gc_sub_c) ? (dur_cpu  - gc_sub_c) : 0;
  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;

  uint32_t tr_nins = (T && T->nins > REF_BIAS) ? (uint32_t)(T->nins - REF_BIAS) : 0u;
  uint32_t tr_nsnap = T ? (uint32_t)T->nsnap : 0u;

  /* Close successful recording phase session */
  if (g_sjprof.jit_rec_sess_active) {
    uint64_t rec_t0 = g_sjprof.jit_rec_sess_start_wall;
    uint64_t rec_t1 = g_sjprof.jit_rec_sess_end_wall ? g_sjprof.jit_rec_sess_end_wall : t0_wall;
    if (rec_t1 < rec_t0) rec_t1 = rec_t0;
    uint64_t rec_dur = rec_t1 - rec_t0;
    uint64_t rec_self = (rec_dur >= g_sjprof.jit_rec_sess_gc_wall_ns)
                          ? (rec_dur - g_sjprof.jit_rec_sess_gc_wall_ns) : 0;
    uint64_t rec_work = g_sjprof.jit_rec_sess_work_ns;
    if (rec_work > rec_self) rec_work = rec_self;
    g_sjprof.jit_rec_ok_count++;
    g_sjprof.jit_rec_ok_wall_ns += rec_self;
    g_sjprof.jit_rec_ok_work_ns += rec_work;
    g_sjprof.jit_rec_ok_ir += tr_nins;
    g_sjprof.jit_rec_ok_snap += tr_nsnap;
    sj_emit_rec_span(rec_t0, rec_dur, rec_work,
                     T ? (uint32_t)T->traceno : g_sjprof.jit_rec_cur_traceno,
                     g_sjprof.jit_rec_cur_parent, g_sjprof.jit_rec_cur_exitno,
                     g_sjprof.jit_rec_cur_loc_id, 0,
                     tr_nins, tr_nsnap, g_sjprof.jit_rec_cur_bc_count,
                     g_sjprof.jit_rec_cur_retries, g_sjprof.jit_rec_is_side);
    g_sjprof.jit_rec_sess_active = 0;
    g_sjprof.jit_rec_step_t0 = 0;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }

  g_sjprof.jit_compiles++;
  if (J->parent != 0) g_sjprof.jit_side_traces++;
  g_sjprof.jit_active_traces++;
  g_sjprof.jit_compile_wall_ns += self_wall;
  if (dur_wall > g_sjprof.jit_compile_max_ns)
    g_sjprof.jit_compile_max_ns = dur_wall;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    sj_populate_trace_meta(J, T, th, 1);
    uint32_t name_id = sj_str_intern_cstr(th, J->parent ? "JIT:compile_side" : "JIT:compile");
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_JIT, dur_wall, self_wall, dur_cpu, self_cpu, 0);
    if (th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += self_wall;
      th->stack[th->depth - 1].child_cpu_ns  += self_cpu;
    }

    if (dur_wall >= g_sjprof.opt_min_zone_ns) {
      uint32_t trno = T ? (uint32_t)T->traceno : 0u;
      SJProfEvent ev;
      ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = dur_wall;
      ev.cpu_ns = dur_cpu;
      ev.name_id = name_id;
      ev.arg_id = (trno > 0u && trno < SJ_PROF_MAX_TRACES && g_sjprof.trace_meta)
                    ? g_sjprof.trace_meta[trno].loc_str_id : 0;
      ev.aux = trno;
      ev.depth = (uint16_t)th->depth;
      ev.kind = SJ_PROF_EV_ZONE;
      ev.cat = SJ_PROF_CAT_VM_JIT;
      sj_thread_emit_event(th, &ev);
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_abort(jit_State *J, TraceError e)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint64_t now_wall = sj_wall_ns();
  if (g_sjprof.jit_rec_step_t0 != 0) {
    if (now_wall > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now_wall - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_cur_bc_count++;
  }
  if (e == LJ_TRERR_RETRY) {
    g_sjprof.jit_rec_retries++;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_cur_retries++;
  }
  if (g_sjprof.jit_rec_active) {
    uint64_t d = (now_wall >= g_sjprof.jit_rec_start_wall)
                   ? (now_wall - g_sjprof.jit_rec_start_wall) : 0;
    uint64_t self_d = (d >= g_sjprof.jit_rec_gc_wall_ns) ? (d - g_sjprof.jit_rec_gc_wall_ns) : 0;
    g_sjprof.jit_compile_wall_ns += self_d;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_sess_work_ns += self_d;
    g_sjprof.jit_rec_active = 0;
    g_sjprof.jit_rec_gc_wall_ns = 0;
    g_sjprof.jit_rec_gc_cpu_ns  = 0;
  }

  uint32_t wasted_ir = (J->cur.nins > REF_BIAS) ? (uint32_t)(J->cur.nins - REF_BIAS) : 0u;
  uint32_t wasted_snap = (uint32_t)J->cur.nsnap;
  uint64_t rec_t0 = now_wall, rec_dur = 0, rec_self = 0, rec_work = 0;
  uint32_t cur_retries = 0, cur_bc = 0, cur_tr = J->cur.traceno;
  uint32_t cur_par = J->parent, cur_ex = J->exitno;
  uint8_t cur_is_side = J->parent ? 1 : (J->exitno ? 2 : 0);
  int had_sess = 0;

  if (g_sjprof.jit_rec_sess_active) {
    had_sess = 1;
    rec_t0 = g_sjprof.jit_rec_sess_start_wall;
    rec_dur = (now_wall >= rec_t0) ? (now_wall - rec_t0) : 0;
    rec_self = (rec_dur >= g_sjprof.jit_rec_sess_gc_wall_ns)
                 ? (rec_dur - g_sjprof.jit_rec_sess_gc_wall_ns) : 0;
    rec_work = g_sjprof.jit_rec_sess_work_ns;
    if (rec_work > rec_self) rec_work = rec_self;
    cur_retries = g_sjprof.jit_rec_cur_retries;
    cur_bc = g_sjprof.jit_rec_cur_bc_count;
    cur_is_side = g_sjprof.jit_rec_is_side;

    g_sjprof.jit_rec_abort_count++;
    g_sjprof.jit_rec_abort_wall_ns += rec_self;
    g_sjprof.jit_rec_abort_work_ns += rec_work;
    g_sjprof.jit_rec_abort_ir += wasted_ir;
    g_sjprof.jit_rec_abort_snap += wasted_snap;
    if (rec_self > g_sjprof.jit_rec_max_abort_ns)
      g_sjprof.jit_rec_max_abort_ns = rec_self;
    g_sjprof.jit_rec_sess_active = 0;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }

  g_sjprof.jit_aborts++;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    char loc[160];
    char reason[128];
    GCproto *pt = J->pt;
    const BCIns *pc = J->pc;
    if (!pt && gcref(J->cur.startpt)) {
      pt = &gcref(J->cur.startpt)->pt;
      pc = mref(J->cur.startpc, const BCIns);
    }
    BCLine line = (pt && pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc)
                    ? lj_debug_line(pt, proto_bcpos(pt, pc))
                    : (pt ? pt->firstline : 0);
    sj_format_proto_loc(pt, line, loc, sizeof(loc));

    if (e == LJ_TRERR_NYIBC && tvisnumber(&J->errinfo)) {
      int op = numberVint(&J->errinfo);
      const char *bcn = (op >= 0 && op < (int)BC__MAX) ? sj_bc_names[op] : "?";
      snprintf(reason, sizeof(reason), "NYI: bytecode %s", bcn);
    } else if (e == LJ_TRERR_NYIFFU) {
      int ffid = -1;
      if (tvisnumber(&J->errinfo)) ffid = numberVint(&J->errinfo);
      else if (tvisfunc(&J->errinfo) && !isluafunc(funcV(&J->errinfo))) ffid = (int)funcV(&J->errinfo)->c.ffid;
      else if (J->fn && !isluafunc(J->fn)) ffid = (int)J->fn->c.ffid;
      if (ffid >= 2 && ffid < (int)FF__MAX && sj_ff_names[ffid])
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc %s", sj_ff_names[ffid]);
      else if (tvisstr(&J->errinfo))
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc %s", strVdata(&J->errinfo));
      else
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc");
    } else if (e == LJ_TRERR_NYIIR && tvisnumber(&J->errinfo)) {
      snprintf(reason, sizeof(reason), "NYI: IR #%d", numberVint(&J->errinfo));
    } else if ((uint32_t)e < (uint32_t)LJ_TRERR__MAX && sj_trerr_names[e]) {
      snprintf(reason, sizeof(reason), "%s", sj_trerr_names[e]);
    } else {
      snprintf(reason, sizeof(reason), "trace error #%d", (int)e);
    }

    uint32_t loc_id = sj_str_intern_th(th, loc, strlen(loc));
    uint32_t rsn_id = sj_str_intern_th(th, reason, strlen(reason));

    if (had_sess) {
      sj_emit_rec_span(rec_t0, rec_dur, rec_work,
                       cur_tr, cur_par, cur_ex,
                       loc_id ? loc_id : g_sjprof.jit_rec_cur_loc_id, rsn_id,
                       wasted_ir, wasted_snap, cur_bc, cur_retries,
                       (uint8_t)(3u + cur_is_side));
    }

    /* Link last abort reason onto parent side-exit hotspot! */
    if (J->parent != 0) {
      SJProfTExitEntry *te = sj_texit_find(J->parent, J->exitno, sj_trace_gen(J->parent), 1, NULL);
      if (te) {
        te->abort_count++;
        te->last_abort_err = (uint16_t)e;
        te->last_abort_reason_id = rsn_id;
        if (te->snap_loc_str_id == 0)
          te->snap_loc_str_id = g_sjprof.jit_rec_cur_loc_id ? g_sjprof.jit_rec_cur_loc_id : loc_id;
        if (J->parent < J->sizetrace) {
          GCtrace *P = traceref(J, J->parent);
          if (P && J->exitno < P->nsnap && P->snap[J->exitno].count == SNAPCOUNT_DONE)
            te->exit_state = te->pic_has_stub ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_SNAP_DONE_ABORT;
        }
      }
    }

    /* Aggregate into aborts hash table with wasted recording cost */
    if (g_sjprof.aborts) {
      uint32_t mask = SJ_PROF_ABORT_SLOTS - 1u;
      uint32_t slot = ((loc_id * 2654435761u) ^ (rsn_id * 2246822519u)) & mask;
      uint32_t i;
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
        SJProfAbortEntry *ae = &g_sjprof.aborts[(slot + i) & mask];
        if (ae->count == 0) {
          ae->loc_str_id = loc_id;
          ae->reason_str_id = rsn_id;
          ae->err_code = (uint32_t)e;
          ae->count = 1;
          ae->wasted_wall_ns = rec_self;
          ae->wasted_work_ns = rec_work;
          ae->wasted_ir = wasted_ir;
          ae->wasted_snap = wasted_snap;
          ae->retries = cur_retries;
          break;
        }
        if (ae->loc_str_id == loc_id && ae->reason_str_id == rsn_id) {
          ae->count++;
          ae->wasted_wall_ns += rec_self;
          ae->wasted_work_ns += rec_work;
          ae->wasted_ir += wasted_ir;
          ae->wasted_snap += wasted_snap;
          ae->retries += cur_retries;
          break;
        }
      }
    }

    if (g_sjprof.jit_abort_instants < SJ_PROF_MAX_ABORT_INSTANTS) {
      char detail[256];
      snprintf(detail, sizeof(detail), "%s @ %s (ir=%u snap=%u work=%.1fus)",
               reason, loc, wasted_ir, wasted_snap, (double)rec_work / 1000.0);
      SJProfEvent ev;
      ev.ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = 0;
      ev.cpu_ns = 0;
      ev.name_id = sj_str_intern_cstr(th, "JIT:abort");
      ev.arg_id = sj_str_intern_th(th, detail, strlen(detail));
      ev.aux = (uint32_t)e;
      ev.depth = (uint16_t)th->depth;
      ev.kind = SJ_PROF_EV_INSTANT;
      ev.cat = SJ_PROF_CAT_VM_JIT;
      sj_thread_emit_event(th, &ev);
      g_sjprof.jit_abort_instants++;
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_set_flush_reason(jit_State *J, uint8_t reason)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (reason < SJ_PROF_FLUSH__MAX)
    g_sjprof.jit_pending_flush_reason = reason;
}

void sj_prof_set_flush_reason_default(jit_State *J, uint8_t reason)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_pending_flush_reason == SJ_PROF_FLUSH_UNKNOWN &&
      reason < SJ_PROF_FLUSH__MAX)
    g_sjprof.jit_pending_flush_reason = reason;
}

void sj_prof_trace_flush_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint8_t reason = g_sjprof.jit_pending_flush_reason;
  g_sjprof.jit_pending_flush_reason = SJ_PROF_FLUSH_UNKNOWN;
  if (reason >= SJ_PROF_FLUSH__MAX) reason = SJ_PROF_FLUSH_UNKNOWN;

  /* Snapshot live MCode slabs & blockers BEFORE lj_mcode_free destroys them! */
  uint32_t total_slabs = 0, slabs_exitstub = 0, slabs_pic_stub = 0;
  uint64_t mcode_bytes = (uint64_t)J->szallmcarea;
  MCode *mc;
  for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) {
    uintptr_t base = (uintptr_t)mc;
    uintptr_t end = base + ((MCLink *)mc)->size;
    uint32_t g;
    int has_estub = 0, has_pic = 0;
    total_slabs++;
    for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
      uintptr_t eg = (uintptr_t)J->exitstubgroup[g];
      if (eg >= base && eg < end) { has_estub = 1; break; }
    }
    if (has_estub) slabs_exitstub++;
    {
      MSize ti;
      for (ti = 1; ti < J->sizetrace; ti++) {
        GCtrace *T = traceref(J, ti);
        if (!T || T == &J->cur) continue;
        SJPIC *pic;
        for (pic = T->sj_pic; pic; pic = pic->next) {
          uintptr_t sa = (uintptr_t)pic->stub;
          if (sa >= base && sa < end) { has_pic = 1; break; }
        }
        if (has_pic) break;
      }
    }
    if (has_pic) slabs_pic_stub++;
  }

  uint32_t prev_traces = g_sjprof.jit_active_traces;
  uint64_t now_wall = sj_wall_ns();
  g_sjprof.jit_flushes++;
  g_sjprof.jit_flush_reasons[reason]++;
  g_sjprof.jit_active_traces = 0;
  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_sess_active = 0;
  g_sjprof.jit_rec_step_t0 = 0;

  if (g_sjprof.flush_diags && g_sjprof.num_flush_diags < g_sjprof.flush_diags_cap) {
    SJProfFlushRecord *fr = &g_sjprof.flush_diags[g_sjprof.num_flush_diags++];
    fr->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
    fr->mcode_bytes = mcode_bytes;
    fr->prev_traces = prev_traces;
    fr->total_slabs = total_slabs;
    fr->slabs_exitstub = slabs_exitstub;
    fr->slabs_pic_stub = slabs_pic_stub;
    fr->reason = reason;
    fr->pad[0] = fr->pad[1] = fr->pad[2] = 0;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    char det[192];
    snprintf(det, sizeof(det),
             "reason=%s traces=%u mcode=%lluKB slabs=%u (exitstub=%u picstub=%u)",
             sj_flush_reason_names[reason], prev_traces,
             (unsigned long long)(mcode_bytes >> 10),
             total_slabs, slabs_exitstub, slabs_pic_stub);
    SJProfEvent ev;
    ev.ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, "JIT:flush");
    ev.arg_id = sj_str_intern_th(th, det, strlen(det));
    ev.aux = prev_traces;
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_INSTANT;
    ev.cat = SJ_PROF_CAT_VM_JIT;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_evict_diag(jit_State *J, const SJProfEvictDiag *diag,
                              uint64_t t0_wall, uint64_t t0_cpu)
{
  if (!diag || t0_wall == 0) return;
  if (J2G(J) != g_sjprof.g) return;
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_vm_flag) || !sj_load_acq(&g_sjprof.active))) return;

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  uint64_t reclaimed = (diag->mcode_before > diag->mcode_after)
                         ? (diag->mcode_before - diag->mcode_after) : 0;

  if (g_sjprof.jit_rec_active) {
    g_sjprof.jit_rec_gc_wall_ns += dur_wall;
    g_sjprof.jit_rec_gc_cpu_ns  += dur_cpu;
  }

  g_sjprof.jit_evict_attempts++;
  if (diag->need_mcode) g_sjprof.jit_evict_mcode_attempts++;
  if (!diag->succeeded) {
    g_sjprof.jit_evict_failures++;
    if (diag->need_mcode) g_sjprof.jit_evict_mcode_failures++;
  }
  if (diag->fail_stage == SJ_PROF_EVICT_RECLAIM_ONLY)
    g_sjprof.jit_evict_reclaim_only++;

  g_sjprof.jit_evict_slabs_picked += diag->picked_slabs;
  g_sjprof.jit_evict_slabs_reclaimed += diag->reclaimed_slabs;
  g_sjprof.jit_evict_blk_exitstub += diag->blk_exitstub;
  g_sjprof.jit_evict_blk_pinned += diag->blk_pinned;
  g_sjprof.jit_evict_blk_pic_stub += diag->blk_pic_stub;
  g_sjprof.jit_evict_blk_cross_link += diag->blk_cross_link;

  if (diag->evicted_traces > 0) {
    g_sjprof.jit_evicts++;
    g_sjprof.jit_evicted_traces += diag->evicted_traces;
    g_sjprof.jit_evicted_mcode_bytes += reclaimed;
    if (g_sjprof.jit_active_traces >= diag->evicted_traces)
      g_sjprof.jit_active_traces -= diag->evicted_traces;
    else
      g_sjprof.jit_active_traces = 0;
  }

  if (g_sjprof.evict_diags && g_sjprof.num_evict_diags < g_sjprof.evict_diags_cap) {
    SJProfEvictRecord *er = &g_sjprof.evict_diags[g_sjprof.num_evict_diags++];
    er->ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
    er->dur_ns = dur_wall;
    er->mcode_before = diag->mcode_before;
    er->mcode_after = diag->mcode_after;
    er->live_traces = diag->live_traces;
    er->evicted_traces = diag->evicted_traces;
    er->total_slabs = diag->total_slabs;
    er->reclaimable_slabs = diag->reclaimable_slabs;
    er->picked_slabs = diag->picked_slabs;
    er->reclaimed_slabs = diag->reclaimed_slabs;
    er->blk_exitstub = diag->blk_exitstub;
    er->blk_pinned = diag->blk_pinned;
    er->blk_pic_stub = diag->blk_pic_stub;
    er->blk_cross_link = diag->blk_cross_link;
    er->need_mcode = diag->need_mcode;
    er->succeeded = diag->succeeded;
    er->fail_stage = diag->fail_stage;
    er->pad = 0;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    const char *zname = diag->succeeded ? "JIT:evict" : "JIT:evict_fail";
    uint32_t name_id = sj_str_intern_cstr(th, zname);
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_JIT, dur_wall, dur_wall, dur_cpu, dur_cpu, 0);
    if (th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    const char *stg = (diag->fail_stage < sizeof(sj_evict_stage_names)/sizeof(sj_evict_stage_names[0]))
                        ? sj_evict_stage_names[diag->fail_stage] : "?";
    char det[224];
    snprintf(det, sizeof(det),
             "%s %s(%s) evict=%u/%u slabs=%u recl=%u/%u blk[estub=%u pin=%u pic=%u xlink=%u] mc=%llu->%lluKB",
             diag->need_mcode ? "mcode" : "slots",
             diag->succeeded ? "OK" : "FAIL", stg,
             diag->evicted_traces, diag->live_traces,
             diag->total_slabs, diag->reclaimed_slabs, diag->picked_slabs,
             diag->blk_exitstub, diag->blk_pinned, diag->blk_pic_stub, diag->blk_cross_link,
             (unsigned long long)(diag->mcode_before >> 10),
             (unsigned long long)(diag->mcode_after >> 10));
    SJProfEvent ev;
    ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = dur_wall;
    ev.cpu_ns = dur_cpu;
    ev.name_id = name_id;
    ev.arg_id = sj_str_intern_th(th, det, strlen(det));
    ev.aux = diag->evicted_traces;
    ev.depth = (uint16_t)(th->depth + (g_sjprof.jit_rec_active ? 1 : 0));
    ev.kind = SJ_PROF_EV_ZONE;
    ev.cat = SJ_PROF_CAT_VM_JIT;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_exit(jit_State *J, TraceNo traceno, ExitNo exitno,
                        const BCIns *exit_pc, uint8_t exit_hint)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  g_sjprof.jit_total_exits++;
  if (g_sjprof.trace_meta && (uint32_t)traceno < SJ_PROF_MAX_TRACES)
    g_sjprof.trace_meta[traceno].total_exits++;

  int is_new = 0;
  SJProfTExitEntry *te = sj_texit_find((uint32_t)traceno, (uint32_t)exitno,
                                       sj_trace_gen((uint32_t)traceno), 1, &is_new);
  if (!te) return;
  te->count++;

  /* Resolve exact exit location on first encounter */
  if (te->snap_loc_str_id == 0) {
    GCproto *pt = NULL;
    const BCIns *pc = exit_pc;
    BCLine resolved_line = -1;
    if (pc && J->L) {
      lua_State *L = J->L;
      cTValue *bot = tvref(L->stack) + LJ_FR2;
      cTValue *frame, *nextframe = NULL;
      for (frame = L->base - 1; frame > bot; ) {
        if (frame_gc(frame) != obj2gco(L) &&
            isluafunc(frame_func(frame))) {
          pt = funcproto(frame_func(frame));
          if (nextframe != NULL) {
            if (frame_iscont(nextframe) && frame_contpc(nextframe)) {
              pc = frame_contpc(nextframe) - 1;
            } else if (frame_islua(nextframe) && frame_pc(nextframe)) {
              pc = frame_pc(nextframe) - 1;
            } else {
              pc = NULL;
              resolved_line = lj_debug_frameline(L, frame_func(frame), nextframe);
            }
          }
          break;
        }
        nextframe = frame;
        if (frame_islua(frame)) {
          uintptr_t pcv = (uintptr_t)frame_pc(frame);
          if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
          frame = frame_prevl(frame);
        } else {
          frame = frame_prevd(frame);
        }
      }
    }
    if (!pt) {
      GCtrace *T = (traceno > 0 && traceno < J->sizetrace) ? traceref(J, traceno) : NULL;
      if (T && exitno < T->nsnap && gcref(T->startpt)) {
        SnapShot *snap = &T->snap[exitno];
        SnapEntry *map = &T->snapmap[snap->mapofs];
        pc = snap_pc(&map[snap->nent]);
        pt = &gcref(T->startpt)->pt;
      }
    }
    if (pt) {
      char loc[160];
      if (resolved_line >= 0) {
        sj_format_proto_loc(pt, resolved_line, loc, sizeof(loc));
      } else if (pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc) {
        sj_format_proto_loc(pt, lj_debug_line(pt, proto_bcpos(pt, pc)), loc, sizeof(loc));
      } else {
        sj_format_proto_loc(pt, pt->firstline, loc, sizeof(loc));
      }
      te->snap_loc_str_id = sj_str_intern_th(g_sjprof.main_thread, loc, strlen(loc));
    }
  }

  /* Classify exit state & SJPIC health */
  GCtrace *T = (traceno > 0 && traceno < J->sizetrace) ? traceref(J, traceno) : NULL;
  SnapShot *snap = (T && exitno < T->nsnap) ? &T->snap[exitno] : NULL;
  uint8_t pic_kind = snap ? snap->sj_pic_kind : 0;
  uint8_t st = SJ_PROF_EXIT_WARMING;

  if (exit_hint != 0 && exit_hint < SJ_PROF_EXIT__MAX) {
    st = exit_hint;
  } else if (T && snap) {
#if LJ_TARGET_X64 && LJ_GC64
    SJPIC *pic = NULL;
    for (pic = T->sj_pic; pic; pic = pic->next) {
      if (pic->exitno == exitno) break;
    }
    if (pic) {
      pic_kind = pic->kind;
      te->pic_kind = pic->kind;
      te->pic_has_stub = pic->stub ? 1 : 0;
      te->pic_count = pic->count;
      if (pic->stub == NULL) {
        st = (snap->count == SNAPCOUNT_DONE) ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_PIC_WARMING;
      } else if (pic->count >= SJPIC_MAX) {
        st = SJ_PROF_EXIT_PIC_FULL;
        g_sjprof.jit_pic_full_exits++;
      } else if (snap->count == SNAPCOUNT_DONE) {
        st = SJ_PROF_EXIT_PIC_CLOSED;
        g_sjprof.jit_pic_closed_exits++;
      } else {
        st = SJ_PROF_EXIT_PIC_MISS;
        g_sjprof.jit_pic_miss_exits++;
      }
      goto state_done;
    }
    if (exitno == 0 && T->sj_pic_hub != 0 && T->sj_pic_hub < J->sizetrace) {
      GCtrace *H = traceref(J, T->sj_pic_hub);
      if (H) {
        SJPIC *hpic;
        for (hpic = H->sj_pic; hpic; hpic = hpic->next) {
          if (hpic->exitno == T->sj_pic_exit) break;
        }
        if (hpic) {
          pic_kind = hpic->kind;
          te->pic_kind = hpic->kind;
          te->pic_has_stub = hpic->stub ? 1 : 0;
          te->pic_count = hpic->stub ? hpic->count : 1;
          if (hpic->stub == NULL) {
            st = (snap->count == SNAPCOUNT_DONE) ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_PIC_WARMING;
          } else if (hpic->count >= SJPIC_MAX) {
            st = SJ_PROF_EXIT_PIC_FULL;
            g_sjprof.jit_pic_full_exits++;
          } else {
            st = SJ_PROF_EXIT_PIC_MISS;
            g_sjprof.jit_pic_miss_exits++;
          }
          goto state_done;
        }
      }
    }
    if (!(T->linktype == LJ_TRLINK_STITCH && exitno == (ExitNo)(T->nsnap - 1))) {
      TraceNo rootno = T->root ? T->root : traceno;
      GCtrace *R = (rootno > 0 && rootno < J->sizetrace) ? traceref(J, rootno) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
        if (snap->sj_pic_kind != 0) te->pic_kind = snap->sj_pic_kind;
        st = SJ_PROF_EXIT_MAXSIDE;
        goto state_done;
      }
    }
    if (snap->sj_pic_kind != 0 && snap->sj_pic_reg >= 16) {
      te->pic_kind = snap->sj_pic_kind;
      st = SJ_PROF_EXIT_PIC_DISQUAL;
      g_sjprof.jit_pic_disqual_exits++;
      goto state_done;
    }
#endif
    if (T->linktype == LJ_TRLINK_STITCH && exitno == (ExitNo)(T->nsnap - 1)) {
      st = SJ_PROF_EXIT_STITCH;
    } else if (snap->count == SNAPCOUNT_DONE) {
      TraceNo rootno = T->root ? T->root : traceno;
      GCtrace *R = (rootno > 0 && rootno < J->sizetrace) ? traceref(J, rootno) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
        st = SJ_PROF_EXIT_MAXSIDE;
      } else if (T->root != 0 && T->linktype == LJ_TRLINK_INTERP) {
        st = SJ_PROF_EXIT_SNAP_DONE_ABORT;
        if (te->last_abort_reason_id == 0 && g_sjprof.trace_meta &&
            (uint32_t)traceno < SJ_PROF_MAX_TRACES &&
            g_sjprof.trace_meta[traceno].last_abort_reason_id != 0) {
          te->last_abort_reason_id = g_sjprof.trace_meta[traceno].last_abort_reason_id;
          te->last_abort_err = g_sjprof.trace_meta[traceno].last_abort_err;
        }
      } else if (exitno == (ExitNo)(T->nsnap - 1) &&
                 (T->linktype == LJ_TRLINK_RETURN || T->linktype == LJ_TRLINK_INTERP)) {
        st = SJ_PROF_EXIT_SNAP_DONE_TAIL;
      } else {
        st = SJ_PROF_EXIT_SNAP_DONE_ABORT;
      }
    } else if (T->root != 0 && T->root < J->sizetrace &&
               traceref(J, T->root) &&
               traceref(J, T->root)->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
      st = SJ_PROF_EXIT_MAXSIDE;
    } else if (snap->count >= (uint8_t)J->param[JIT_P_hotexit]) {
      st = SJ_PROF_EXIT_COMPILING;
    } else {
      st = SJ_PROF_EXIT_WARMING;
    }
  }
#if LJ_TARGET_X64 && LJ_GC64
state_done:
#endif
  /* Don't overwrite a sticky degradation state (PIC/abort/maxside) with transient profile/GC ticks */
  if (is_new || (st != SJ_PROF_EXIT_PROFILE && st != SJ_PROF_EXIT_GC) ||
      te->exit_state == SJ_PROF_EXIT_WARMING) {
    te->exit_state = st;
  }

  /* Track distinct polymorphic keys at this side-exit site */
  if (exit_pc && exit_hint == 0 && J->L) {
    uintptr_t pkey = sj_extract_exit_poly_key(J->L, exit_pc, pic_kind);
    if (pkey != 0)
      sj_texit_record_key(te, pkey);
  }
}

#endif /* LJ_HASJIT */

