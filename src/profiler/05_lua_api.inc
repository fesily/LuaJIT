/* ---- Summary Helpers for Lua API ---------------------------------------- */

typedef struct SJZoneAgg {
  uint32_t name_id;
  uint8_t  cat;
  uint64_t count;
  uint64_t total_wall_ns;
  uint64_t self_wall_ns;
  uint64_t total_cpu_ns;
  uint64_t self_cpu_ns;
  uint64_t max_wall_ns;
} SJZoneAgg;

static int cmp_zagg_self(const void *a, const void *b)
{
  const SJZoneAgg *x = (const SJZoneAgg *)a;
  const SJZoneAgg *y = (const SJZoneAgg *)b;
  if (y->self_wall_ns > x->self_wall_ns) return 1;
  if (y->self_wall_ns < x->self_wall_ns) return -1;
  return 0;
}

typedef struct SJFuncHit {
  uint32_t name_id;
  uint64_t self_w;
  uint64_t total_w;
} SJFuncHit;

static int cmp_fhit_self(const void *a, const void *b)
{
  const SJFuncHit *x = (const SJFuncHit *)a;
  const SJFuncHit *y = (const SJFuncHit *)b;
  if (y->self_w > x->self_w) return 1;
  if (y->self_w < x->self_w) return -1;
  if (y->total_w > x->total_w) return 1;
  if (y->total_w < x->total_w) return -1;
  return 0;
}

static int cmp_abort_cnt(const void *a, const void *b)
{
  const SJProfAbortEntry *x = (const SJProfAbortEntry *)a;
  const SJProfAbortEntry *y = (const SJProfAbortEntry *)b;
  if (y->count > x->count) return 1;
  if (y->count < x->count) return -1;
  return 0;
}

static int cmp_texit_cnt(const void *a, const void *b)
{
  const SJProfTExitEntry *x = (const SJProfTExitEntry *)a;
  const SJProfTExitEntry *y = (const SJProfTExitEntry *)b;
  if (y->count > x->count) return 1;
  if (y->count < x->count) return -1;
  if (y->abort_count > x->abort_count) return 1;
  if (y->abort_count < x->abort_count) return -1;
  return 0;
}

