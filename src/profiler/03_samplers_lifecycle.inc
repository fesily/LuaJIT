/* ---- Byte-Interval Sampled Lua Allocation Profiler ---------------------- */

static uint32_t sj_format_alloc_frame(lua_State *L, SJProfThread *th,
                                      cTValue *frame, cTValue *nextframe,
                                      int on_jit_trace)
{
  GCfunc *fn = frame_func(frame);
  char buf[224];
  const char *fname = NULL;
  /* Only call lj_debug_funcname when it takes the direct frame_islua/frame_iscont
     fast path (avoids walking L->base/L->cframe while on a JIT trace!). */
  if (frame > tvref(L->stack) + LJ_FR2 &&
      (frame_islua(frame) || frame_iscont(frame) || !on_jit_trace)) {
    cTValue *cf_chk = frame;
    if (frame_isvarg(cf_chk)) cf_chk = frame_prevd(cf_chk);
    if (cf_chk > tvref(L->stack) + LJ_FR2) {
      uintptr_t pcv = frame_islua(cf_chk) ? (uintptr_t)frame_pc(cf_chk) : 0x10000u;
      cTValue *pf = ((pcv >> 48) == 0 && pcv >= 0x10000u)
                      ? (frame_islua(cf_chk) ? frame_prevl(cf_chk) : frame_prevd(cf_chk))
                      : NULL;
      if (pf && pf > tvref(L->stack) + LJ_FR2 &&
          sj_frame_is_func(L, pf) &&
          isluafunc(frame_func(pf)) &&
          (frame_islua(cf_chk) || frame_iscont(cf_chk))) {
        const char *what = lj_debug_funcname(L, frame, &fname);
        if (!what) fname = NULL;
      }
    }
  }

  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    char loc[160];
    BCLine line = pt->firstline;
    const BCIns *ins = NULL;
    if (nextframe != NULL) {
      if (frame_islua(nextframe))
        ins = frame_pc(nextframe);
      else if (frame_iscont(nextframe))
        ins = frame_contpc(nextframe);
    } else if (!on_jit_trace && L->cframe != NULL) {
      void *cf = cframe_raw(L->cframe);
      if (cf && (char *)cframe_pc(cf) != (char *)cframe_L(cf))
        ins = cframe_pc(cf);
    }
    /* Pointer-range check ONLY (never dereferences ins or runs trace pointer math!) */
    if (ins && ins > proto_bc(pt) && ins <= proto_bc(pt) + pt->sizebc) {
      BCLine dl = lj_debug_line(pt, (BCPos)(ins - proto_bc(pt)) - 1u);
      if (dl >= 0) line = dl;
    }
    sj_format_proto_loc(pt, line, loc, sizeof(loc));
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "%s (%s)", loc, fname);
    else
      snprintf(buf, sizeof(buf), "%s", loc);
  } else if (isffunc(fn)) {
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "[builtin:%s]", fname);
    else
      snprintf(buf, sizeof(buf), "[builtin#%d]", (int)fn->c.ffid);
  } else {
    void *cptr = (void *)fn->c.f;
    if ((uintptr_t)cptr >= g_sjprof.exe_base && (uintptr_t)cptr < g_sjprof.exe_end) {
      uintptr_t rva = (uintptr_t)cptr - g_sjprof.exe_base;
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (exe+0x%lx)", fname, (unsigned long)rva);
      else
        snprintf(buf, sizeof(buf), "[C] exe+0x%lx", (unsigned long)rva);
    } else {
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (%p)", fname, cptr);
      else
        snprintf(buf, sizeof(buf), "[C] %p", cptr);
    }
  }
  return sj_str_intern_th(th, buf, strlen(buf));
}

