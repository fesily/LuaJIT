/* ---- Binary (.sjprof v2) Writer ----------------------------------------- */

static void wr_u8(FILE *fp, uint8_t v)   { fwrite(&v, 1, 1, fp); }
static void wr_u16(FILE *fp, uint16_t v) { fwrite(&v, 2, 1, fp); }
static void wr_u32(FILE *fp, uint32_t v) { fwrite(&v, 4, 1, fp); }
static void wr_u64(FILE *fp, uint64_t v) { fwrite(&v, 8, 1, fp); }

static uint32_t sj_thread_zstat_count(const SJProfThread *th)
{
  uint32_t nz = 0, k;
  if (!th || !th->zstats) return 0;
  for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++)
    if (th->zstats[k].name_id != 0) nz++;
  return nz;
}

static int sj_write_sjprof(const char *path, uint64_t wall_end, uint64_t cpu_end,
                           uint64_t gc_end_bytes, char *errbuf, size_t errsz)
{
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    snprintf(errbuf, errsz, "cannot open '%s' for writing", path);
    return 0;
  }
  char *io_buf = (char *)malloc(65536);
  if (io_buf) setvbuf(fp, io_buf, _IOFBF, 65536);

  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t active_threads = 0, i;
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (th && (th->ev_count > 0 || th->is_main || sj_thread_zstat_count(th) > 0))
      active_threads++;
  }

  /* Count populated tables */
  uint32_t num_traces = 0, num_aborts = 0, num_texits = 0, num_azones = 0;
  if (g_sjprof.trace_meta) {
    for (i = 1; i < SJ_PROF_MAX_TRACES; i++) {
      if (g_sjprof.trace_meta[i].seen ||
          (g_sjprof.trace_timer_hits && g_sjprof.trace_timer_hits[i] > 0))
        num_traces++;
    }
  }
  if (g_sjprof.aborts) {
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
      if (g_sjprof.aborts[i].count > 0) num_aborts++;
  }
  if (g_sjprof.texits) {
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
      if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) num_texits++;
  }
  if (g_sjprof.async_zones) {
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++)
      if (g_sjprof.async_zones[i].ticks > 0) num_azones++;
  }

  uint64_t dur_wall = (wall_end >= g_sjprof.start_wall_ns) ? (wall_end - g_sjprof.start_wall_ns) : 0;
  uint64_t dur_cpu  = (cpu_end  >= g_sjprof.start_cpu_ns)  ? (cpu_end  - g_sjprof.start_cpu_ns)  : 0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end_bytes > peak_bytes) peak_bytes = gc_end_bytes;

  /* 1. Header */
  fwrite("SJPROF01", 1, 8, fp);
  wr_u32(fp, 2u); /* version 2 (Sections 1..9 identical to v1 + Section 10 extended diagnostics) */
  wr_u32(fp, sj_prof_cpu_is_coarse() ? SJ_PROF_FLAG_COARSE_CPU : 0u); /* flags */
  wr_u64(fp, g_sjprof.start_realtime_ns);
  wr_u64(fp, dur_wall);
  wr_u64(fp, dur_cpu);
  wr_u64(fp, (uint64_t)g_sjprof.exe_base);
  wr_u32(fp, sj_get_pid());
  wr_u32(fp, g_sjprof.opt_sample_us);
  wr_u8(fp, g_sjprof.opt_sample_mode);
#ifdef _WIN32
  wr_u8(fp, 1u);
#else
  wr_u8(fp, 0u);