static int cmp_u64_asc(const void *a, const void *b)
{
  uint64_t x = *(const uint64_t *)a;
  uint64_t y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void sj_push_summary_table(lua_State *L, int top_n, int is_active,
                                  uint64_t wall_end, uint64_t cpu_end,
                                  uint64_t gc_end_bytes)
{
  if (top_n <= 0) top_n = 15;
  if (top_n > 100) top_n = 100;

  double dur_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                    ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  double cpu_ms = (g_sjprof.start_wall_ns && cpu_end >= g_sjprof.start_cpu_ns)
                    ? (double)(cpu_end - g_sjprof.start_cpu_ns) / 1e6 : 0.0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end_bytes > peak_bytes) peak_bytes = gc_end_bytes;

  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint64_t total_events = 0, dropped_events = 0;
  uint32_t i, k;
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    total_events += th->ev_count;
    dropped_events += th->ev_dropped;
  }

  lua_createtable(L, 0, 20);
  lua_pushboolean(L, is_active != 0); lua_setfield(L, -2, "active");
  lua_pushboolean(L, sj_prof_cpu_is_coarse()); lua_setfield(L, -2, "coarse_cpu");
  lua_pushstring(L, g_sjprof.proc_name); lua_setfield(L, -2, "proc_name");
  lua_pushstring(L, g_sjprof.label); lua_setfield(L, -2, "label");
  lua_pushnumber(L, dur_ms); lua_setfield(L, -2, "duration_ms");
  lua_pushnumber(L, cpu_ms); lua_setfield(L, -2, "cpu_ms");
  lua_pushnumber(L, dur_ms > 0.0 ? (cpu_ms * 100.0 / dur_ms) : 0.0); lua_setfield(L, -2, "cpu_pct");
  lua_pushnumber(L, (double)total_events); lua_setfield(L, -2, "events");
  lua_pushnumber(L, (double)dropped_events); lua_setfield(L, -2, "dropped_events");
  lua_pushnumber(L, (double)g_sjprof.num_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.total_sample_weight); lua_setfield(L, -2, "sample_weight");
  lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "frame_count");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "alloc_samples");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes); lua_setfield(L, -2, "alloc_total_bytes");
  lua_pushnumber(L, (double)g_sjprof.num_rec_spans); lua_setfield(L, -2, "rec_spans");
  lua_pushnumber(L, (double)g_sjprof.num_evict_diags); lua_setfield(L, -2, "evict_diags");
  lua_pushnumber(L, (double)g_sjprof.num_flush_diags); lua_setfield(L, -2, "flush_diags");

  /* Frame MSPT stats */
  lua_createtable(L, 0, 14);
  if (g_sjprof.num_frames > 0 && g_sjprof.frames) {
    uint64_t *ws = (uint64_t *)malloc((size_t)g_sjprof.num_frames * sizeof(uint64_t));
    uint64_t sum = 0, sum_cpu = 0, sum_lua = 0, sum_gc = 0, sum_jit = 0;
    uint32_t over33 = 0, over100 = 0;
    for (i = 0; i < g_sjprof.num_frames; i++) {
      uint64_t w = g_sjprof.frames[i].wall_ns;
      if (ws) ws[i] = w;
      sum += w;
      sum_cpu += g_sjprof.frames[i].cpu_ns;
      sum_lua += g_sjprof.frames[i].lua_wall_ns;
      sum_gc  += g_sjprof.frames[i].gc_wall_ns;
      sum_jit += g_sjprof.frames[i].jit_wall_ns;
      if (w >= 33333333ULL) over33++;
      if (w >= 100000000ULL) over100++;
    }
    lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "count");
    lua_pushnumber(L, ((double)sum / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "avg_ms");
    lua_pushnumber(L, ((double)sum_cpu / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "cpu_avg_ms");
    lua_pushnumber(L, ((double)sum_lua / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "lua_avg_ms");
    lua_pushnumber(L, ((double)sum_gc / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "gc_avg_ms");
    lua_pushnumber(L, ((double)sum_jit / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "jit_avg_ms");
    lua_pushnumber(L, (double)over33); lua_setfield(L, -2, "over_33ms");
    lua_pushnumber(L, (double)over100); lua_setfield(L, -2, "over_100ms");
    if (ws) {
      qsort(ws, g_sjprof.num_frames, sizeof(uint64_t), cmp_u64_asc);
      uint32_t n = g_sjprof.num_frames;
      lua_pushnumber(L, (double)ws[n / 2] / 1e6); lua_setfield(L, -2, "p50_ms");
      lua_pushnumber(L, (double)ws[(n * 90) / 100] / 1e6); lua_setfield(L, -2, "p90_ms");
      lua_pushnumber(L, (double)ws[(n * 95) / 100] / 1e6); lua_setfield(L, -2, "p95_ms");
      lua_pushnumber(L, (double)ws[(n * 99) / 100] / 1e6); lua_setfield(L, -2, "p99_ms");
      lua_pushnumber(L, (double)ws[n - 1] / 1e6); lua_setfield(L, -2, "max_ms");
      free(ws);
    }
  } else {
    lua_pushnumber(L, 0); lua_setfield(L, -2, "count");
  }
  lua_setfield(L, -2, "frames");

  /* GC stats */
  lua_createtable(L, 0, 26);
  lua_pushnumber(L, (double)g_sjprof.gc_total_wall_ns / 1e6); lua_setfield(L, -2, "total_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_count); lua_setfield(L, -2, "minor_count");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_wall_ns / 1e6); lua_setfield(L, -2, "minor_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_max_ns / 1e6); lua_setfield(L, -2, "minor_max_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed / 1024.0); lua_setfield(L, -2, "minor_freed_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_nursery_scanned); lua_setfield(L, -2, "minor_nursery_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_remset_scanned); lua_setfield(L, -2, "minor_remset_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_remset_bytes / 1024.0); lua_setfield(L, -2, "minor_remset_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_oldweak_scanned); lua_setfield(L, -2, "minor_oldweak_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_oldthreads_scanned); lua_setfield(L, -2, "minor_oldthreads_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_str_dirty_buckets); lua_setfield(L, -2, "minor_str_dirty_buckets");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_bytes); lua_setfield(L, -2, "minor_promoted_bytes");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_bytes / 1024.0); lua_setfield(L, -2, "minor_promoted_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_objs); lua_setfield(L, -2, "minor_promoted_objs");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed_bytes); lua_setfield(L, -2, "minor_freed_bytes");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed_objs); lua_setfield(L, -2, "minor_freed_objs");
  lua_pushnumber(L, (double)g_sjprof.gc_major_step_count); lua_setfield(L, -2, "major_step_count");
  lua_pushnumber(L, (double)g_sjprof.gc_major_step_wall_ns / 1e6); lua_setfield(L, -2, "major_step_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_count); lua_setfield(L, -2, "atomic_count");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_wall_ns / 1e6); lua_setfield(L, -2, "atomic_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_max_ns / 1e6); lua_setfield(L, -2, "atomic_max_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_full_count); lua_setfield(L, -2, "full_count");
  lua_pushnumber(L, (double)g_sjprof.gc_full_wall_ns / 1e6); lua_setfield(L, -2, "full_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_start_bytes / 1024.0); lua_setfield(L, -2, "start_kb");
  lua_pushnumber(L, (double)peak_bytes / 1024.0); lua_setfield(L, -2, "peak_kb");
  lua_pushnumber(L, (double)gc_end_bytes / 1024.0); lua_setfield(L, -2, "end_kb");
  lua_setfield(L, -2, "gc");

  /* JIT stats */
  lua_createtable(L, 0, 44);
  lua_pushnumber(L, (double)g_sjprof.jit_compiles); lua_setfield(L, -2, "compiles");
  lua_pushnumber(L, (double)g_sjprof.jit_side_traces); lua_setfield(L, -2, "side_traces");
  lua_pushnumber(L, (double)g_sjprof.jit_compile_wall_ns / 1e6); lua_setfield(L, -2, "compile_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_compile_max_ns / 1e6); lua_setfield(L, -2, "compile_max_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_aborts); lua_setfield(L, -2, "aborts");
  lua_pushnumber(L, (double)g_sjprof.jit_flushes); lua_setfield(L, -2, "flushes");
  lua_pushnumber(L, (double)g_sjprof.jit_evicts); lua_setfield(L, -2, "evicts");
  lua_pushnumber(L, (double)g_sjprof.jit_evicted_traces); lua_setfield(L, -2, "evicted_traces");
  lua_pushnumber(L, (double)g_sjprof.jit_evicted_mcode_bytes / 1024.0); lua_setfield(L, -2, "evicted_mcode_kb");
  lua_pushnumber(L, (double)g_sjprof.jit_total_exits); lua_setfield(L, -2, "total_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_active_traces); lua_setfield(L, -2, "active_traces");
  /* Recording phase & wasted time */
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_count); lua_setfield(L, -2, "rec_ok_count");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_wall_ns / 1e6); lua_setfield(L, -2, "rec_ok_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_work_ns / 1e6); lua_setfield(L, -2, "rec_ok_work_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_ir); lua_setfield(L, -2, "rec_ok_ir");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_snap); lua_setfield(L, -2, "rec_ok_snap");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_count); lua_setfield(L, -2, "rec_abort_count");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_wall_ns / 1e6); lua_setfield(L, -2, "rec_abort_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_work_ns / 1e6); lua_setfield(L, -2, "rec_abort_work_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_ir); lua_setfield(L, -2, "rec_abort_ir");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_snap); lua_setfield(L, -2, "rec_abort_snap");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_retries); lua_setfield(L, -2, "rec_retries");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_max_abort_ns / 1e6); lua_setfield(L, -2, "rec_max_abort_ms");
  /* SJPIC degradation */
  lua_pushnumber(L, (double)g_sjprof.jit_pic_armed); lua_setfield(L, -2, "pic_armed");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_promoted); lua_setfield(L, -2, "pic_promoted");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_inserts); lua_setfield(L, -2, "pic_inserts");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_full_exits); lua_setfield(L, -2, "pic_full_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_miss_exits); lua_setfield(L, -2, "pic_miss_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_closed_exits); lua_setfield(L, -2, "pic_closed_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_disqual_exits); lua_setfield(L, -2, "pic_disqual_exits");
  /* Eviction & MCode slab failure diagnostics */
  lua_pushnumber(L, (double)g_sjprof.jit_evict_attempts); lua_setfield(L, -2, "evict_attempts");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_failures); lua_setfield(L, -2, "evict_failures");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_reclaim_only); lua_setfield(L, -2, "evict_reclaim_only");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_mcode_attempts); lua_setfield(L, -2, "evict_mcode_attempts");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_mcode_failures); lua_setfield(L, -2, "evict_mcode_failures");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_slabs_picked); lua_setfield(L, -2, "evict_slabs_picked");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_slabs_reclaimed); lua_setfield(L, -2, "evict_slabs_reclaimed");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_exitstub); lua_setfield(L, -2, "evict_blk_exitstub");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_pinned); lua_setfield(L, -2, "evict_blk_pinned");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_pic_stub); lua_setfield(L, -2, "evict_blk_pic_stub");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_cross_link); lua_setfield(L, -2, "evict_blk_cross_link");
  lua_createtable(L, 0, SJ_PROF_FLUSH__MAX);
  for (i = 0; i < SJ_PROF_FLUSH__MAX; i++) {
    if (g_sjprof.jit_flush_reasons[i] > 0) {
      lua_pushnumber(L, (double)g_sjprof.jit_flush_reasons[i]);
      lua_setfield(L, -2, sj_flush_reason_names[i]);
    }
  }
  lua_setfield(L, -2, "flush_reasons");
  lua_setfield(L, -2, "jit");

  /* Allocation Profiler stats */
  lua_createtable(L, 0, 8);
  lua_pushnumber(L, (double)g_sjprof.opt_alloc_bytes); lua_setfield(L, -2, "interval_bytes");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes); lua_setfield(L, -2, "total_bytes");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes / 1024.0); lua_setfield(L, -2, "total_kb");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "stored_samples");
  lua_pushnumber(L, (double)g_sjprof.alloc_dropped_samples); lua_setfield(L, -2, "dropped_samples");
  lua_createtable(L, 0, SJ_PROF_ALLOC__MAX);
  for (i = 0; i < SJ_PROF_ALLOC__MAX; i++) {
    if (g_sjprof.alloc_bytes_by_type[i] > 0 || g_sjprof.alloc_count_by_type[i] > 0) {
      lua_createtable(L, 0, 3);
      lua_pushnumber(L, (double)g_sjprof.alloc_bytes_by_type[i]); lua_setfield(L, -2, "bytes");
      lua_pushnumber(L, (double)g_sjprof.alloc_bytes_by_type[i] / 1024.0); lua_setfield(L, -2, "kb");
      lua_pushnumber(L, (double)g_sjprof.alloc_count_by_type[i]); lua_setfield(L, -2, "samples");
      lua_setfield(L, -2, sj_alloc_type_names[i]);
    }
  }
  lua_setfield(L, -2, "by_type");
  /* Top allocation sites (leaf frame) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.alloc_samples && g_sjprof.num_alloc_samples > 0 && g_sjprof.num_strings > 0) {
    uint32_t ns = g_sjprof.num_strings + 1;
    uint64_t *ab = (uint64_t *)calloc(ns, sizeof(uint64_t));
    uint64_t *ac = (uint64_t *)calloc(ns, sizeof(uint64_t));
    if (ab && ac) {
      for (i = 0; i < g_sjprof.num_alloc_samples; i++) {
        const SJProfAllocSample *as = &g_sjprof.alloc_samples[i];
        if (as->depth == 0 || !g_sjprof.alloc_frames) continue;
        uint32_t leaf = g_sjprof.alloc_frames[as->frame_off + as->depth - 1];
        if (leaf < ns) {
          ab[leaf] += as->bytes;
          ac[leaf] += 1;
        }
      }
      uint32_t nf = 0;
      for (i = 1; i < ns; i++) if (ab[i] > 0) nf++;
      SJFuncHit *ah = nf ? (SJFuncHit *)malloc((size_t)nf * sizeof(SJFuncHit)) : NULL;
      if (ah) {
        uint32_t idx = 0;
        for (i = 1; i < ns; i++) {
          if (ab[i] > 0) {
            ah[idx].name_id = i;
            ah[idx].self_w = ab[i];
            ah[idx].total_w = ac[i];
            idx++;
          }
        }
        qsort(ah, nf, sizeof(SJFuncHit), cmp_fhit_self);
        uint32_t lim = (nf < (uint32_t)top_n) ? nf : (uint32_t)top_n;
        double tb = g_sjprof.alloc_total_bytes ? (double)g_sjprof.alloc_total_bytes : 1.0;
        for (i = 0; i < lim; i++) {
          lua_createtable(L, 0, 5);
          lua_pushstring(L, sj_str_get(ah[i].name_id)); lua_setfield(L, -2, "name");
          lua_pushnumber(L, (double)ah[i].self_w); lua_setfield(L, -2, "bytes");
          lua_pushnumber(L, (double)ah[i].self_w / 1024.0); lua_setfield(L, -2, "kb");
          lua_pushnumber(L, (double)ah[i].self_w * 100.0 / tb); lua_setfield(L, -2, "pct");
          lua_pushnumber(L, (double)ah[i].total_w); lua_setfield(L, -2, "samples");
          lua_rawseti(L, -2, (int)(i + 1));
        }
        free(ah);
      }
    }
    free(ab);
    free(ac);
  }
  lua_setfield(L, -2, "top_sites");
  lua_setfield(L, -2, "alloc");

  /* Async VM state ticks */
  lua_createtable(L, 0, 7);
  uint64_t tot_ticks = 0;
  for (i = 0; i < 6; i++) tot_ticks += g_sjprof.async_vm_ticks[i];
  lua_pushnumber(L, (double)tot_ticks); lua_setfield(L, -2, "total_ticks");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[0]); lua_setfield(L, -2, "jit_native");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[1]); lua_setfield(L, -2, "interp");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[2]); lua_setfield(L, -2, "c_from_lua");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[3]); lua_setfield(L, -2, "gc");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[4]); lua_setfield(L, -2, "jit_compile");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[5]); lua_setfield(L, -2, "cpp_outside_lua");
  lua_setfield(L, -2, "vm_states");

  /* Top Zones (merged across threads, sorted by self_wall_ns) */
  lua_createtable(L, top_n, 0);
  {
    uint32_t cap = 256, nz = 0;
    SJZoneAgg *arr = (SJZoneAgg *)malloc((size_t)cap * sizeof(SJZoneAgg));
    if (arr) {
      for (i = 0; i < nthreads; i++) {
        SJProfThread *th = g_sjprof.threads[i];
        if (!th || !th->zstats) continue;
        for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
          SJProfZoneStat *zs = &th->zstats[k];
          if (zs->name_id == 0) continue;
          uint32_t j, found = 0;
          for (j = 0; j < nz; j++) {
            if (arr[j].name_id == zs->name_id) {
              arr[j].count += zs->count;
              arr[j].total_wall_ns += zs->total_wall_ns;
              arr[j].self_wall_ns += zs->self_wall_ns;
              arr[j].total_cpu_ns += zs->total_cpu_ns;
              arr[j].self_cpu_ns += zs->self_cpu_ns;
              if (zs->max_wall_ns > arr[j].max_wall_ns) arr[j].max_wall_ns = zs->max_wall_ns;
              found = 1;
              break;
            }
          }
          if (!found) {
            if (nz >= cap) {
              cap *= 2;
              SJZoneAgg *na = (SJZoneAgg *)realloc(arr, (size_t)cap * sizeof(SJZoneAgg));
              if (!na) break;
              arr = na;
            }
            arr[nz].name_id = zs->name_id;
            arr[nz].cat = zs->cat;
            arr[nz].count = zs->count;
            arr[nz].total_wall_ns = zs->total_wall_ns;
            arr[nz].self_wall_ns = zs->self_wall_ns;
            arr[nz].total_cpu_ns = zs->total_cpu_ns;
            arr[nz].self_cpu_ns = zs->self_cpu_ns;
            arr[nz].max_wall_ns = zs->max_wall_ns;
            nz++;
          }
        }
      }
      qsort(arr, nz, sizeof(SJZoneAgg), cmp_zagg_self);
      uint32_t lim = (nz < (uint32_t)top_n) ? nz : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        lua_createtable(L, 0, 8);
        lua_pushstring(L, sj_str_get(arr[i].name_id)); lua_setfield(L, -2, "name");
        lua_pushstring(L, sj_cat_name(arr[i].cat)); lua_setfield(L, -2, "cat");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "calls");
        lua_pushnumber(L, (double)arr[i].total_wall_ns / 1e6); lua_setfield(L, -2, "total_ms");
        lua_pushnumber(L, (double)arr[i].self_wall_ns / 1e6); lua_setfield(L, -2, "self_ms");
        if (!sj_prof_cpu_is_coarse()) {
          lua_pushnumber(L, (double)arr[i].total_cpu_ns / 1e6); lua_setfield(L, -2, "cpu_ms");
          lua_pushnumber(L, (double)arr[i].self_cpu_ns / 1e6); lua_setfield(L, -2, "self_cpu_ms");
        }
        lua_pushnumber(L, (double)arr[i].max_wall_ns / 1e6); lua_setfield(L, -2, "max_ms");
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_zones");

  /* Top Sampled Lua Functions */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.samples && g_sjprof.num_samples > 0 && g_sjprof.num_strings > 0) {
    uint32_t ns = g_sjprof.num_strings + 1;
    uint64_t *self_w = (uint64_t *)calloc(ns, sizeof(uint64_t));
    uint64_t *tot_w  = (uint64_t *)calloc(ns, sizeof(uint64_t));
    if (self_w && tot_w) {
      for (i = 0; i < g_sjprof.num_samples; i++) {
        const SJProfSample *sp = &g_sjprof.samples[i];
        if (sp->depth == 0) continue;
        uint32_t leaf = g_sjprof.sample_frames[sp->frame_off + sp->depth - 1];
        if (leaf < ns) self_w[leaf] += sp->weight;
        uint32_t d;
        for (d = 0; d < sp->depth; d++) {
          uint32_t fid = g_sjprof.sample_frames[sp->frame_off + d];
          /* Avoid double-counting recursive frames in same sample */
          uint32_t prev, dup = 0;
          for (prev = 0; prev < d; prev++) {
            if (g_sjprof.sample_frames[sp->frame_off + prev] == fid) { dup = 1; break; }
          }
          if (!dup && fid < ns) tot_w[fid] += sp->weight;
        }
      }
      uint32_t nf = 0;
      for (i = 1; i < ns; i++) if (self_w[i] > 0 || tot_w[i] > 0) nf++;
      SJFuncHit *fh = nf ? (SJFuncHit *)malloc((size_t)nf * sizeof(SJFuncHit)) : NULL;
      if (fh) {
        uint32_t idx = 0;
        for (i = 1; i < ns; i++) {
          if (self_w[i] > 0 || tot_w[i] > 0) {
            fh[idx].name_id = i;
            fh[idx].self_w = self_w[i];
            fh[idx].total_w = tot_w[i];
            idx++;
          }
        }
        qsort(fh, nf, sizeof(SJFuncHit), cmp_fhit_self);
        uint32_t lim = (nf < (uint32_t)top_n) ? nf : (uint32_t)top_n;
        double tw = g_sjprof.total_sample_weight ? (double)g_sjprof.total_sample_weight : 1.0;
        for (i = 0; i < lim; i++) {
          lua_createtable(L, 0, 5);
          lua_pushstring(L, sj_str_get(fh[i].name_id)); lua_setfield(L, -2, "name");
          lua_pushnumber(L, (double)fh[i].self_w); lua_setfield(L, -2, "self_samples");
          lua_pushnumber(L, (double)fh[i].self_w * 100.0 / tw); lua_setfield(L, -2, "self_pct");
          lua_pushnumber(L, (double)fh[i].total_w); lua_setfield(L, -2, "total_samples");
          lua_pushnumber(L, (double)fh[i].total_w * 100.0 / tw); lua_setfield(L, -2, "total_pct");
          lua_rawseti(L, -2, (int)(i + 1));
        }
        free(fh);
      }
    }
    free(self_w);
    free(tot_w);
  }
  lua_setfield(L, -2, "top_lua");

  /* Top JIT Aborts */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.aborts) {
    uint32_t na = 0;
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
      if (g_sjprof.aborts[i].count > 0) na++;
    SJProfAbortEntry *arr = na ? (SJProfAbortEntry *)malloc((size_t)na * sizeof(SJProfAbortEntry)) : NULL;
    if (arr) {
      uint32_t idx = 0;
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
        if (g_sjprof.aborts[i].count > 0) arr[idx++] = g_sjprof.aborts[i];
      qsort(arr, na, sizeof(SJProfAbortEntry), cmp_abort_cnt);
      uint32_t lim = (na < (uint32_t)top_n) ? na : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        lua_createtable(L, 0, 8);
        lua_pushstring(L, sj_str_get(arr[i].loc_str_id)); lua_setfield(L, -2, "loc");
        lua_pushstring(L, sj_str_get(arr[i].reason_str_id)); lua_setfield(L, -2, "reason");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "count");
        lua_pushnumber(L, (double)arr[i].wasted_wall_ns / 1e6); lua_setfield(L, -2, "wasted_ms");
        lua_pushnumber(L, (double)arr[i].wasted_work_ns / 1e6); lua_setfield(L, -2, "wasted_work_ms");
        lua_pushnumber(L, (double)arr[i].wasted_ir); lua_setfield(L, -2, "wasted_ir");
        lua_pushnumber(L, (double)arr[i].wasted_snap); lua_setfield(L, -2, "wasted_snap");
        lua_pushnumber(L, (double)arr[i].retries); lua_setfield(L, -2, "retries");
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_aborts");

  /* Top Trace Exits */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.texits) {
    uint32_t nt = 0;
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
      if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) nt++;
    SJProfTExitEntry *arr = nt ? (SJProfTExitEntry *)malloc((size_t)nt * sizeof(SJProfTExitEntry)) : NULL;
    if (arr) {
      uint32_t idx = 0;
      for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
        if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) arr[idx++] = g_sjprof.texits[i];
      qsort(arr, nt, sizeof(SJProfTExitEntry), cmp_texit_cnt);
      uint32_t lim = (nt < (uint32_t)top_n) ? nt : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        uint8_t st = (arr[i].exit_state < SJ_PROF_EXIT__MAX) ? arr[i].exit_state : 0;
        lua_createtable(L, 0, 12);
        lua_pushnumber(L, (double)arr[i].traceno); lua_setfield(L, -2, "trace");
        lua_pushnumber(L, (double)arr[i].exitno); lua_setfield(L, -2, "exitno");
        lua_pushstring(L, sj_str_get(arr[i].snap_loc_str_id)); lua_setfield(L, -2, "loc");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "count");
        lua_pushstring(L, sj_exit_state_names[st]); lua_setfield(L, -2, "state");
        lua_pushnumber(L, (double)arr[i].pic_kind); lua_setfield(L, -2, "pic_kind");
        lua_pushboolean(L, arr[i].pic_has_stub != 0); lua_setfield(L, -2, "pic_has_stub");
        lua_pushnumber(L, (double)arr[i].pic_count); lua_setfield(L, -2, "pic_count");
        lua_pushnumber(L, (double)arr[i].distinct_keys); lua_setfield(L, -2, "distinct_keys");
        lua_pushboolean(L, arr[i].key_overflow != 0); lua_setfield(L, -2, "key_overflow");
        lua_pushnumber(L, (double)arr[i].abort_count); lua_setfield(L, -2, "abort_count");
        if (arr[i].last_abort_reason_id) {
          lua_pushstring(L, sj_str_get(arr[i].last_abort_reason_id));
          lua_setfield(L, -2, "last_abort");
        }
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_texits");

  /* Eviction Diagnostic Log (up to top_n entries) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.evict_diags && g_sjprof.num_evict_diags > 0) {
    uint32_t lim = (g_sjprof.num_evict_diags < (uint32_t)top_n)
                     ? g_sjprof.num_evict_diags : (uint32_t)top_n;
    for (i = 0; i < lim; i++) {
      const SJProfEvictRecord *er = &g_sjprof.evict_diags[i];
      const char *fs = (er->fail_stage <= SJ_PROF_EVICT_RECLAIM_ONLY)
                         ? sj_evict_stage_names[er->fail_stage] : "unknown";
      lua_createtable(L, 0, 16);
      lua_pushboolean(L, er->need_mcode != 0); lua_setfield(L, -2, "need_mcode");
      lua_pushboolean(L, er->succeeded != 0); lua_setfield(L, -2, "succeeded");
      lua_pushstring(L, fs); lua_setfield(L, -2, "fail_stage");
      lua_pushnumber(L, (double)er->dur_ns / 1e6); lua_setfield(L, -2, "dur_ms");
      lua_pushnumber(L, (double)er->live_traces); lua_setfield(L, -2, "live_traces");
      lua_pushnumber(L, (double)er->evicted_traces); lua_setfield(L, -2, "evicted_traces");
      lua_pushnumber(L, (double)er->total_slabs); lua_setfield(L, -2, "total_slabs");
      lua_pushnumber(L, (double)er->reclaimable_slabs); lua_setfield(L, -2, "reclaimable_slabs");
      lua_pushnumber(L, (double)er->picked_slabs); lua_setfield(L, -2, "picked_slabs");
      lua_pushnumber(L, (double)er->reclaimed_slabs); lua_setfield(L, -2, "reclaimed_slabs");
      lua_pushnumber(L, (double)er->blk_exitstub); lua_setfield(L, -2, "blk_exitstub");
      lua_pushnumber(L, (double)er->blk_pinned); lua_setfield(L, -2, "blk_pinned");
      lua_pushnumber(L, (double)er->blk_pic_stub); lua_setfield(L, -2, "blk_pic_stub");
      lua_pushnumber(L, (double)er->blk_cross_link); lua_setfield(L, -2, "blk_cross_link");
      lua_pushnumber(L, (double)er->mcode_before / 1024.0); lua_setfield(L, -2, "mcode_before_kb");
      lua_pushnumber(L, (double)er->mcode_after / 1024.0); lua_setfield(L, -2, "mcode_after_kb");
      lua_rawseti(L, -2, (int)(i + 1));
    }
  }
  lua_setfield(L, -2, "evict_log");

  /* Flush Diagnostic Log (up to top_n entries) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.flush_diags && g_sjprof.num_flush_diags > 0) {
    uint32_t lim = (g_sjprof.num_flush_diags < (uint32_t)top_n)
                     ? g_sjprof.num_flush_diags : (uint32_t)top_n;
    for (i = 0; i < lim; i++) {
      const SJProfFlushRecord *fr = &g_sjprof.flush_diags[i];
      const char *rn = (fr->reason < SJ_PROF_FLUSH__MAX)
                         ? sj_flush_reason_names[fr->reason] : "unknown";
      lua_createtable(L, 0, 6);
      lua_pushstring(L, rn); lua_setfield(L, -2, "reason");
      lua_pushnumber(L, (double)fr->prev_traces); lua_setfield(L, -2, "prev_traces");
      lua_pushnumber(L, (double)fr->mcode_bytes / 1024.0); lua_setfield(L, -2, "mcode_kb");
      lua_pushnumber(L, (double)fr->total_slabs); lua_setfield(L, -2, "total_slabs");
      lua_pushnumber(L, (double)fr->slabs_exitstub); lua_setfield(L, -2, "slabs_exitstub");
      lua_pushnumber(L, (double)fr->slabs_pic_stub); lua_setfield(L, -2, "slabs_pic_stub");
      lua_rawseti(L, -2, (int)(i + 1));
    }
  }
  lua_setfield(L, -2, "flush_log");
}

/* ---- Lua Module API: starvejit.profiler.* ------------------------------- */