void sj_prof_alloc_sample_slow(lua_State *L, size_t bytes, uint8_t obj_type)
{
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_alloc_flag) || !sj_load_acq(&g_sjprof.active)))
    return;
  if (!L) return;
  global_State *g = G(L);
  if (g != g_sjprof.g) {
    g->sj_prof_alloc_countdown = (int64_t)(g_sjprof.opt_alloc_bytes
                                            ? g_sjprof.opt_alloc_bytes
                                            : SJ_PROF_DEFAULT_ALLOC_BYTES);
    return;
  }
  if (g_sjprof.in_alloc_hook) return;
  g_sjprof.in_alloc_hook = 1;

  int64_t interval = (int64_t)g_sjprof.opt_alloc_bytes;
  if (interval < (int64_t)SJ_PROF_MIN_ALLOC_BYTES)
    interval = (int64_t)SJ_PROF_DEFAULT_ALLOC_BYTES;
  int64_t cd = g->sj_prof_alloc_countdown;
  uint64_t sampled_bytes = (cd < interval) ? (uint64_t)(interval - cd) : (uint64_t)bytes;
  if (sampled_bytes == 0) sampled_bytes = (uint64_t)bytes;
  g->sj_prof_alloc_countdown = interval;

  uint8_t otype = (obj_type < SJ_PROF_ALLOC__MAX) ? obj_type : SJ_PROF_ALLOC_OTHER;
  g_sjprof.alloc_total_bytes += sampled_bytes;
  g_sjprof.alloc_total_samples++;
  g_sjprof.alloc_bytes_by_type[otype] += sampled_bytes;
  g_sjprof.alloc_count_by_type[otype]++;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !g_sjprof.alloc_samples || g_sjprof.num_alloc_samples >= g_sjprof.alloc_samples_cap) {
    g_sjprof.alloc_dropped_samples++;
    g_sjprof.in_alloc_hook = 0;
    return;
  }

  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    uint32_t raw_ids[SJ_PROF_MAX_SAMPLE_DEPTH];
    int nframes = 0;
    int32_t vmst = g->vmstate;
    int on_jit = (!g->sj_in_jit_ccall && tvref(g->jit_base) != NULL);
    uint32_t traceno = (vmst >= 0 && !g->sj_in_jit_ccall) ? (uint32_t)vmst : 0u;

    /* Safely locate top Lua frame without trusting stale L->base on trace */
    if (tvref(L->stack) != NULL) {
      cTValue *bot = tvref(L->stack) + LJ_FR2;
      cTValue *lim = tvref(L->maxstack);
      cTValue *start_base = (on_jit && obj2gco(L) == gcref(g->cur_L))
                              ? tvref(g->jit_base) : L->base;
      if (start_base > bot && start_base <= lim) {
        cTValue *frame = start_base - 1;
        cTValue *nextframe = NULL;
        int skip_varg_base = 0;
        while (frame > bot && nframes < SJ_PROF_MAX_SAMPLE_DEPTH - 2) {
          if (skip_varg_base) {
            skip_varg_base = 0;
          } else {
            if (sj_frame_is_func(L, frame)) {
              raw_ids[nframes++] = sj_format_alloc_frame(L, th, frame, nextframe, on_jit);
            }
          }
          nextframe = frame;
          cTValue *prev;
          if (frame_islua(frame)) {
            uintptr_t pcv = (uintptr_t)frame_pc(frame);
            if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
            prev = frame_prevl(frame);
          } else {
            if (frame_isvarg(frame))
              skip_varg_base = 1;
            prev = frame_prevd(frame);
          }
          if (prev >= frame || prev < tvref(L->stack))
            break;
          frame = prev;
        }
      }
    }

    /* Reverse into root -> leaf order */
    {
      int l = 0, r = nframes - 1;
      while (l < r) {
        uint32_t tmp = raw_ids[l];
        raw_ids[l] = raw_ids[r];
        raw_ids[r] = tmp;
        l++; r--;
      }
    }

    /* Append JIT trace leaf or JIT compiler tag when applicable */
    if (traceno > 0 && traceno < SJ_PROF_MAX_TRACES && nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
      char tbuf[192];
      const char *tloc = (g_sjprof.trace_meta && g_sjprof.trace_meta[traceno].seen)
                           ? sj_str_get(g_sjprof.trace_meta[traceno].loc_str_id)
                           : "";
      if (tloc[0])
        snprintf(tbuf, sizeof(tbuf), "[JIT #%u] %s", traceno, tloc);
      else
        snprintf(tbuf, sizeof(tbuf), "[JIT #%u]", traceno);
      raw_ids[nframes++] = sj_str_intern_th(th, tbuf, strlen(tbuf));
    } else if ((vmst == ~LJ_VMST_RECORD || vmst == ~LJ_VMST_OPT || vmst == ~LJ_VMST_ASM) &&
               nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
      raw_ids[nframes++] = sj_str_intern_cstr(th, "[JIT Compiler]");
    } else if (nframes == 0) {
      raw_ids[nframes++] = sj_str_intern_cstr(th, "[VM/C Root]");
    }

    if (g_sjprof.num_alloc_frames + (uint32_t)nframes > g_sjprof.alloc_frames_cap) {
      uint32_t ncap = g_sjprof.alloc_frames_cap ? g_sjprof.alloc_frames_cap * 2u : 65536u;
      while (ncap < g_sjprof.num_alloc_frames + (uint32_t)nframes) ncap *= 2u;
      if (ncap <= 16777216u) {
        uint32_t *nb = (uint32_t *)realloc(g_sjprof.alloc_frames, (size_t)ncap * sizeof(uint32_t));
        if (nb) {
          g_sjprof.alloc_frames = nb;
          g_sjprof.alloc_frames_cap = ncap;
        }
      }
    }

    if (g_sjprof.num_alloc_frames + (uint32_t)nframes <= g_sjprof.alloc_frames_cap) {
      uint64_t now_wall = sj_wall_ns();
      SJProfAllocSample *as = &g_sjprof.alloc_samples[g_sjprof.num_alloc_samples++];
      as->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
      as->bytes = sampled_bytes;
      as->obj_bytes = (bytes > 0xffffffffu) ? 0xffffffffu : (uint32_t)bytes;
      as->traceno = traceno;
      as->cpp_zone_id = th->snap_name_id;
      as->frame_off = g_sjprof.num_alloc_frames;
      as->obj_type = otype;
      as->depth = (uint8_t)nframes;
      if (nframes > 0) {
        memcpy(&g_sjprof.alloc_frames[g_sjprof.num_alloc_frames],
               raw_ids, (size_t)nframes * sizeof(uint32_t));
        g_sjprof.num_alloc_frames += (uint32_t)nframes;
      }
    } else {
      g_sjprof.alloc_dropped_samples++;
    }
  }
  sj_dec_seq(&th->in_hook);
  g_sjprof.in_alloc_hook = 0;
}

/* ---- Async Timer-Thread Tick Hook (Wall-Clock Stall & Trace Sampler) ---- */