#endif
  wr_u8(fp, g_sjprof.jit_enabled_at_start);
  wr_u8(fp, 0u);
  fwrite(g_sjprof.proc_name, 1, 64, fp);
  fwrite(g_sjprof.label, 1, 64, fp);

  /* Section counts */
  wr_u32(fp, g_sjprof.num_strings);
  wr_u32(fp, active_threads);
  wr_u32(fp, g_sjprof.num_frames);
  wr_u32(fp, g_sjprof.num_samples);
  wr_u32(fp, num_traces);
  wr_u32(fp, num_aborts);
  wr_u32(fp, num_texits);
  wr_u32(fp, num_azones);

  /* Summary aggregate block */
  wr_u64(fp, g_sjprof.gc_total_wall_ns);
  wr_u64(fp, g_sjprof.gc_minor_count);
  wr_u64(fp, g_sjprof.gc_minor_wall_ns);
  wr_u64(fp, g_sjprof.gc_minor_max_ns);
  wr_u64(fp, g_sjprof.gc_minor_freed);
  wr_u64(fp, g_sjprof.gc_major_step_count);
  wr_u64(fp, g_sjprof.gc_major_step_wall_ns);
  wr_u64(fp, g_sjprof.gc_major_step_max_ns);
  wr_u64(fp, g_sjprof.gc_atomic_count);
  wr_u64(fp, g_sjprof.gc_atomic_wall_ns);
  wr_u64(fp, g_sjprof.gc_atomic_max_ns);
  wr_u64(fp, g_sjprof.gc_full_count);
  wr_u64(fp, g_sjprof.gc_full_wall_ns);
  wr_u64(fp, g_sjprof.gc_full_max_ns);
  wr_u64(fp, g_sjprof.gc_start_bytes);
  wr_u64(fp, peak_bytes);
  wr_u64(fp, gc_end_bytes);

  wr_u32(fp, g_sjprof.jit_compiles);
  wr_u32(fp, g_sjprof.jit_side_traces);
  wr_u64(fp, g_sjprof.jit_compile_wall_ns);
  wr_u64(fp, g_sjprof.jit_compile_max_ns);
  wr_u32(fp, g_sjprof.jit_aborts);
  wr_u32(fp, g_sjprof.jit_flushes);
  wr_u32(fp, g_sjprof.jit_evicts);
  wr_u32(fp, g_sjprof.jit_active_traces);
  wr_u64(fp, g_sjprof.jit_evicted_traces);
  wr_u64(fp, g_sjprof.jit_evicted_mcode_bytes);
  wr_u64(fp, g_sjprof.jit_total_exits);
  wr_u64(fp, g_sjprof.total_sample_weight);
  wr_u32(fp, g_sjprof.dropped_samples);
  wr_u32(fp, 0u);
  for (i = 0; i < 6; i++)
    wr_u64(fp, g_sjprof.async_vm_ticks[i]);

  /* 2. String Table (IDs 1..num_strings) */
  for (i = 1; i <= g_sjprof.num_strings; i++) {
    uint16_t len = g_sjprof.str_lens[i];
    const char *s = sj_str_get(i);
    wr_u16(fp, len);
    if (len > 0) fwrite(s, 1, len, fp);
  }

  /* 3. Threads */
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    uint32_t nz = sj_thread_zstat_count(th), k;
    if (!th || (th->ev_count == 0 && !th->is_main && nz == 0)) continue;
    wr_u64(fp, th->tid);
    fwrite(th->name, 1, 32, fp);
    wr_u32(fp, th->is_main);
    wr_u32(fp, nz);
    wr_u32(fp, th->ev_count);
    wr_u32(fp, th->ev_dropped);

    if (th->zstats) {
      for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
        SJProfZoneStat *zs = &th->zstats[k];
        if (zs->name_id == 0) continue;
        wr_u32(fp, zs->name_id);
        wr_u8(fp, zs->cat);
        wr_u8(fp, 0); wr_u16(fp, 0);
        wr_u64(fp, zs->count);
        wr_u64(fp, zs->total_wall_ns);
        wr_u64(fp, zs->self_wall_ns);
        wr_u64(fp, zs->total_cpu_ns);
        wr_u64(fp, zs->self_cpu_ns);
        wr_u64(fp, zs->max_wall_ns);
        wr_u64(fp, zs->min_wall_ns);
      }
    }

    if (th->events && th->ev_count > 0) {
      if (th->ev_wrapped && th->ev_count == th->ev_cap) {
        /* Unroll ring buffer in chronological order */
        uint32_t first = th->ev_cap - th->ev_head;
        if (first > 0)
          fwrite(&th->events[th->ev_head], sizeof(SJProfEvent), first, fp);
        if (th->ev_head > 0)
          fwrite(&th->events[0], sizeof(SJProfEvent), th->ev_head, fp);
      } else {
        fwrite(th->events, sizeof(SJProfEvent), th->ev_count, fp);
      }
    }
  }

  /* 4. Frames */
  if (g_sjprof.frames && g_sjprof.num_frames > 0) {
    for (i = 0; i < g_sjprof.num_frames; i++) {
      const SJProfFrameRecord *fr = &g_sjprof.frames[i];
      wr_u64(fp, fr->ts_ns);
      wr_u64(fp, fr->wall_ns);
      wr_u64(fp, fr->cpu_ns);
      wr_u64(fp, fr->lua_wall_ns);
      wr_u64(fp, fr->gc_wall_ns);
      wr_u64(fp, fr->jit_wall_ns);
      wr_u64(fp, fr->heap_bytes);
      wr_u64(fp, fr->old_bytes);
      wr_u64(fp, fr->mcode_bytes);
      wr_u32(fp, fr->active_traces);
      wr_u32(fp, fr->compiles);
      wr_u32(fp, fr->aborts);
      wr_u32(fp, fr->flushes);
      wr_u32(fp, fr->evictions);
      wr_u32(fp, fr->texits);
    }
  }

  /* 5. Traces */
  if (g_sjprof.trace_meta) {
    for (i = 1; i < SJ_PROF_MAX_TRACES; i++) {
      SJProfTraceMeta *tm = &g_sjprof.trace_meta[i];
      uint32_t thits = g_sjprof.trace_timer_hits ? g_sjprof.trace_timer_hits[i] : 0;
      if (!tm->seen && thits == 0) continue;
      wr_u32(fp, i);
      wr_u32(fp, tm->parent);
      wr_u16(fp, tm->exitno);
      wr_u8(fp, tm->linktype);
      wr_u8(fp, tm->pic_hub);
      wr_u32(fp, tm->nins);
      wr_u32(fp, tm->szmcode);
      wr_u32(fp, tm->loc_str_id);
      wr_u64(fp, (uint64_t)thits);
      wr_u64(fp, tm->total_exits);
    }
  }

  /* 6. Aborts */
  if (g_sjprof.aborts) {
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
      SJProfAbortEntry *ae = &g_sjprof.aborts[i];
      if (ae->count == 0) continue;
      wr_u32(fp, ae->loc_str_id);
      wr_u32(fp, ae->reason_str_id);
      wr_u32(fp, ae->err_code);
      wr_u32(fp, ae->count);
    }
  }

  /* 7. Trace Exits */
  if (g_sjprof.texits) {
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
      SJProfTExitEntry *te = &g_sjprof.texits[i];
      if (te->count == 0 && te->abort_count == 0) continue;
      wr_u32(fp, te->traceno);
      wr_u32(fp, te->exitno);
      wr_u32(fp, te->snap_loc_str_id);
      wr_u64(fp, te->count);
    }
  }

  /* 8. Lua Stack Samples */
  if (g_sjprof.samples && g_sjprof.num_samples > 0) {
    for (i = 0; i < g_sjprof.num_samples; i++) {
      const SJProfSample *sp = &g_sjprof.samples[i];
      wr_u64(fp, sp->ts_ns);
      wr_u32(fp, sp->weight);
      wr_u32(fp, sp->traceno);
      wr_u32(fp, sp->cpp_zone_id);
      wr_u8(fp, sp->vmstate);
      wr_u8(fp, sp->depth);
      if (sp->depth > 0)
        fwrite(&g_sjprof.sample_frames[sp->frame_off], sizeof(uint32_t), sp->depth, fp);
    }
  }

  /* 9. Async Timer Zones */
  if (g_sjprof.async_zones) {
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++) {
      SJProfAsyncZoneEntry *az = &g_sjprof.async_zones[i];
      if (az->ticks == 0) continue;
      wr_u32(fp, az->zone_str_id);
      wr_u8(fp, az->vm_bucket);
      wr_u8(fp, 0); wr_u16(fp, 0);
      wr_u64(fp, az->ticks);
    }
  }

  /* 10. v2 Extended Diagnostics */
  {
    uint32_t num_frame_ext = (g_sjprof.frame_ext && g_sjprof.num_frames > 0) ? g_sjprof.num_frames : 0u;
    /* 10a. Extended summary & section counts */
    fwrite("SJV2", 1, 4, fp);
    wr_u32(fp, g_sjprof.num_rec_spans);
    wr_u32(fp, g_sjprof.num_alloc_samples);
    wr_u32(fp, g_sjprof.num_evict_diags);
    wr_u32(fp, g_sjprof.num_flush_diags);
    wr_u32(fp, num_aborts);
    wr_u32(fp, num_texits);
    wr_u32(fp, num_frame_ext);
    wr_u32(fp, g_sjprof.opt_alloc_bytes);

    /* Minor GC internal counters (10 x u64) */
    wr_u64(fp, g_sjprof.gc_minor_nursery_scanned);
    wr_u64(fp, g_sjprof.gc_minor_remset_scanned);
    wr_u64(fp, g_sjprof.gc_minor_remset_bytes);
    wr_u64(fp, g_sjprof.gc_minor_oldweak_scanned);
    wr_u64(fp, g_sjprof.gc_minor_oldthreads_scanned);
    wr_u64(fp, g_sjprof.gc_minor_str_dirty_buckets);
    wr_u64(fp, g_sjprof.gc_minor_promoted_bytes);
    wr_u64(fp, g_sjprof.gc_minor_promoted_objs);
    wr_u64(fp, g_sjprof.gc_minor_freed_bytes);
    wr_u64(fp, g_sjprof.gc_minor_freed_objs);

    /* JIT recording phase aggregates (12 x u64) */
    wr_u64(fp, g_sjprof.jit_rec_ok_count);
    wr_u64(fp, g_sjprof.jit_rec_ok_wall_ns);
    wr_u64(fp, g_sjprof.jit_rec_ok_work_ns);
    wr_u64(fp, g_sjprof.jit_rec_ok_ir);
    wr_u64(fp, g_sjprof.jit_rec_ok_snap);
    wr_u64(fp, g_sjprof.jit_rec_abort_count);
    wr_u64(fp, g_sjprof.jit_rec_abort_wall_ns);
    wr_u64(fp, g_sjprof.jit_rec_abort_work_ns);
    wr_u64(fp, g_sjprof.jit_rec_abort_ir);
    wr_u64(fp, g_sjprof.jit_rec_abort_snap);
    wr_u64(fp, g_sjprof.jit_rec_retries);
    wr_u64(fp, g_sjprof.jit_rec_max_abort_ns);

    /* SJPIC aggregates (7 x u64) */
    wr_u64(fp, g_sjprof.jit_pic_armed);
    wr_u64(fp, g_sjprof.jit_pic_promoted);
    wr_u64(fp, g_sjprof.jit_pic_inserts);
    wr_u64(fp, g_sjprof.jit_pic_full_exits);
    wr_u64(fp, g_sjprof.jit_pic_miss_exits);
    wr_u64(fp, g_sjprof.jit_pic_closed_exits);
    wr_u64(fp, g_sjprof.jit_pic_disqual_exits);

    /* Eviction & Flush aggregates (11 x u64 + SJ_PROF_FLUSH__MAX x u32) */
    wr_u64(fp, g_sjprof.jit_evict_attempts);
    wr_u64(fp, g_sjprof.jit_evict_failures);
    wr_u64(fp, g_sjprof.jit_evict_reclaim_only);
    wr_u64(fp, g_sjprof.jit_evict_mcode_attempts);
    wr_u64(fp, g_sjprof.jit_evict_mcode_failures);
    wr_u64(fp, g_sjprof.jit_evict_slabs_picked);
    wr_u64(fp, g_sjprof.jit_evict_slabs_reclaimed);
    wr_u64(fp, g_sjprof.jit_evict_blk_exitstub);
    wr_u64(fp, g_sjprof.jit_evict_blk_pinned);
    wr_u64(fp, g_sjprof.jit_evict_blk_pic_stub);
    wr_u64(fp, g_sjprof.jit_evict_blk_cross_link);
    for (i = 0; i < SJ_PROF_FLUSH__MAX; i++)
      wr_u32(fp, g_sjprof.jit_flush_reasons[i]);

    /* Allocation profiler aggregates */
    wr_u64(fp, g_sjprof.alloc_total_bytes);
    wr_u64(fp, g_sjprof.alloc_total_samples);
    wr_u32(fp, g_sjprof.alloc_dropped_samples);
    wr_u32(fp, (uint32_t)SJ_PROF_ALLOC__MAX);
    for (i = 0; i < SJ_PROF_ALLOC__MAX; i++) {
      wr_u64(fp, g_sjprof.alloc_bytes_by_type[i]);
      wr_u64(fp, g_sjprof.alloc_count_by_type[i]);
    }

    /* 10b. JIT Recording Spans */
    if (g_sjprof.rec_spans && g_sjprof.num_rec_spans > 0) {
      for (i = 0; i < g_sjprof.num_rec_spans; i++) {
        const SJProfJitRecSpan *rs = &g_sjprof.rec_spans[i];
        wr_u64(fp, rs->ts_ns);
        wr_u64(fp, rs->dur_ns);
        wr_u64(fp, rs->work_ns);
        wr_u32(fp, rs->traceno);
        wr_u32(fp, rs->parent);
        wr_u32(fp, rs->exitno);
        wr_u32(fp, rs->loc_str_id);
        wr_u32(fp, rs->reason_str_id);
        wr_u16(fp, rs->nins);
        wr_u16(fp, rs->nsnap);
        wr_u16(fp, rs->bc_count);
        wr_u8(fp, rs->retries);
        wr_u8(fp, rs->outcome);
      }
    }

    /* 10c. Sampled Lua Allocations */
    if (g_sjprof.alloc_samples && g_sjprof.num_alloc_samples > 0) {
      for (i = 0; i < g_sjprof.num_alloc_samples; i++) {
        const SJProfAllocSample *as = &g_sjprof.alloc_samples[i];
        wr_u64(fp, as->ts_ns);
        wr_u64(fp, as->bytes);
        wr_u32(fp, as->obj_bytes);
        wr_u32(fp, as->traceno);
        wr_u32(fp, as->cpp_zone_id);
        wr_u8(fp, as->obj_type);
        wr_u8(fp, as->depth);
        if (as->depth > 0 && g_sjprof.alloc_frames)
          fwrite(&g_sjprof.alloc_frames[as->frame_off], sizeof(uint32_t), as->depth, fp);
      }
    }

    /* 10d. Abort Extended Info (1-to-1 with Section 6) */
    if (g_sjprof.aborts) {
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
        const SJProfAbortEntry *ae = &g_sjprof.aborts[i];
        if (ae->count == 0) continue;
        wr_u64(fp, ae->wasted_wall_ns);
        wr_u64(fp, ae->wasted_work_ns);
        wr_u64(fp, ae->wasted_ir);
        wr_u64(fp, ae->wasted_snap);
        wr_u32(fp, ae->retries);
      }
    }

    /* 10e. Trace Exit Extended Info (1-to-1 with Section 7) */
    if (g_sjprof.texits) {
      for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
        const SJProfTExitEntry *te = &g_sjprof.texits[i];
        if (te->count == 0 && te->abort_count == 0) continue;
        wr_u8(fp, te->exit_state);
        wr_u8(fp, te->pic_kind);
        wr_u8(fp, te->pic_has_stub);
        wr_u8(fp, te->key_overflow);
        wr_u16(fp, te->pic_count);
        wr_u16(fp, te->distinct_keys);
        wr_u16(fp, te->last_abort_err);
        wr_u32(fp, te->abort_count);
        wr_u32(fp, te->last_abort_reason_id);
      }
    }

    /* 10f. Eviction Diagnostic Records */
    if (g_sjprof.evict_diags && g_sjprof.num_evict_diags > 0) {
      for (i = 0; i < g_sjprof.num_evict_diags; i++) {
        const SJProfEvictRecord *er = &g_sjprof.evict_diags[i];
        wr_u64(fp, er->ts_ns);
        wr_u64(fp, er->dur_ns);
        wr_u64(fp, er->mcode_before);
        wr_u64(fp, er->mcode_after);
        wr_u32(fp, er->live_traces);
        wr_u32(fp, er->evicted_traces);
        wr_u32(fp, er->total_slabs);
        wr_u32(fp, er->reclaimable_slabs);
        wr_u32(fp, er->picked_slabs);
        wr_u32(fp, er->reclaimed_slabs);
        wr_u32(fp, er->blk_exitstub);
        wr_u32(fp, er->blk_pinned);
        wr_u32(fp, er->blk_pic_stub);
        wr_u32(fp, er->blk_cross_link);
        wr_u8(fp, er->need_mcode);
        wr_u8(fp, er->succeeded);
        wr_u8(fp, er->fail_stage);
        wr_u8(fp, 0u);
      }
    }

    /* 10g. Flush Diagnostic Records */
    if (g_sjprof.flush_diags && g_sjprof.num_flush_diags > 0) {
      for (i = 0; i < g_sjprof.num_flush_diags; i++) {
        const SJProfFlushRecord *fr = &g_sjprof.flush_diags[i];
        wr_u64(fp, fr->ts_ns);
        wr_u64(fp, fr->mcode_bytes);
        wr_u32(fp, fr->prev_traces);
        wr_u32(fp, fr->total_slabs);
        wr_u32(fp, fr->slabs_exitstub);
        wr_u32(fp, fr->slabs_pic_stub);
        wr_u8(fp, fr->reason);
        wr_u8(fp, 0u); wr_u8(fp, 0u); wr_u8(fp, 0u);
      }
    }

    /* 10h. Frame Extended Info (1-to-1 with Section 4) */
    if (num_frame_ext > 0) {
      for (i = 0; i < num_frame_ext; i++) {
        const SJProfFrameExt *fe = &g_sjprof.frame_ext[i];
        wr_u64(fp, fe->alloc_bytes);
        wr_u64(fp, fe->rec_abort_ns);
        wr_u64(fp, fe->rec_work_ns);
      }
    }
  }

  int ok = !ferror(fp);
  if (fclose(fp) != 0) ok = 0;
  free(io_buf);
  if (!ok) {
    snprintf(errbuf, errsz, "I/O error writing '%s'", path);
    return 0;
  }
  return 1;
}