static int l_prof_start(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  uint32_t sample_us = SJ_PROF_DEFAULT_SAMPLE_US;
  uint8_t sample_mode = 'z';
  uint32_t max_events = SJ_PROF_DEFAULT_MAX_EVENTS;
  uint64_t min_zone_ns = 0;
  uint8_t ring = 0, zones = 1, vm = 1, frames = 1;
  uint32_t alloc_bytes = SJ_PROF_DEFAULT_ALLOC_BYTES;
  int alloc_bytes_explicit = 0;
  int observer = LUA_NOREF;
  char label_buf[64];
  char fz_buf[64];
  const char *label = NULL;
  const char *frame_zone = NULL;
  label_buf[0] = '\0';
  fz_buf[0] = '\0';

  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "sample_us");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v)) {
        if (v <= 0.0) {
          sample_us = 0u;
        } else if (v < (double)SJ_PROF_MIN_SAMPLE_US) {
          sample_us = SJ_PROF_MIN_SAMPLE_US;
        } else if (v > (double)SJ_PROF_MAX_SAMPLE_US) {
          sample_us = SJ_PROF_MAX_SAMPLE_US;
        } else {
          sample_us = (uint32_t)v;
        }
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "mode");
    if (lua_isstring(L, -1)) {
      const char *m = lua_tostring(L, -1);
      if (m && (m[0] == 'z' || m[0] == 'f' || m[0] == 'l'))
        sample_mode = (uint8_t)m[0];
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "max_events");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v) && v >= 16.0) {
        max_events = (v > (double)SJ_PROF_MAX_EVENTS_LIMIT)
                       ? SJ_PROF_MAX_EVENTS_LIMIT : (uint32_t)v;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "min_zone_ns");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v) && v > 0.0)
        min_zone_ns = (v > 1e18) ? 1000000000000000000ULL : (uint64_t)v;
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "ring");
    if (!lua_isnil(L, -1)) ring = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "zones");
    if (!lua_isnil(L, -1)) zones = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "vm");
    if (!lua_isnil(L, -1)) vm = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "frames");
    if (!lua_isnil(L, -1)) frames = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "alloc_bytes");
    if (lua_isboolean(L, -1)) {
      alloc_bytes_explicit = 1;
      alloc_bytes = lua_toboolean(L, -1) ? SJ_PROF_DEFAULT_ALLOC_BYTES : 0u;
    } else if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v)) {
        alloc_bytes_explicit = 1;
        if (v <= 0.0)
          alloc_bytes = 0u;
        else if (v < (double)SJ_PROF_MIN_ALLOC_BYTES)
          alloc_bytes = SJ_PROF_MIN_ALLOC_BYTES;
        else if (v > (double)SJ_PROF_MAX_ALLOC_BYTES)
          alloc_bytes = SJ_PROF_MAX_ALLOC_BYTES;
        else
          alloc_bytes = (uint32_t)v;
      }
    }
    lua_pop(L, 1);

    /* Copy string options BEFORE lua_pop so __index/GC cannot collect them! */
    lua_getfield(L, 1, "label");
    if (lua_isstring(L, -1)) {
      const char *s = lua_tostring(L, -1);
      if (s) {
        snprintf(label_buf, sizeof(label_buf), "%s", s);
        label = label_buf;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "frame_zone");
    if (lua_isstring(L, -1)) {
      const char *s = lua_tostring(L, -1);
      if (s) {
        snprintf(fz_buf, sizeof(fz_buf), "%s", s);
        frame_zone = fz_buf;
      }
    }
    lua_pop(L, 1);
  }

  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "network_observer");
    if (lua_isfunction(L, -1))
      observer = luaL_ref(L, LUA_REGISTRYINDEX);
    else
      lua_pop(L, 1);
  }
  if (!alloc_bytes_explicit && !vm)
    alloc_bytes = 0u;

  sj_start_internal(L, sample_us, sample_mode, max_events, min_zone_ns,
                    ring, zones, vm, frames, alloc_bytes, label, frame_zone);
  if (observer > 0) {
    SJProfThread *th = sj_prof_get_thread();
    g_sjprof.network_observer = observer;
    if (th) g_sjprof.network_zone_id = sj_str_intern_cstr(th, "cNetworkManager::Update");
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_stop(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  const char *out_path = luaL_optstring(L, 1, NULL);
  sj_stop_internal(L);

  if (out_path && out_path[0]) {
    char errbuf[256];
    if (!sj_dump_auto(out_path, g_sjprof.stop_wall_ns, g_sjprof.stop_cpu_ns,
                      g_sjprof.gc_end_bytes, errbuf, sizeof(errbuf))) {
      lua_pushnil(L);
      lua_pushstring(L, errbuf);
      return 2;
    }
  }
  sj_push_summary_table(L, 15, 0, g_sjprof.stop_wall_ns, g_sjprof.stop_cpu_ns,
                        g_sjprof.gc_end_bytes);
  lua_pushinteger(L, g_sjprof.observer_errors);
  lua_setfield(L, -2, "observer_errors");
  if (g_sjprof.budget_intervals) {
    lua_createtable(L, 0, 5);
    lua_pushnumber(L, (double)g_sjprof.budget_intervals);
    lua_setfield(L, -2, "intervals");
    lua_pushnumber(L, (double)g_sjprof.budget_overruns);
    lua_setfield(L, -2, "overruns");
    lua_pushnumber(L, (double)g_sjprof.budget_limit_ns);
    lua_setfield(L, -2, "limit_ns");
    lua_pushnumber(L, (double)g_sjprof.budget_max_ns);
    lua_setfield(L, -2, "max_ns");
    lua_pushnumber(L, (double)g_sjprof.budget_total_ns);
    lua_setfield(L, -2, "total_ns");
    lua_setfield(L, -2, "compile_budget");
  }
  return 1;
}

static int l_prof_dump(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  const char *out_path = luaL_checkstring(L, 1);
  char errbuf[256];
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  int ok = sj_dump_auto(out_path, wall_end, cpu_end, gc_end, errbuf, sizeof(errbuf));
  sj_resume_after_snapshot(was_active);
  if (!ok) {
    lua_pushnil(L);
    lua_pushstring(L, errbuf);
    return 2;
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_status(lua_State *L)
{
  int active = (sj_load_acq(&g_sjprof.active) != 0);
  uint64_t wall_end = active ? sj_wall_ns() : g_sjprof.stop_wall_ns;
  double elapsed_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                        ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint64_t events = 0, dropped = 0;
  uint32_t i;
  for (i = 0; i < nthreads; i++) {
    if (g_sjprof.threads[i]) {
      events += g_sjprof.threads[i]->ev_count;
      dropped += g_sjprof.threads[i]->ev_dropped;
    }
  }
  global_State *g = G(L);
  lua_createtable(L, 0, 16);
  lua_pushboolean(L, active); lua_setfield(L, -2, "active");
  lua_pushboolean(L, g_sjprof.has_data != 0); lua_setfield(L, -2, "has_data");
  lua_pushnumber(L, elapsed_ms); lua_setfield(L, -2, "elapsed_ms");
  lua_pushnumber(L, (double)events); lua_setfield(L, -2, "events");
  lua_pushnumber(L, (double)dropped); lua_setfield(L, -2, "dropped");
  lua_pushnumber(L, (double)g_sjprof.num_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "alloc_samples");
  lua_pushnumber(L, (double)g_sjprof.opt_alloc_bytes); lua_setfield(L, -2, "alloc_bytes");
  lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "frames");
  lua_pushnumber(L, (double)nthreads); lua_setfield(L, -2, "threads");
  lua_pushnumber(L, (double)g_sjprof.opt_sample_us); lua_setfield(L, -2, "sample_us");
  {
    char mbuf[2] = { g_sjprof.opt_sample_mode ? (char)g_sjprof.opt_sample_mode : 'z', '\0' };
    lua_pushstring(L, mbuf); lua_setfield(L, -2, "mode");
  }
  lua_pushnumber(L, (double)g->gc.total / 1024.0); lua_setfield(L, -2, "heap_kb");
#if LJ_HASJIT
  lua_pushnumber(L, (double)G2J(g)->szallmcarea / 1024.0); lua_setfield(L, -2, "mcode_kb");
#else
  lua_pushnumber(L, 0); lua_setfield(L, -2, "mcode_kb");
#endif
  lua_pushnumber(L, (double)g_sjprof.jit_active_traces); lua_setfield(L, -2, "traces");
  return 1;
}

static int sj_opt_top_n(lua_State *L, int idx, int def_val)
{
  if (lua_isnoneornil(L, idx)) return def_val;
  double v = luaL_checknumber(L, idx);
  if (!isfinite(v) || v < 1.0) return def_val;
  if (v > 100.0) return 100;
  return (int)v;
}

static int l_prof_summary(lua_State *L)
{
  int top_n = sj_opt_top_n(L, 1, 15);
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  sj_push_summary_table(L, top_n, was_active, wall_end, cpu_end, gc_end);
  sj_resume_after_snapshot(was_active);
  return 1;
}

static int l_prof_format_summary(lua_State *L)
{
  int top_n = lua_istable(L, 1) ? sj_opt_top_n(L, 2, 10)
                                : sj_opt_top_n(L, 1, 10);
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  luaL_Buffer b;
  char line[256];
  double dur_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                    ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  double cpu_ms = (g_sjprof.start_wall_ns && cpu_end >= g_sjprof.start_cpu_ns)
                    ? (double)(cpu_end - g_sjprof.start_cpu_ns) / 1e6 : 0.0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end > peak_bytes) peak_bytes = gc_end;

  luaL_buffinit(L, &b);
  snprintf(line, sizeof(line),
           "[StarveJIT Profiler] %s (%s) wall=%.1fms cpu=%.1fms (%.1f%%) frames=%u samples=%u\n",
           g_sjprof.proc_name, g_sjprof.label[0] ? g_sjprof.label : "default",
           dur_ms, cpu_ms, dur_ms > 0.0 ? cpu_ms * 100.0 / dur_ms : 0.0,
           g_sjprof.num_frames, g_sjprof.num_samples);
  luaL_addstring(&b, line);
  snprintf(line, sizeof(line),
           "  GC: total=%.2fms minor=%llu(%.2fms,max=%.2fms) atomic=%llu(%.2fms) full=%llu(%.2fms) heap=%.0f->%.0fKB(peak %.0fKB)\n",
           (double)g_sjprof.gc_total_wall_ns / 1e6,
           (unsigned long long)g_sjprof.gc_minor_count, (double)g_sjprof.gc_minor_wall_ns / 1e6,
           (double)g_sjprof.gc_minor_max_ns / 1e6,
           (unsigned long long)g_sjprof.gc_atomic_count, (double)g_sjprof.gc_atomic_wall_ns / 1e6,
           (unsigned long long)g_sjprof.gc_full_count, (double)g_sjprof.gc_full_wall_ns / 1e6,
           (double)g_sjprof.gc_start_bytes / 1024.0, (double)gc_end / 1024.0,
           (double)peak_bytes / 1024.0);
  luaL_addstring(&b, line);
  if (g_sjprof.gc_minor_count > 0) {
    snprintf(line, sizeof(line),
             "    Minor GC internals: nursery_scan=%llu remset_scan=%llu(%.1fKB) promoted=%.1fKB(%llu) freed=%.1fKB(%llu)\n",
             (unsigned long long)g_sjprof.gc_minor_nursery_scanned,
             (unsigned long long)g_sjprof.gc_minor_remset_scanned,
             (double)g_sjprof.gc_minor_remset_bytes / 1024.0,
             (double)g_sjprof.gc_minor_promoted_bytes / 1024.0,
             (unsigned long long)g_sjprof.gc_minor_promoted_objs,
             (double)g_sjprof.gc_minor_freed_bytes / 1024.0,
             (unsigned long long)g_sjprof.gc_minor_freed_objs);
    luaL_addstring(&b, line);
  }
  snprintf(line, sizeof(line),
           "  JIT: compiles=%u(side=%u,%.2fms,max=%.2fms) aborts=%u flushes=%u evicts=%u(fail=%llu) exits=%llu active=%u\n",
           g_sjprof.jit_compiles, g_sjprof.jit_side_traces,
           (double)g_sjprof.jit_compile_wall_ns / 1e6, (double)g_sjprof.jit_compile_max_ns / 1e6,
           g_sjprof.jit_aborts, g_sjprof.jit_flushes, g_sjprof.jit_evicts,
           (unsigned long long)g_sjprof.jit_evict_failures,
           (unsigned long long)g_sjprof.jit_total_exits, g_sjprof.jit_active_traces);
  luaL_addstring(&b, line);
  if (g_sjprof.jit_rec_ok_count > 0 || g_sjprof.jit_rec_abort_count > 0 ||
      g_sjprof.jit_pic_armed > 0 || g_sjprof.jit_pic_full_exits > 0) {
    snprintf(line, sizeof(line),
             "    JIT Rec: ok=%llu(%.2fms,work=%.2fms) abort=%llu(%.2fms,work=%.2fms,ir=%llu,snap=%llu,retry=%llu) PIC(arm=%llu,prom=%llu,full=%llu,miss=%llu)\n",
             (unsigned long long)g_sjprof.jit_rec_ok_count,
             (double)g_sjprof.jit_rec_ok_wall_ns / 1e6,
             (double)g_sjprof.jit_rec_ok_work_ns / 1e6,
             (unsigned long long)g_sjprof.jit_rec_abort_count,
             (double)g_sjprof.jit_rec_abort_wall_ns / 1e6,
             (double)g_sjprof.jit_rec_abort_work_ns / 1e6,
             (unsigned long long)g_sjprof.jit_rec_abort_ir,
             (unsigned long long)g_sjprof.jit_rec_abort_snap,
             (unsigned long long)g_sjprof.jit_rec_retries,
             (unsigned long long)g_sjprof.jit_pic_armed,
             (unsigned long long)g_sjprof.jit_pic_promoted,
             (unsigned long long)g_sjprof.jit_pic_full_exits,
             (unsigned long long)g_sjprof.jit_pic_miss_exits);
    luaL_addstring(&b, line);
  }
  if (g_sjprof.alloc_total_bytes > 0) {
    snprintf(line, sizeof(line),
             "  Alloc: %.1fKB sampled (%llu samples @ %uB/sample)\n",
             (double)g_sjprof.alloc_total_bytes / 1024.0,
             (unsigned long long)g_sjprof.alloc_total_samples,
             g_sjprof.opt_alloc_bytes);
    luaL_addstring(&b, line);
  }

  /* Append top zones from main/all threads */
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t cap = 256, nz = 0, i, k;
  SJZoneAgg *arr = (SJZoneAgg *)malloc((size_t)cap * sizeof(SJZoneAgg));
  if (arr) {
    for (i = 0; i < nthreads; i++) {
      SJProfThread *th = g_sjprof.threads[i];
      if (!th || !th->zstats) continue;
      for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
        SJProfZoneStat *zs = &th->zstats[k];
        if (zs->name_id == 0) continue;
        uint32_t j, found = 0;
        for (j = 0; j < nz; j++) {
          if (arr[j].name_id == zs->name_id) {
            arr[j].count += zs->count;
            arr[j].total_wall_ns += zs->total_wall_ns;
            arr[j].self_wall_ns += zs->self_wall_ns;
            arr[j].total_cpu_ns += zs->total_cpu_ns;
            arr[j].self_cpu_ns += zs->self_cpu_ns;
            if (zs->max_wall_ns > arr[j].max_wall_ns) arr[j].max_wall_ns = zs->max_wall_ns;
            found = 1; break;
          }
        }
        if (!found) {
          if (nz >= cap) {
            cap *= 2;
            SJZoneAgg *na = (SJZoneAgg *)realloc(arr, (size_t)cap * sizeof(SJZoneAgg));
            if (!na) break;
            arr = na;
          }
          arr[nz].name_id = zs->name_id; arr[nz].cat = zs->cat;
          arr[nz].count = zs->count; arr[nz].total_wall_ns = zs->total_wall_ns;
          arr[nz].self_wall_ns = zs->self_wall_ns; arr[nz].total_cpu_ns = zs->total_cpu_ns;
          arr[nz].self_cpu_ns = zs->self_cpu_ns; arr[nz].max_wall_ns = zs->max_wall_ns;
          nz++;
        }
      }
    }
    qsort(arr, nz, sizeof(SJZoneAgg), cmp_zagg_self);
    uint32_t lim = (nz < (uint32_t)top_n) ? nz : (uint32_t)top_n;
    if (lim > 0) luaL_addstring(&b, "  Top Zones (by self wall):\n");
    for (i = 0; i < lim; i++) {
      double tot_w = (double)arr[i].total_wall_ns / 1e6;
      double slf_w = (double)arr[i].self_wall_ns / 1e6;
      if (sj_prof_cpu_is_coarse()) {
        snprintf(line, sizeof(line),
                 "    %-34s self=%7.2fms total=%7.2fms cpu=      n/a calls=%llu max=%.2fms\n",
                 sj_str_get(arr[i].name_id), slf_w, tot_w,
                 (unsigned long long)arr[i].count, (double)arr[i].max_wall_ns / 1e6);
      } else {
        double tot_c = (double)arr[i].total_cpu_ns / 1e6;
        snprintf(line, sizeof(line),
                 "    %-34s self=%7.2fms total=%7.2fms cpu=%7.2fms calls=%llu max=%.2fms\n",
                 sj_str_get(arr[i].name_id), slf_w, tot_w, tot_c,
                 (unsigned long long)arr[i].count, (double)arr[i].max_wall_ns / 1e6);
      }
      luaL_addstring(&b, line);
    }
    free(arr);
  }
  luaL_pushresult(&b);
  sj_resume_after_snapshot(was_active);
  return 1;
}