int sj_prof_on_timer_tick(global_State *g, int raw_vmstate)
{
  if (!sj_load_acq(&g_sjprof.active)) return 0;
  sj_inc_seq(&g_sjprof.timer_in_tick);
  if (!sj_load_acq(&g_sjprof.active) || g != g_sjprof.g) {
    sj_dec_seq(&g_sjprof.timer_in_tick);
    return 0;
  }

  int lua_d = __atomic_load_n(&g_sjprof.lua_depth, __ATOMIC_RELAXED);
  void *main_cf = __atomic_load_n(&mainthread(g)->cframe, __ATOMIC_RELAXED);
  int in_lua = (main_cf != NULL) || (lua_d > 0);
  uint8_t bucket;
  if (raw_vmstate >= 0) {
    if (__atomic_load_n(&g->sj_in_jit_ccall, __ATOMIC_RELAXED) != 0) {
      /* Stage B recff_c direct leaf C call from JIT machine code */
      bucket = 2;
    } else {
      bucket = 0; /* Native JIT */
      if (g_sjprof.trace_timer_hits && (uint32_t)raw_vmstate < SJ_PROF_MAX_TRACES)
        g_sjprof.trace_timer_hits[(uint32_t)raw_vmstate]++;
    }
  } else if (raw_vmstate == ~LJ_VMST_INTERP) {
    bucket = 1; /* Interpreter */
  } else if (raw_vmstate == ~LJ_VMST_C) {
    /* Distinguish C called FROM Lua vs Engine C++ outside Lua! */
    bucket = in_lua ? 2 : 5;
  } else if (raw_vmstate == ~LJ_VMST_GC) {
    bucket = 3; /* GC */
  } else {
    bucket = 4; /* JIT Compiler (RECORD/OPT/ASM) */
  }
  g_sjprof.async_vm_ticks[bucket]++;

  /* Read main thread's active C++ zone via lock-free seqlock */
  SJProfThread *mth = g_sjprof.main_thread;
  uint32_t zone_id = 0;
  if (mth) {
    int tries;
    for (tries = 0; tries < 4; tries++) {
      uint32_t s1 = sj_load_acq(&mth->snap_seq);
      if (s1 & 1u) continue;
      uint32_t zid = mth->snap_name_id;
      sj_fence_acq();
      uint32_t s2 = sj_load_acq(&mth->snap_seq);
      if (s1 == s2) {
        zone_id = zid;
        break;
      }
    }
  }

  /* Aggregate (zone_id, bucket) tick count (only written by this timer thread!) */
  if (g_sjprof.async_zones) {
    uint32_t mask = SJ_PROF_AZONE_SLOTS - 1u;
    uint32_t slot = ((zone_id * 2654435761u) ^ ((uint32_t)bucket * 1315423911u)) & mask;
    uint32_t i;
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++) {
      SJProfAsyncZoneEntry *az = &g_sjprof.async_zones[(slot + i) & mask];
      if (az->ticks == 0) {
        az->zone_str_id = zone_id;
        az->vm_bucket = bucket;
        az->ticks = 1;
        break;
      }
      if (az->zone_str_id == zone_id && az->vm_bucket == bucket) {
        az->ticks++;
        break;
      }
    }
  }
  sj_dec_seq(&g_sjprof.timer_in_tick);
  /* Only arm Lua HOOK_PROFILE when the VM is actually executing Lua!
     Otherwise C++ engine sleeps between ticks wrongly attribute sleep ticks
     to the first Lua bytecode of the next frame. */
  return (in_lua || raw_vmstate != ~LJ_VMST_C) ? 1 : 0;
}

/* ---- Synchronous Pure-C Lua Call-Stack Sampler -------------------------- */

#if LJ_HASPROFILE
static uint32_t sj_format_frame(lua_State *L, SJProfThread *th,
                                cTValue *frame, cTValue *nextframe)
{
  GCfunc *fn = frame_func(frame);
  char buf[224];
  const char *fname = NULL;
  const char *what = lj_debug_funcname(L, frame, &fname);
  if (!what) fname = NULL;

  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    char loc[160];
    BCLine line = lj_debug_frameline(L, fn, nextframe);
    if (line < 0) line = pt->firstline;
    sj_format_proto_loc(pt, line, loc, sizeof(loc));
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "%s (%s)", loc, fname);
    else
      snprintf(buf, sizeof(buf), "%s", loc);
  } else if (isffunc(fn)) {
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "[builtin:%s]", fname);
    else
      snprintf(buf, sizeof(buf), "[builtin#%d]", (int)fn->c.ffid);
  } else {
    void *cptr = (void *)fn->c.f;
    if ((uintptr_t)cptr >= g_sjprof.exe_base && (uintptr_t)cptr < g_sjprof.exe_end) {
      uintptr_t rva = (uintptr_t)cptr - g_sjprof.exe_base;
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (exe+0x%lx)", fname, (unsigned long)rva);
      else
        snprintf(buf, sizeof(buf), "[C] exe+0x%lx", (unsigned long)rva);
    } else {
#ifndef _WIN32
      Dl_info dli;
      if (dladdr(cptr, &dli) && dli.dli_sname) {
        if (fname && fname[0])
          snprintf(buf, sizeof(buf), "[C] %s (%s)", fname, dli.dli_sname);
        else
          snprintf(buf, sizeof(buf), "[C] %s", dli.dli_sname);
      } else
#endif
      {
        if (fname && fname[0])
          snprintf(buf, sizeof(buf), "[C] %s (%p)", fname, cptr);
        else
          snprintf(buf, sizeof(buf), "[C] %p", cptr);
      }
    }
  }
  return sj_str_intern_th(th, buf, strlen(buf));
}