/* ---- Direct Chrome Trace / Perfetto JSON Writer ------------------------- */

static void json_write_str(FILE *fp, const char *s)
{
  fputc('"', fp);
  if (s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
      unsigned char c = *p++;
      if (c == '"')       fputs("\\\"", fp);
      else if (c == '\\') fputs("\\\\", fp);
      else if (c == '\n') fputs("\\n", fp);
      else if (c == '\r') fputs("\\r", fp);
      else if (c == '\t') fputs("\\t", fp);
      else if (c < 0x20)  fprintf(fp, "\\u%04x", c);
      else if (c < 0x80)  fputc(c, fp);
      else if ((c & 0xE0) == 0xC0 && c >= 0xC2 && (p[0] & 0xC0) == 0x80) {
        fputc(c, fp); fputc(*p++, fp);
      } else if ((c & 0xF0) == 0xE0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 &&
                 !(c == 0xE0 && p[0] < 0xA0) && !(c == 0xED && p[0] >= 0xA0)) {
        fputc(c, fp); fputc(*p++, fp); fputc(*p++, fp);
      } else if ((c & 0xF8) == 0xF0 && c <= 0xF4 &&
                 (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                 !(c == 0xF0 && p[0] < 0x90) && !(c == 0xF4 && p[0] >= 0x90)) {
        fputc(c, fp); fputc(*p++, fp); fputc(*p++, fp); fputc(*p++, fp);
      } else {
        /* Replace invalid UTF-8 byte with U+FFFD so output is always valid RFC 8259 JSON */
        fputs("\\ufffd", fp);
      }
    }
  }
  fputc('"', fp);
}