static int l_prof_push(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  starvejit_profiler_zone_push(name, NULL, 0, SJ_PROF_CAT_USER);
  return 0;
}

static int l_prof_pop(lua_State *L)
{
  UNUSED(L);
  starvejit_profiler_zone_pop();
  return 0;
}

static int l_prof_mark(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  const char *detail = luaL_optstring(L, 2, NULL);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  SJProfThread *th = sj_prof_get_thread();
  if (!th) return 0;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint64_t now = sj_wall_ns();
    SJProfEvent ev;
    ev.ts_ns = (now >= g_sjprof.start_wall_ns) ? (now - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, name);
    ev.arg_id = detail ? sj_str_intern_cstr(th, detail) : 0;
    ev.aux = 0;
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_INSTANT;
    ev.cat = SJ_PROF_CAT_USER;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
  return 0;
}

static int l_prof_counter(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  float val = (float)luaL_checknumber(L, 2);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  SJProfThread *th = sj_prof_get_thread();
  if (!th) return 0;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint64_t now = sj_wall_ns();
    SJProfEvent ev;
    ev.ts_ns = (now >= g_sjprof.start_wall_ns) ? (now - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, name);
    ev.arg_id = 0;
    memcpy(&ev.aux, &val, sizeof(ev.aux));
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_COUNTER;
    ev.cat = SJ_PROF_CAT_USER;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
  return 0;
}