static void sj_prof_sample_cb(void *data, lua_State *L, int samples, int vmstate)
{
  UNUSED(data);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) return;
  if (G(L) != g_sjprof.g) return;

  SJProfThread *th = g_sjprof.main_thread;
  uint32_t raw_ids[SJ_PROF_MAX_SAMPLE_DEPTH];
  int nframes = 0;
  cTValue *bot = tvref(L->stack) + LJ_FR2;
  cTValue *frame, *nextframe = NULL;
  int raw_st = lj_profile_last_vmstate();
  uint32_t traceno = (raw_st >= 0) ? (uint32_t)raw_st : 0;

  /* Walk Lua frames top-down in a single O(depth) pass, ZERO Lua allocations!
     Matches lj_debug_frame(): a FRAME_VARG entry IS the vararg function's own
     frame (its nextframe holds the call PC), while the slot directly below it
     is the vararg pseudo-frame holding the link back to the caller. */
  int skip_varg_base = 0;
  for (frame = L->base - 1; frame > bot && nframes < SJ_PROF_MAX_SAMPLE_DEPTH - 1; ) {
    if (skip_varg_base) {
      skip_varg_base = 0;
    } else if (frame_gc(frame) != obj2gco(L)) {
      raw_ids[nframes++] = sj_format_frame(L, th, frame, nextframe);
    }
    nextframe = frame;
    if (frame_islua(frame)) {
      uintptr_t pcv = (uintptr_t)frame_pc(frame);
      if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
      frame = frame_prevl(frame);
    } else {
      if (frame_isvarg(frame))
        skip_varg_base = 1;
      frame = frame_prevd(frame);
    }
  }

  /* Reverse into root -> leaf order */
  int l = 0, r = nframes - 1;
  while (l < r) {
    uint32_t tmp = raw_ids[l];
    raw_ids[l] = raw_ids[r];
    raw_ids[r] = tmp;
    l++; r--;
  }

  /* Append exact JIT Trace leaf when executing compiled machine code */
  if (traceno > 0 && traceno < SJ_PROF_MAX_TRACES && nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
    char tbuf[192];
    const char *tloc = (g_sjprof.trace_meta && g_sjprof.trace_meta[traceno].seen)
                         ? sj_str_get(g_sjprof.trace_meta[traceno].loc_str_id)
                         : "";
    if (tloc[0])
      snprintf(tbuf, sizeof(tbuf), "[JIT #%u] %s", traceno, tloc);
    else
      snprintf(tbuf, sizeof(tbuf), "[JIT #%u]", traceno);
    raw_ids[nframes++] = sj_str_intern_th(th, tbuf, strlen(tbuf));
  }

  g_sjprof.total_sample_weight += (uint64_t)(samples > 0 ? samples : 1);

  if (g_sjprof.num_samples >= g_sjprof.samples_cap) {
    g_sjprof.dropped_samples++;
    return;
  }

  /* Ensure space in flat frame-ID buffer */
  if (g_sjprof.num_sample_frames + (uint32_t)nframes > g_sjprof.sample_frames_cap) {
    uint32_t ncap = g_sjprof.sample_frames_cap ? g_sjprof.sample_frames_cap * 2 : 65536u;
    while (ncap < g_sjprof.num_sample_frames + (uint32_t)nframes) ncap *= 2;
    if (ncap > 16777216u) {
      g_sjprof.dropped_samples++;
      return;
    }
    uint32_t *nb = (uint32_t *)realloc(g_sjprof.sample_frames, (size_t)ncap * sizeof(uint32_t));
    if (!nb) {
      g_sjprof.dropped_samples++;
      return;
    }
    g_sjprof.sample_frames = nb;
    g_sjprof.sample_frames_cap = ncap;
  }

  uint64_t now_wall = sj_wall_ns();
  SJProfSample *sp = &g_sjprof.samples[g_sjprof.num_samples++];
  sp->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
  sp->weight = (uint32_t)(samples > 0 ? samples : 1);
  sp->traceno = traceno;
  sp->cpp_zone_id = th ? th->snap_name_id : 0;
  sp->frame_off = g_sjprof.num_sample_frames;
  sp->vmstate = (uint8_t)vmstate;
  sp->depth = (uint8_t)nframes;
  if (nframes > 0) {
    memcpy(&g_sjprof.sample_frames[g_sjprof.num_sample_frames],
           raw_ids, (size_t)nframes * sizeof(uint32_t));
    g_sjprof.num_sample_frames += (uint32_t)nframes;
  }
}
#endif /* LJ_HASPROFILE */

/* ---- Session Lifecycle: Free, Reset, Start, Stop ------------------------ */

static void sj_drain_all_threads(void)
{
  while (__atomic_load_n(&g_sjprof.timer_in_tick, __ATOMIC_SEQ_CST) > 0)
    sj_cpu_yield();
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    while (__atomic_load_n(&th->in_hook, __ATOMIC_SEQ_CST) > 0)
      sj_cpu_yield();
  }
}