static const char *sj_cat_name(uint8_t cat)
{
  switch (cat) {
  case SJ_PROF_CAT_DST_CPP: return "dst_cpp";
  case SJ_PROF_CAT_DST_LUA: return "dst_lua";
  case SJ_PROF_CAT_VM_GC:   return "vm_gc";
  case SJ_PROF_CAT_VM_JIT:  return "vm_jit";
  case SJ_PROF_CAT_USER:    return "user";
  case SJ_PROF_CAT_FRAME:   return "frame";
  default:                  return "other";
  }
}

static int sj_write_perfetto_json(const char *path, char *errbuf, size_t errsz)
{
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    snprintf(errbuf, errsz, "cannot open '%s' for writing", path);
    return 0;
  }
  char *io_buf = (char *)malloc(65536);
  if (io_buf) setvbuf(fp, io_buf, _IOFBF, 65536);

  uint32_t pid = sj_get_pid();
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i, k;
  int first = 1;

  fputs("{\"displayTimeUnit\":\"ms\",\"traceEvents\":[\n", fp);

  /* Process metadata */
  fprintf(fp, "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":0,\"args\":{\"name\":", pid);
  json_write_str(fp, g_sjprof.label[0] ? g_sjprof.label : g_sjprof.proc_name);
  fputs("}}", fp);
  first = 0;

  /* Thread metadata + events */
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th || (th->ev_count == 0 && !th->is_main)) continue;
    fprintf(fp, ",\n{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":%llu,\"args\":{\"name\":",
            pid, (unsigned long long)th->tid);
    json_write_str(fp, th->is_main ? "Main/Sim" : th->name);
    fputs("}}", fp);

    uint32_t start = (th->ev_wrapped && th->ev_count == th->ev_cap) ? th->ev_head : 0;
    for (k = 0; k < th->ev_count; k++) {
      const SJProfEvent *ev = &th->events[(start + k) % th->ev_cap];
      double ts_us  = (double)ev->ts_ns / 1000.0;
      double dur_us = (double)ev->dur_ns / 1000.0;
      double cpu_us = (double)ev->cpu_ns / 1000.0;
      const char *name = sj_str_get(ev->name_id);

      fputs(",\n{\"name\":", fp);
      json_write_str(fp, name);
      if (ev->kind == SJ_PROF_EV_ZONE) {
        if (sj_prof_cpu_is_coarse()) {
          fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"X\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"dur\":%.3f",
                  sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dur_us);
        } else {
          fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"X\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"dur\":%.3f,\"tdur\":%.3f",
                  sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dur_us, cpu_us);
        }
        if (ev->arg_id || ev->aux) {
          fputs(",\"args\":{", fp);
          int fa = 1;
          if (ev->arg_id) {
            fputs("\"detail\":", fp);
            json_write_str(fp, sj_str_get(ev->arg_id));
            fa = 0;
          }
          if (ev->aux) {
            if (!fa) fputc(',', fp);
            fprintf(fp, "\"aux\":%u", ev->aux);
          }
          fputc('}', fp);
        }
        fputc('}', fp);
      } else if (ev->kind == SJ_PROF_EV_INSTANT) {
        fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"i\",\"s\":\"t\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f",
                sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us);
        if (ev->arg_id || ev->aux) {
          fputs(",\"args\":{", fp);
          int fa = 1;
          if (ev->arg_id) {
            fputs("\"detail\":", fp);
            json_write_str(fp, sj_str_get(ev->arg_id));
            fa = 0;
          }
          if (ev->aux) {
            if (!fa) fputc(',', fp);
            fprintf(fp, "\"aux\":%u", ev->aux);
          }
          fputc('}', fp);
        }
        fputc('}', fp);
      } else if (ev->kind == SJ_PROF_EV_COUNTER) {
        float fval;
        memcpy(&fval, &ev->aux, sizeof(fval));
        double dval = isfinite((double)fval) ? (double)fval : 0.0;
        fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"C\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"args\":{\"v\":%.4f}}",
                sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dval);
      }
    }
  }

  /* Independent JIT:record virtual track (never overlaps Main/Sim spans!) */
  if (g_sjprof.rec_spans && g_sjprof.num_rec_spans > 0) {
    const uint32_t rec_tid = 0x70000002u;
    fprintf(fp, ",\n{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":%u,\"args\":{\"name\":\"JIT:record\"}}",
            pid, rec_tid);
    for (i = 0; i < g_sjprof.num_rec_spans; i++) {
      const SJProfJitRecSpan *rs = &g_sjprof.rec_spans[i];
      const char *rname = (rs->outcome < 6u) ? sj_rec_outcome_names[rs->outcome] : "JIT:record";
      double ts_us = (double)rs->ts_ns / 1000.0;
      double dur_us = (double)rs->dur_ns / 1000.0;
      fputs(",\n{\"name\":", fp);
      json_write_str(fp, rname);
      fprintf(fp, ",\"cat\":\"vm_jit\",\"ph\":\"X\",\"pid\":%u,\"tid\":%u,\"ts\":%.3f,\"dur\":%.3f,\"args\":{",
              pid, rec_tid, ts_us, dur_us);
      fputs("\"detail\":", fp);
      json_write_str(fp, sj_str_get(rs->loc_str_id));
      if (rs->reason_str_id) {
        fputs(",\"reason\":", fp);
        json_write_str(fp, sj_str_get(rs->reason_str_id));
      }
      fprintf(fp, ",\"work_ms\":%.4f,\"ir\":%u,\"snap\":%u,\"bc\":%u,\"retries\":%u,\"traceno\":%u",
              (double)rs->work_ns / 1e6, (unsigned)rs->nins, (unsigned)rs->nsnap,
              (unsigned)rs->bc_count, (unsigned)rs->retries, (unsigned)rs->traceno);
      if (rs->parent)
        fprintf(fp, ",\"parent\":%u,\"exitno\":%u", (unsigned)rs->parent, (unsigned)rs->exitno);
      fputs("}}", fp);
    }
  }

  /* Frame counter tracks */
  for (i = 0; i < g_sjprof.num_frames; i++) {
    const SJProfFrameRecord *fr = &g_sjprof.frames[i];
    double ts_us = (double)fr->ts_ns / 1000.0;
    if (sj_prof_cpu_is_coarse()) {
      fprintf(fp, ",\n{\"name\":\"Frame MSPT\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"wall_ms\":%.3f,\"lua_ms\":%.3f,\"gc_ms\":%.3f,\"jit_ms\":%.3f}}",
              pid, ts_us,
              (double)fr->wall_ns / 1e6,
              (double)fr->lua_wall_ns / 1e6, (double)fr->gc_wall_ns / 1e6,
              (double)fr->jit_wall_ns / 1e6);
    } else {
      fprintf(fp, ",\n{\"name\":\"Frame MSPT\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"wall_ms\":%.3f,\"cpu_ms\":%.3f,\"lua_ms\":%.3f,\"gc_ms\":%.3f,\"jit_ms\":%.3f}}",
              pid, ts_us,
              (double)fr->wall_ns / 1e6, (double)fr->cpu_ns / 1e6,
              (double)fr->lua_wall_ns / 1e6, (double)fr->gc_wall_ns / 1e6,
              (double)fr->jit_wall_ns / 1e6);
    }
    fprintf(fp, ",\n{\"name\":\"Lua Heap (KB)\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"total_kb\":%.1f,\"old_kb\":%.1f}}",
            pid, ts_us, (double)fr->heap_bytes / 1024.0, (double)fr->old_bytes / 1024.0);
    fprintf(fp, ",\n{\"name\":\"JIT Traces\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"active\":%u,\"mcode_kb\":%.1f,\"exits\":%u}}",
            pid, ts_us, fr->active_traces, (double)fr->mcode_bytes / 1024.0, fr->texits);
    if (g_sjprof.frame_ext && (g_sjprof.opt_alloc_bytes > 0 || g_sjprof.alloc_total_bytes > 0 ||
                               g_sjprof.jit_rec_abort_wall_ns > 0 || g_sjprof.jit_rec_ok_work_ns > 0)) {
      const SJProfFrameExt *fe = &g_sjprof.frame_ext[i];
      fprintf(fp, ",\n{\"name\":\"Lua Alloc (KB)\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"alloc_kb\":%.1f,\"rec_abort_ms\":%.3f,\"rec_work_ms\":%.3f}}",
              pid, ts_us, (double)fe->alloc_bytes / 1024.0,
              (double)fe->rec_abort_ns / 1e6, (double)fe->rec_work_ns / 1e6);
    }
  }

  (void)first;
  fputs("\n]}\n", fp);
  int ok = !ferror(fp);
  if (fclose(fp) != 0) ok = 0;
  free(io_buf);
  if (!ok) {
    snprintf(errbuf, errsz, "I/O error writing '%s'", path);
    return 0;
  }
  return 1;
}