static int l_prof_frame(lua_State *L)
{
  UNUSED(L);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  uint64_t now_wall = sj_wall_ns();
  uint64_t now_cpu  = sj_prof_thread_cpu_ns();
  uint64_t dw = (now_wall >= g_sjprof.last_manual_frame_wall_ns)
                  ? (now_wall - g_sjprof.last_manual_frame_wall_ns) : 0;
  uint64_t dc = (now_cpu >= g_sjprof.last_manual_frame_cpu_ns)
                  ? (now_cpu - g_sjprof.last_manual_frame_cpu_ns) : 0;
  g_sjprof.last_manual_frame_wall_ns = now_wall;
  g_sjprof.last_manual_frame_cpu_ns  = now_cpu;
  sj_record_frame_snapshot(now_wall, dw, dc);
  return 0;
}

static int l_prof_reset(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  if (sj_load_acq(&g_sjprof.active))
    sj_stop_internal(L);
  sj_free_session_buffers();
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_clock_ns(lua_State *L)
{
  sj_platform_init();
  lua_pushnumber(L, (lua_Number)sj_wall_ns());
  return 1;
}

static int l_prof_cpu_ns(lua_State *L)
{
  sj_platform_init();
  lua_pushnumber(L, (lua_Number)sj_prof_thread_cpu_ns());
  return 1;
}

static const luaL_Reg sj_profiler_funcs[] = {
  { "start",          l_prof_start },
  { "stop",           l_prof_stop },
  { "dump",           l_prof_dump },
  { "status",         l_prof_status },
  { "summary",        l_prof_summary },
  { "format_summary", l_prof_format_summary },
  { "push",           l_prof_push },
  { "pop",            l_prof_pop },
  { "mark",           l_prof_mark },
  { "counter",        l_prof_counter },
  { "frame",          l_prof_frame },
  { "reset",          l_prof_reset },
  { "clock_ns",       l_prof_clock_ns },
  { "cpu_ns",         l_prof_cpu_ns },
  { NULL, NULL }
};

int sj_profiler_open(lua_State *L)
{
  sj_platform_init();
  lua_createtable(L, 0, 14);
  const luaL_Reg *r;
  for (r = sj_profiler_funcs; r->name; r++) {
    lua_pushcfunction(L, r->func);
    lua_setfield(L, -2, r->name);
  }
  return 1;
}