static void sj_free_session_buffers(void)
{
  sj_platform_init();
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    free(th->events); th->events = NULL; th->ev_cap = 0;
    th->ev_count = 0; th->ev_head = 0; th->ev_dropped = 0; th->ev_wrapped = 0;
    free(th->zstats); th->zstats = NULL;
    th->depth = 0; th->overflow = 0;
    th->snap_name_id = 0; th->snap_depth = 0; th->snap_cat = 0;
    memset(th->static_cache, 0, sizeof(th->static_cache));
    memset(th->dyn_cache, 0, sizeof(th->dyn_cache));
  }

  sj_mutex_lock(&g_str_lock);
  SJProfStrChunk *c = g_sjprof.str_chunks;
  while (c) {
    SJProfStrChunk *next = c->next;
    free(c);
    c = next;
  }
  g_sjprof.str_chunks = NULL;
  free(g_sjprof.str_buckets); g_sjprof.str_buckets = NULL;
  memset(g_sjprof.str_ptrs, 0, sizeof(g_sjprof.str_ptrs));
  memset(g_sjprof.str_lens, 0, sizeof(g_sjprof.str_lens));
  g_sjprof.num_strings = 0;
  sj_mutex_unlock(&g_str_lock);

  free(g_sjprof.frames); g_sjprof.frames = NULL;
  free(g_sjprof.frame_ext); g_sjprof.frame_ext = NULL;
  g_sjprof.num_frames = 0; g_sjprof.frames_cap = 0;

  free(g_sjprof.trace_meta); g_sjprof.trace_meta = NULL;
  free(g_sjprof.trace_timer_hits); g_sjprof.trace_timer_hits = NULL;
  free(g_sjprof.aborts); g_sjprof.aborts = NULL;
  free(g_sjprof.texits); g_sjprof.texits = NULL;
  free(g_sjprof.rec_spans); g_sjprof.rec_spans = NULL;
  g_sjprof.num_rec_spans = 0; g_sjprof.rec_spans_cap = 0;
  free(g_sjprof.evict_diags); g_sjprof.evict_diags = NULL;
  g_sjprof.num_evict_diags = 0; g_sjprof.evict_diags_cap = 0;
  free(g_sjprof.flush_diags); g_sjprof.flush_diags = NULL;
  g_sjprof.num_flush_diags = 0; g_sjprof.flush_diags_cap = 0;
  free(g_sjprof.alloc_samples); g_sjprof.alloc_samples = NULL;
  g_sjprof.num_alloc_samples = 0; g_sjprof.alloc_samples_cap = 0;
  free(g_sjprof.alloc_frames); g_sjprof.alloc_frames = NULL;
  g_sjprof.num_alloc_frames = 0; g_sjprof.alloc_frames_cap = 0;
  free(g_sjprof.async_zones); g_sjprof.async_zones = NULL;

  free(g_sjprof.samples); g_sjprof.samples = NULL;
  g_sjprof.num_samples = 0; g_sjprof.samples_cap = 0;
  free(g_sjprof.sample_frames); g_sjprof.sample_frames = NULL;
  g_sjprof.num_sample_frames = 0; g_sjprof.sample_frames_cap = 0;

  g_sjprof.has_data = 0;
}

static void sj_stop_internal(lua_State *L)
{
  if (!sj_load_acq(&g_sjprof.active))
    return;

  /* 1. Stop sampler thread first so it cannot tick during teardown */
#if LJ_HASPROFILE
  if (g_sjprof.opt_sample_us > 0 && L) {
    lj_profile_set_tick_hook(NULL);
    luaJIT_profile_stop(L);
  }
#endif

  /* 2. Flip global flags off and wait for any in-flight worker zone push/pop */
  g_sjprof.stop_wall_ns = sj_wall_ns();
  g_sjprof.stop_cpu_ns  = sj_prof_thread_cpu_ns();
  sj_store_rel(&sj_prof_alloc_flag, 0);
  if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
  sj_store_rel(&sj_prof_vm_flag, 0);
  sj_store_rel(&sj_prof_active_flag, 0);
  sj_store_rel(&g_sjprof.active, 0);
  sj_drain_all_threads();
  sj_store_rel(&sj_prof_alloc_g, NULL);
  if (g_sjprof.network_observer > 0 && g_sjprof.g)
    luaL_unref(mainthread(g_sjprof.g), LUA_REGISTRYINDEX, g_sjprof.network_observer);
  g_sjprof.network_observer = LUA_NOREF;
  g_sjprof.network_zone_id = 0;

  if (g_sjprof.g) {
    g_sjprof.gc_end_bytes = (uint64_t)g_sjprof.g->gc.total;
    if (g_sjprof.gc_end_bytes > g_sjprof.gc_peak_bytes)
      g_sjprof.gc_peak_bytes = g_sjprof.gc_end_bytes;
  }
  g_sjprof.has_data = 1;
}

void sj_prof_on_state_close(lua_State *L)
{
  if (g_sjprof.g == G(L)) {
    sj_stop_internal(L);
    g_sjprof.g = NULL;
  }
}