static int sj_dump_auto(const char *path, uint64_t wall_end, uint64_t cpu_end,
                        uint64_t gc_end_bytes, char *errbuf, size_t errsz)
{
  size_t len = strlen(path);
  if (len >= 5 && strcmp(path + len - 5, ".json") == 0)
    return sj_write_perfetto_json(path, errbuf, errsz);
  return sj_write_sjprof(path, wall_end, cpu_end, gc_end_bytes, errbuf, errsz);
}

static void sj_pause_for_snapshot(int *was_active, uint64_t *wall_end,
                                  uint64_t *cpu_end, uint64_t *gc_end_bytes)
{
  int act = (sj_load_acq(&g_sjprof.active) != 0);
  *was_active = act;
  if (act) {
    *wall_end = sj_wall_ns();
    *cpu_end  = sj_prof_thread_cpu_ns();
    *gc_end_bytes = g_sjprof.g ? (uint64_t)g_sjprof.g->gc.total : g_sjprof.gc_end_bytes;
    sj_store_rel(&sj_prof_alloc_flag, 0);
    if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_vm_flag, 0);
    sj_store_rel(&sj_prof_active_flag, 0);
    sj_store_rel(&g_sjprof.active, 0);
    sj_drain_all_threads();
  } else {
    *wall_end = g_sjprof.stop_wall_ns;
    *cpu_end  = g_sjprof.stop_cpu_ns;
    *gc_end_bytes = g_sjprof.gc_end_bytes;
  }
}

static void sj_resume_after_snapshot(int was_active)
{
  if (!was_active) return;
  /* Reset non-main worker thread shadow stacks so any push/pop skipped during
     the snapshot pause cannot desynchronize subsequent pops. */
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (th && !th->is_main) {
      th->depth = 0;
      th->overflow = 0;
      th->snap_name_id = 0;
      th->snap_depth = 0;
      th->snap_cat = 0;
    }
  }
  sj_store_rel(&sj_prof_alloc_g, g_sjprof.g);
  sj_store_rel(&g_sjprof.active, 1);
  if (g_sjprof.opt_zones || g_sjprof.opt_frames) sj_store_rel(&sj_prof_active_flag, 1);
  if (g_sjprof.opt_vm) sj_store_rel(&sj_prof_vm_flag, 1);
  if (g_sjprof.opt_alloc_bytes > 0) {
    if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 1, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_alloc_flag, 1);
  }
}