static int sj_start_internal(lua_State *L, uint32_t sample_us, uint8_t sample_mode,
                             uint32_t max_events, uint64_t min_zone_ns,
                             uint8_t ring, uint8_t zones, uint8_t vm,
                             uint8_t frames, uint32_t alloc_bytes,
                             const char *label, const char *frame_zone)
{
  sj_platform_init();
  if (sj_load_acq(&g_sjprof.active))
    sj_stop_internal(L);

  sj_free_session_buffers();

  global_State *g = G(L);
  g_sjprof.g = g;
  g_sjprof.observer_errors = 0;
  g_sjprof.budget_intervals = g_sjprof.budget_overruns = 0;
  g_sjprof.budget_limit_ns = g_sjprof.budget_max_ns = g_sjprof.budget_total_ns = 0;
  g_sjprof.main_tid = sj_get_tid();
  g_sjprof.session_gen++;
  if (g_sjprof.session_gen == 0) g_sjprof.session_gen = 1;

  g_sjprof.opt_sample_us = sample_us;
  g_sjprof.opt_sample_mode = sample_mode;
  g_sjprof.opt_max_events = (max_events >= 16u) ? max_events : SJ_PROF_DEFAULT_MAX_EVENTS;
  g_sjprof.opt_min_zone_ns = min_zone_ns;
  g_sjprof.opt_ring = ring ? 1 : 0;
  g_sjprof.opt_zones = zones ? 1 : 0;
  g_sjprof.opt_vm = vm ? 1 : 0;
  g_sjprof.opt_frames = frames ? 1 : 0;
  g_sjprof.opt_alloc_bytes = alloc_bytes;

  if (g_sjprof.proc_name[0] == '\0')
    snprintf(g_sjprof.proc_name, sizeof(g_sjprof.proc_name), "StarveJIT");
  if (label && label[0])
    snprintf(g_sjprof.label, sizeof(g_sjprof.label), "%s", label);
  else
    g_sjprof.label[0] = '\0';
  if (frame_zone && frame_zone[0])
    snprintf(g_sjprof.frame_zone_name, sizeof(g_sjprof.frame_zone_name), "%s", frame_zone);
  else
    snprintf(g_sjprof.frame_zone_name, sizeof(g_sjprof.frame_zone_name), "Update");

  /* Allocate session tables */
  sj_mutex_lock(&g_str_lock);
  g_sjprof.str_buckets = (SJProfStrBucket *)calloc(SJ_PROF_STR_BUCKETS, sizeof(SJProfStrBucket));
  g_sjprof.num_strings = 0;
  sj_mutex_unlock(&g_str_lock);

  g_sjprof.frames_cap = frames ? SJ_PROF_MAX_FRAMES : 0;
  g_sjprof.frames = frames ? (SJProfFrameRecord *)malloc((size_t)g_sjprof.frames_cap * sizeof(SJProfFrameRecord)) : NULL;
  g_sjprof.frame_ext = frames ? (SJProfFrameExt *)calloc(g_sjprof.frames_cap, sizeof(SJProfFrameExt)) : NULL;
  g_sjprof.num_frames = 0;

  g_sjprof.trace_meta = (SJProfTraceMeta *)calloc(SJ_PROF_MAX_TRACES, sizeof(SJProfTraceMeta));
  g_sjprof.trace_timer_hits = (uint32_t *)calloc(SJ_PROF_MAX_TRACES, sizeof(uint32_t));
  g_sjprof.aborts = (SJProfAbortEntry *)calloc(SJ_PROF_ABORT_SLOTS, sizeof(SJProfAbortEntry));
  g_sjprof.texits = (SJProfTExitEntry *)calloc(SJ_PROF_TEXIT_SLOTS, sizeof(SJProfTExitEntry));
  g_sjprof.async_zones = (SJProfAsyncZoneEntry *)calloc(SJ_PROF_AZONE_SLOTS, sizeof(SJProfAsyncZoneEntry));

  g_sjprof.rec_spans_cap = vm ? SJ_PROF_MAX_REC_SPANS : 0;
  g_sjprof.rec_spans = g_sjprof.rec_spans_cap
                         ? (SJProfJitRecSpan *)malloc((size_t)g_sjprof.rec_spans_cap * sizeof(SJProfJitRecSpan))
                         : NULL;
  g_sjprof.num_rec_spans = 0;

  g_sjprof.evict_diags_cap = vm ? SJ_PROF_MAX_EVICT_DIAGS : 0;
  g_sjprof.evict_diags = g_sjprof.evict_diags_cap
                           ? (SJProfEvictRecord *)malloc((size_t)g_sjprof.evict_diags_cap * sizeof(SJProfEvictRecord))
                           : NULL;
  g_sjprof.num_evict_diags = 0;

  g_sjprof.flush_diags_cap = vm ? SJ_PROF_MAX_FLUSH_DIAGS : 0;
  g_sjprof.flush_diags = g_sjprof.flush_diags_cap
                           ? (SJProfFlushRecord *)malloc((size_t)g_sjprof.flush_diags_cap * sizeof(SJProfFlushRecord))
                           : NULL;
  g_sjprof.num_flush_diags = 0;

  g_sjprof.alloc_samples_cap = (alloc_bytes > 0) ? SJ_PROF_MAX_ALLOC_SAMPLES : 0;
  g_sjprof.alloc_samples = g_sjprof.alloc_samples_cap
                             ? (SJProfAllocSample *)malloc((size_t)g_sjprof.alloc_samples_cap * sizeof(SJProfAllocSample))
                             : NULL;
  g_sjprof.num_alloc_samples = 0;
  g_sjprof.alloc_frames = NULL;
  g_sjprof.num_alloc_frames = 0;
  g_sjprof.alloc_frames_cap = 0;
  g_sjprof.in_alloc_hook = 0;
  g_sjprof.alloc_total_bytes = 0;
  g_sjprof.alloc_total_samples = 0;
  g_sjprof.alloc_dropped_samples = 0;
  memset(g_sjprof.alloc_bytes_by_type, 0, sizeof(g_sjprof.alloc_bytes_by_type));
  memset(g_sjprof.alloc_count_by_type, 0, sizeof(g_sjprof.alloc_count_by_type));

  g_sjprof.samples_cap = (sample_us > 0) ? SJ_PROF_MAX_SAMPLES : 0;
  g_sjprof.samples = (sample_us > 0) ? (SJProfSample *)malloc((size_t)g_sjprof.samples_cap * sizeof(SJProfSample)) : NULL;
  g_sjprof.num_samples = 0;
  g_sjprof.sample_frames = NULL;
  g_sjprof.num_sample_frames = 0;
  g_sjprof.sample_frames_cap = 0;
  g_sjprof.total_sample_weight = 0;
  g_sjprof.dropped_samples = 0;

  /* Reset counters */
  memset(g_sjprof.async_vm_ticks, 0, sizeof(g_sjprof.async_vm_ticks));
  g_sjprof.cum_lua_wall_ns = 0;
  g_sjprof.prev_frame_lua_ns = 0;
  g_sjprof.prev_frame_gc_ns = 0;
  g_sjprof.prev_frame_jit_ns = 0;
  g_sjprof.prev_frame_alloc_bytes = 0;
  g_sjprof.prev_frame_rec_abort_ns = 0;
  g_sjprof.prev_frame_rec_work_ns = 0;
  g_sjprof.prev_frame_compiles = 0;
  g_sjprof.prev_frame_aborts = 0;
  g_sjprof.prev_frame_flushes = 0;
  g_sjprof.prev_frame_evicts = 0;
  g_sjprof.prev_frame_texits = 0;

  g_sjprof.gc_nest = 0;
  memset(g_sjprof.gc_base_depth, 0, sizeof(g_sjprof.gc_base_depth));
  memset(g_sjprof.gc_child_wall_ns, 0, sizeof(g_sjprof.gc_child_wall_ns));
  memset(g_sjprof.gc_child_cpu_ns, 0, sizeof(g_sjprof.gc_child_cpu_ns));
  g_sjprof.gc_total_wall_ns = 0;
  g_sjprof.gc_minor_count = 0; g_sjprof.gc_minor_wall_ns = 0; g_sjprof.gc_minor_max_ns = 0; g_sjprof.gc_minor_freed = 0;
  g_sjprof.gc_minor_nursery_scanned = 0;
  g_sjprof.gc_minor_remset_scanned = 0;
  g_sjprof.gc_minor_remset_bytes = 0;
  g_sjprof.gc_minor_oldweak_scanned = 0;
  g_sjprof.gc_minor_oldthreads_scanned = 0;
  g_sjprof.gc_minor_str_dirty_buckets = 0;
  g_sjprof.gc_minor_promoted_bytes = 0;
  g_sjprof.gc_minor_promoted_objs = 0;
  g_sjprof.gc_minor_freed_bytes = 0;
  g_sjprof.gc_minor_freed_objs = 0;
  g_sjprof.gc_major_step_count = 0; g_sjprof.gc_major_step_wall_ns = 0; g_sjprof.gc_major_step_max_ns = 0;
  g_sjprof.gc_atomic_count = 0; g_sjprof.gc_atomic_wall_ns = 0; g_sjprof.gc_atomic_max_ns = 0;
  g_sjprof.gc_full_count = 0; g_sjprof.gc_full_wall_ns = 0; g_sjprof.gc_full_max_ns = 0;
  g_sjprof.gc_start_bytes = (uint64_t)g->gc.total;
  g_sjprof.gc_peak_bytes  = (uint64_t)g->gc.total;
  g_sjprof.gc_end_bytes   = (uint64_t)g->gc.total;

  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;
  g_sjprof.jit_rec_sess_active = 0;
  g_sjprof.jit_rec_is_side = 0;
  g_sjprof.jit_rec_cur_retries = 0;
  g_sjprof.jit_rec_cur_traceno = 0;
  g_sjprof.jit_rec_cur_parent = 0;
  g_sjprof.jit_rec_cur_exitno = 0;
  g_sjprof.jit_rec_cur_loc_id = 0;
  g_sjprof.jit_rec_cur_bc_count = 0;
  g_sjprof.jit_rec_sess_start_wall = 0;
  g_sjprof.jit_rec_sess_end_wall = 0;
  g_sjprof.jit_rec_sess_gc_wall_ns = 0;
  g_sjprof.jit_rec_sess_work_ns = 0;
  g_sjprof.jit_rec_step_t0 = 0;
  g_sjprof.jit_rec_ok_count = 0;
  g_sjprof.jit_rec_ok_wall_ns = 0;
  g_sjprof.jit_rec_ok_work_ns = 0;
  g_sjprof.jit_rec_ok_ir = 0;
  g_sjprof.jit_rec_ok_snap = 0;
  g_sjprof.jit_rec_abort_count = 0;
  g_sjprof.jit_rec_abort_wall_ns = 0;
  g_sjprof.jit_rec_abort_work_ns = 0;
  g_sjprof.jit_rec_abort_ir = 0;
  g_sjprof.jit_rec_abort_snap = 0;
  g_sjprof.jit_rec_retries = 0;
  g_sjprof.jit_rec_max_abort_ns = 0;

  g_sjprof.jit_compiles = 0; g_sjprof.jit_side_traces = 0;
  g_sjprof.jit_compile_wall_ns = 0; g_sjprof.jit_compile_max_ns = 0;
  g_sjprof.jit_aborts = 0; g_sjprof.jit_abort_instants = 0;
  g_sjprof.jit_flushes = 0;
  g_sjprof.jit_pending_flush_reason = SJ_PROF_FLUSH_UNKNOWN;
  memset(g_sjprof.jit_flush_reasons, 0, sizeof(g_sjprof.jit_flush_reasons));
  g_sjprof.jit_evicts = 0;
  g_sjprof.jit_evicted_traces = 0; g_sjprof.jit_evicted_mcode_bytes = 0;
  g_sjprof.jit_evict_attempts = 0;
  g_sjprof.jit_evict_failures = 0;
  g_sjprof.jit_evict_reclaim_only = 0;
  g_sjprof.jit_evict_mcode_attempts = 0;
  g_sjprof.jit_evict_mcode_failures = 0;
  g_sjprof.jit_evict_slabs_picked = 0;
  g_sjprof.jit_evict_slabs_reclaimed = 0;
  g_sjprof.jit_evict_blk_exitstub = 0;
  g_sjprof.jit_evict_blk_pinned = 0;
  g_sjprof.jit_evict_blk_pic_stub = 0;
  g_sjprof.jit_evict_blk_cross_link = 0;
  g_sjprof.jit_pic_armed = 0;
  g_sjprof.jit_pic_promoted = 0;
  g_sjprof.jit_pic_inserts = 0;
  g_sjprof.jit_pic_full_exits = 0;
  g_sjprof.jit_pic_miss_exits = 0;
  g_sjprof.jit_pic_closed_exits = 0;
  g_sjprof.jit_pic_disqual_exits = 0;
  g_sjprof.jit_total_exits = 0;
  g_sjprof.jit_active_traces = 0;

  /* Register & prepare main thread */
  SJProfThread *mth = sj_prof_get_thread();
  if (mth) {
    mth->is_main = 1;
    g_sjprof.main_thread = mth;
    sj_thread_prepare_session(mth, g_sjprof.session_gen);
  }
  /* Update is_main on any previously registered threads */
  {
    uint32_t nt = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
    uint32_t i;
    for (i = 0; i < nt; i++) {
      if (g_sjprof.threads[i])
        g_sjprof.threads[i]->is_main = (g_sjprof.threads[i]->tid == g_sjprof.main_tid) ? 1u : 0u;
    }
  }

  /* Intern well-known DST frame/Lua zone names */
  g_sjprof.frame_zone_id      = sj_str_intern_cstr(mth, g_sjprof.frame_zone_name);
  g_sjprof.lua_update_id      = sj_str_intern_cstr(mth, "Simulation::luaUpdate");
  g_sjprof.lua_wall_update_id = sj_str_intern_cstr(mth, "Lua Wall Update");
  g_sjprof.lua_post_phys_id   = sj_str_intern_cstr(mth, "Simulation::luaPostPhysicsWallUpdate");

  /* Snapshot all already-compiled JIT traces so samples/exits resolve cleanly */
#if LJ_HASJIT
  {
    jit_State *J = G2J(g);
    g_sjprof.jit_enabled_at_start = (J->flags & JIT_F_ON) ? 1 : 0;
    MSize i;
    for (i = 1; i < J->sizetrace && i < SJ_PROF_MAX_TRACES; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        g_sjprof.jit_active_traces++;
        sj_populate_trace_meta(J, T, mth, 0);
      }
    }
  }
#else
  g_sjprof.jit_enabled_at_start = 0;
#endif

  g_sjprof.start_realtime_ns = sj_realtime_ns();
  g_sjprof.start_wall_ns = sj_wall_ns();
  g_sjprof.start_cpu_ns  = sj_prof_thread_cpu_ns();
  g_sjprof.stop_wall_ns  = g_sjprof.start_wall_ns;
  g_sjprof.stop_cpu_ns   = g_sjprof.start_cpu_ns;
  g_sjprof.last_manual_frame_wall_ns = g_sjprof.start_wall_ns;
  g_sjprof.last_manual_frame_cpu_ns  = g_sjprof.start_cpu_ns;

  /* Publish active flags with release semantics */
  sj_store_rel(&sj_prof_alloc_g, g);
  g->sj_prof_alloc_countdown = (int64_t)(alloc_bytes ? alloc_bytes : SJ_PROF_DEFAULT_ALLOC_BYTES);
  sj_store_rel(&g_sjprof.active, 1);
  if (zones || frames) sj_store_rel(&sj_prof_active_flag, 1);
  if (vm) sj_store_rel(&sj_prof_vm_flag, 1);
  if (alloc_bytes > 0) {
    __atomic_store_n(&g->sj_prof_alloc_on, 1, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_alloc_flag, 1);
  } else {
    __atomic_store_n(&g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
  }

  /* Start native C sampler (zero Lua callbacks, zero trace flush in 'z' mode!) */
#if LJ_HASPROFILE
  if (sample_us > 0) {
    char mode_buf[32];
    if (sample_mode == 'f' || sample_mode == 'l')
      snprintf(mode_buf, sizeof(mode_buf), "%cu%u", (char)sample_mode, sample_us);
    else
      snprintf(mode_buf, sizeof(mode_buf), "u%u", sample_us);
    /* Stop any pre-existing starvejit.profile session BEFORE setting our tick hook. */
    luaJIT_profile_stop(L);
    lj_profile_set_tick_hook(sj_prof_on_timer_tick);
    luaJIT_profile_start(L, mode_buf, sj_prof_sample_cb, NULL);
  }
#endif
  return 1;
}

