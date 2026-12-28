# sysprof and jit.profile on Windows: design and v2.1 backport notes

This document describes the Windows port of the platform profiler (`sysprof`)
and the host-callchain support added to the low-overhead profiler
(`jit.profile`), organized by the VM modules that had to change. It doubles
as the porting checklist for moving the work onto a branch based on LuaJIT
v2.1.

The original Windows port was verified against Tarantool's GC64 build.
This v2.1 branch also supports Linux. On Linux x64, leaf mode records the
interrupted PC directly. Callgraph mode walks the native frames up to and
including the first JIT PC. The JIT's exception registration lacks the CFA
rules needed to unwind through that frame. Outer native callers beyond this
boundary are omitted. See [the regression tests](../test/sysprof/README.md).

## 1. Sampling architecture

POSIX takes the sample from a signal delivered *on the profiled thread*.
Windows has no analogue, so the sample point is taken from the timer thread:

```
timer thread (LJ_PROFILE_WTHREAD)          profiled thread (the VM)
  Sleep(interval)                          running Lua / GCC / JIT
  SuspendThread(target) ---------------->  stopped at an arbitrary instruction
  GetThreadContext(CONTROL|INTEGER)        (CONTEXT is a register snapshot)
  record sample:
    counters from g->vmstate
    Lua chain from g->top_frame_info
    host chain from CONTEXT (RtlVirtualUnwind)
  ResumeThread(target) ------------------>  runs again
  write/flush outside the frozen window
```

Consequences that shaped the module layout:

* Every read of VM state happens while the thread is stopped, so the
  invariants the POSIX signal handler relies on (`g->vmstate` ordering,
  `top_frame_info`) still hold — except that the sampler is a *different*
  thread, which matters for anything the VM writes lazily (see §3.2).
* The frozen window is time stolen from the profiled VM. Everything that can
  run outside it does: the C symbol table is dumped by the timer thread
  before the first sample, and stream flushes are deferred until after
  `ResumeThread` (`sysprof_deferred_writer`).

`jit.profile` keeps its cooperative sampling (a hook at VM safepoints) and
only adds host stacks: the callback already runs on the profiled thread, so
the stack is read there, synchronously, without stopping anything.

## 2. Data path

```
sampler ──► ljp stream (samples) ──► tools/sysprof/parse.lua ──► report
        └─► ljs symtab (Lua protos/traces, C symbols, VM markers, mcode)
                                      ▲
tools/utils/symtab.lua ───────────────┘   tools/utils/symresolver.lua
                                          (debug info / map file / embedded)
```

The stream is self-describing on purpose: C symbols are collected while the
profile is taken, so the analysis does not need the binaries. Two optional
sources of names can refine it (§8).

## 3. VM modules

### 3.1 `lj_arch.h` — feature gating

```
LJ_HASSYSPROF = 1 for LJ_TARGET_LINUX or (LJ_TARGET_WINDOWS && LJ_TARGET_X64)
LJ_HASRESOLVER remains Linux-only (ELF backend)
LJ_HASMEMPROF remains 0 on Windows
```

**Dynasm must be told about the feature.** The VM assembly only stashes the
Lua frame pointer under `|.if LJ_HASSYSPROF`, and that conditional is
evaluated by dynasm, not by the C preprocessor. Every build system needs to
pass `-D LJ_HASSYSPROF` when the macro is 1:

* CMake: `cmake/SetDynASMFlags.cmake` (already does it for tarantool);
* `src/Makefile`: `DASM_AFLAGS += -D LJ_HASSYSPROF` when
  `$(TARGET_TESTARCH)` contains `LJ_HASSYSPROF 1`;
* `src/msvcbuild.bat` (v2.1): add the same flag to `DASMFLAGS`.

Failure mode if skipped: `g->top_frame_info.top_frame` is never written, the
sampler walks a NULL frame and crashes on the first guest sample.

### 3.2 `lj_obj.h` + `vm_x64.dasc` — the Lua stack snapshot

`global_State` carries `struct lj_sysprof_topframe { uint8_t ffid; TValue
*top_frame; }`, and the interpreter stashes it at every vmstate transition:

```text
set_vmstate_sync_base(st):          # LFUNC, CFUNC, ...
    set_vmstate INTERP              # guard against a non-atomic context store
    top_frame_info.top_frame = BASE
    set_vmstate st

set_vmstate_ffunc:                  # fast functions: BASE is unusable
    set_vmstate INTERP
    top_frame_info.ffid = callee->ffid
    set_vmstate FFUNC
```

This is what makes it safe to read the Lua stack from another thread at an
arbitrary instruction: a sample that observes `INTERP` is streamed without a
Lua chain, and the non-atomic update window is hidden behind that state.

**Windows deviation (must be handled by any port):** `save_vmstate` and
`restore_vmstate` are compiled out on `WIN` in `vm_x64.dasc`. The VM state
and the stashed base are therefore not restored around C calls, so a sample
taken while a C function runs may see a stale `top_frame_info.top_frame`
that points at stack slots which have been reused since.

The sampler defends itself in `stream_backtrace_lua()`:

* for `LJ_VMST_CFUNC` on Windows the walk starts from `L->base` (kept up to
  date for the call) instead of the stashed base;
* the stashed frame must lie in `[stack + LJ_FR2, L->top)` and inside the
  allocated stack, otherwise the Lua chain is emitted empty;
* every step is bounded by the stack end, so a stale chain cannot run away.

A port may either keep this defence or re-enable save/restore on WIN; the
defence is needed for the first case and harmless for the second.

### 3.3 `lj_bcread.c`, `lj_parse.c` — new prototypes

`lj_sysprof_add_proto(g, pt)` is called right after a prototype is created, so
the symbol table can be extended while profiling (the stream carries
`SYMTAB_LFUNC` events). Both call sites are part of the port.

### 3.4 `lj_trace.c` — trace lifecycle

Three hooks, all on the profiled thread:

| hook | site | purpose |
|---|---|---|
| `lj_sysprof_add_trace(g, T)` | `trace_save()` | dump the trace record and extend the mcode snapshot |
| `lj_sysprof_del_trace(g, T)` | `lj_trace_free()` | forget the range of a freed trace |
| `lj_sysprof_del_trace(g, T)` | `lj_trace_flushall()` | **separate path**: flushall calls `lj_gdbjit_deltrace()` directly, it does not go through `lj_trace_free()` |

Hooking only the free path leaves flushed traces in the snapshot, which
mis-attributes later samples to a dead trace number.

### 3.5 `lj_sysprof.c/.h` — the sampler

Portable parts (shared with the POSIX backend):

* counters by vmstate, `LUAM_SYSPROF_DEFAULT` without a stream;
* the stream: prologue, per-vmstate event layout, symbol extension events,
  epilogue, error/halt handling;
* the Lua callchain walk (`stream_backtrace_lua`);
* `lj_sysprof_add_proto()` / `add_trace()` / `del_trace()` hooks;
* the trace machine code snapshot (see §3.5.1).

Windows parts (`#if LJ_TARGET_WINDOWS`):

| piece | why |
|---|---|
| timer-thread sampling (`SuspendThread`/`GetThreadContext`) | no signals |
| host unwinder (`RtlPcToFileHeader` / `RtlLookupFunctionEntry` / `RtlVirtualUnwind`, leaf fallback) | `backtrace()` only works on the current thread |
| JIT frame and VM assembly frame skip through `L->cframe` (§3.5.2), with a cursor that follows `cframe_prev()` | mcode has no `.pdata`; the VM `.xdata` is for SEH dispatch only |
| deferred writer + spare buffer | a flush must not run while the VM is frozen |
| interval table per trace, built in `add_trace` (§3.5.3) | the sampler must not decode snapshots while the thread is frozen |
| C-symbol dump on the timer thread (`stream_prologue_c`, timer `startup` hook) | the profiled thread owns the GC heap |
| stream error re-check after `SuspendThread` | the VM writes symbol events itself (see §6) |

#### 3.5.1 Trace machine code snapshot

Only the profiled VM publishes records. The VM thread indexes them by
TraceNo and grows the array to `J->sizetrace` as needed. Each slot owns its
snapshot intervals, address range and source location. A sample looks up
the running trace directly, without dereferencing the VM's trace array.
Windows can also search for the code range of a native caller.

The VM thread retires a slot on trace GC or global flush. It checks both the
ID and the machine address before releasing the interval table. Removing
one root from dispatch alone does not free its code. Stopping a session or
closing its VM releases the entire index. Counters-only mode needs no index.

With `LJ_HASMCREUSE`, the active area can be an older area. Linux checks
the full list starting at `mchead` when deciding where to stop a native
walk. The offline parser retires an old range on ID reuse or any overlap
with a new range. Earlier samples keep their original locations. The
stream format is unchanged and has no explicit retirement event.

#### 3.5.2 Unwinding past JIT code

JIT code is not described by `.pdata`. Instead of guessing the trace frame
size (`spadjust` is only an approximation at call sites inside a trace), the
sampler abandons the trace frame and resumes at the VM entry frame below it,
which the Win64 SEH contract pins down:

```text
L->cframe        == RSP of the entry frame (establisher frame)
return address   == [cframe + CFRAME_SIZE - 8]
caller's RSP     == cframe + CFRAME_SIZE
```

The addresses are validated (stack bounds, and the return address must be in
a PE image or in another trace) before the walk continues, so a broken
invariant truncates the chain instead of crashing.

#### 3.5.3 Machine code intervals (function and line per range)

A trace cannot be unwound instruction by instruction, but every exit snapshot
of it carries the bytecode PC of that point (the exit stub loads it into
`RID_LPC`, see `lj_asm.c`), and `snap[i].mcofs` gives its offset in the
machine code. `lj_symtab_trace_intervals()` turns that into a plain table once
per trace, in `lj_sysprof_add_trace()` (the profiled thread, right after the
trace is saved):

* for each snapshot: `pc = snap_pc(&snapmap[mapofs + nent])`, walk back to the
  function header bytecode (`while (bc_op(*startpc) < BC_FUNCF) startpc--`,
  the same trick `jit.util.traceinfo(tr, sn, true)` uses), the prototype is
  `(GCproto *)((char *)startpc - sizeof(GCproto))`, the line is
  `lj_debug_line(pt, pc - startpc)`;
* the index owns the intervals until the trace is retired or replaced,
  or until the session ends (see §3.5.1);
* the sampler only binary searches the table (last interval with `off <= pc`)
  — no JIT state, no IR decoding, no GC pointers while the thread is frozen;
* the same records go into the profile (`SYMTAB_TRACE`, §4.2) so the tools
  resolve mcode addresses to `chunk:line` after the fact.

Traces that existed when profiling started are handled the same way in
`sysprof_collect_mcode()`, and the ones created while the prologue dumps C
symbols are flagged in the live index. The timer thread holds the timer lock
while it writes surviving queued entries after the `ljp` header and hands
the stream back to the VM thread. Retirement also removes a queued entry.

Exit *stubs* live in a separate allocation, shared by all traces: one group
per `EXITSTUBS_PER_GROUP` exit numbers, each stub only pushing its exit number
and jumping to the common exit handler (`lj_asm_x86.h`). The address therefore
gives the exit number (`(pc - group base) / EXITSTUB_SPACING`), while the trace
is only known at run time: the handler reads it from `g->vmstate`, which still
holds the trace number while the stub runs (it switches it to `EXIT` itself,
and from then on the number lives in `J->parent`). The interval table is
indexed by exit number for that reason: a sample in a stub is attributed to
the snapshot of its exit (a root trace's extra parent exit clamps to the last
one), and the stub frame is not emitted again — the trace sample already
carries the position — the walk continues with the callers of the VM entry.
Samples taken inside the exit handler itself are reported as `EXIT` (host
only), as before.

### 3.6 `lj_symtab.c/.h` — symbol table

The module is split by responsibility:

| part | platform | thread | notes |
|---|---|---|---|
| `lj_symtab_dump_proto`, `dump_trace` | all | profiled | serialize Lua-side symbols |
| `lj_symtab_dump_lua` (prologue: header + protos/traces) | Windows | profiled | reads the GC heap |
| `lj_symtab_dump_c` (prologue: VM markers + C symbols + final) | Windows | timer | no Lua state |
| `lj_symtab_cfuncs(cb, ctx)` | Windows | any | reusable C symbol collector: modules → COFF symbol table → export directory → image base |
| ELF backend (`resolve_symbolnames`, `dump_sht_symtab`, ...) | Linux | profiled | unchanged |
| `lj_symtab_dump` (combined) | Linux | profiled | used by memprof and the POSIX prologue |

Rules that the Windows code depends on:

* the C dump uses `malloc`, not the Lua allocator (`lj_mem_new` is not
  thread-safe); no Lua state is touched;
* the symbol table records the load address and path of every image (not
  only as a fallback), because the tools use it to turn load addresses into
  link-time addresses;
* `SYMTAB_VM` marks the function(s) that cover the VM assembly: they are
  found with `RtlLookupFunctionEntry()` on `lj_vm_asm_begin` and
  `lj_vm_profhook`, plus the second half of the blob (buildvm splits `.text`
  at `vm_ffi_call`, so the end of the first entry is the start of the
  second). `lj_symtab_vm_functions()` is shared by the symtab dump and by
  the sampler, which uses the entries to recognise — and skip — interpreter
  frames; the tools then drop them without symbols.

### 3.7 `lj_profile_timer.c/.h` — the timer thread

Two additions to the existing `LJ_PROFILE_WTHREAD` backend:

* an optional `startup` callback, invoked once on the timer thread before
  the first tick. sysprof uses it to dump the C symbols off the profiled
  thread; `jit.profile` leaves it NULL;
* the timer resolution is requested as 1 ms instead of the sampling
  interval, otherwise `Sleep()` overshoots the requested interval several
  times over.

### 3.8 `lj_profile.c/.h` — the profile hook, `lj_mixprof.c/.h` — mixed stacks

`lj_profile.c` keeps what the profile interface is about: the timer, the
hook mask protocol, the callback invocation and `luaJIT_profile_start/stop/
dumpstack`. The mixed (Lua + host) stack work lives in its own module,
`lj_mixprof.c/.h`, on the profiled thread at the safepoint (no suspension):

* mode option `h` makes the hook call `lj_mixprof_capture()`, which reads the
  host stack with `RtlCaptureStackBackTrace(skip = 4)` (the sampler's own
  frames) and collects the Lua chain with `lj_debug_frame()`;
* the merge splices host frames in at every C function of the Lua chain,
  matching by **entry address** (from `RtlLookupFunctionEntry`); fast
  functions keep their `[builtin#N]` marker and are followed by the host
  frames of their implementation; VM assembly frames are dropped (identified
  through the same two PE unwind entries as `SYMTAB_VM`);
* `luaJIT_profile_hoststack()` and `luaJIT_profile_mixedstack()` are thin
  wrappers around the module's accessors;
* the module can also collect on its own: see `jit.mixprof` below.

#### `jit.mixprof` — sampling without a Lua callback

`lib_mixprof.c` exposes the module as `require("jit.mixprof")`:

| function | meaning |
|---|---|
| `start(depth, interval)` | start collecting, `depth` frames per sample (default 32), `interval` ms (default 10); returns nothing |
| `stop()` | stop the profile run; the samples stay for the report |
| `report()` | `chains, spans, ticks = report()`; `chains` maps a merged callchain (same notation as `mixedstack`) to the number of ticks, `spans` lists every collected record in time order as `{chain = .., tick = .., count = ..}`, `ticks` is their sum |
| `info()` | `{ start_us = .., interval_us = .., ticks = .. }`: the wall clock of the run (microseconds since 1970) and its interval, so a record collected at `tick` happened at `start_us + tick * interval_us` |
| `active()` | is the collector running |

The sampling interval is the resolution of the timeline: the hook reports
the number of ticks that elapsed between two safepoints, so a record covers
`count` ticks starting at its own `tick` — consecutive records are the
timeline, and the `tick` of a record is exact even when the hook coalesced
several timer ticks into one call.

The collection is pure C: `start()` calls the ordinary
`luaJIT_profile_start(L, "hiN", mixprof_cb, NULL)` with a C callback, so no
Lua function (and no Lua allocation for the callback machinery) is entered
per sample. Each sample is formatted once, at the safepoint, and appended to
an arena; `report()` sorts the records, groups equal chains and builds the
Lua table only then.

### 3.9 `lj_debug.c/.h`

`debug_putchunkname()` became `lj_debug_putchunkname()` and is exported, so
the mixed-stack formatter prints `chunk:line` with exactly the same rules as
`dumpstack`.

### 3.10 API and library surface

| file | addition |
|---|---|
| `luajit.h` | `luaJIT_profile_hoststack`, `luaJIT_profile_mixedstack`, `luaJIT_profile_symtab`, `LUAJIT_PROFILE_HOSTSTACK_MAX` |
| `lib_jit.c` | `jit.profile.hoststack`, `jit.profile.mixedstack`, `jit.profile.symtab` |
| `lib_misc.c` | `misc.sysprof` is registered on Windows (`#if LJ_HASSYSPROF`); the profile file is opened with `O_BINARY` (text mode would expand `0x0a` to `0x0d 0x0a` and corrupt the stream) |
| `lib_mixprof.c` | `require("jit.mixprof")`: `start`/`stop`/`report`/`active`, the C-only mixed sampler (§3.8) |
| `luajit.c` | tarantool-only `-t<cmd>` tool runner; needed for `-ts` (§8) |

## 4. Stream formats

Both formats are versioned and the tools accept a range, so an older
profile stays readable.

### 4.1 ljp (event stream), version 5

```text
prologue     := 'l' 'j' 'p' version reserved time-base
time-base    := <U64LE>   wall clock of the start, 100ns since 1601 UTC (v5+)
sample-guest := sample-header stack-lua stack-host
sample-host  := sample-header stack-host
sample-trace := sample-header traceno sym-addr line-no stack-host   (v4+: host chain)
sample-header := <BYTE> [time-delta]
time-delta   := <ULEB128>  time since the previous sample (for the first
                           one: since the start) in 100ns units       (v5+)
frame-host   := exec-addr func-off                                   (v3+)
func-off     := <ULEB128>  exec-addr - function start + 1, 0 = unknown
```

The time base is taken once, when the profile starts; the deltas come from
the monotonic performance counter (the wall clock may be stepped), so sample
times are monotonic and dated by the wall clock of the start. On Windows the
delta is taken when the profiled thread is suspended, i.e. it dates the
sample, not the moment the stream buffer was written. Symbol-table events
(`LJP_SYMTAB_*`) and the epilogue carry no time.

`func-off` is what makes the Lua/host merge work without symbols; the trace
sample's host chain is what gives JIT samples their native callers.

On Windows the `sym-addr` and `line-no` of a trace sample are not the trace's
start: they are taken from the interval table of the trace that covers the
sampled address (§3.5.1), so the frame is reported at the function and line
the bytecode was at.

### 4.2 ljs (symbol table), version 7

| record | payload |
|---|---|
| `SYMTAB_LFUNC` | proto address, chunk name, firstline |
| `SYMTAB_CFUNC` | address, name, size in bytes (v7+); an entry that records an image (its load address and path) carries the size of the image |
| `SYMTAB_TRACE` | traceno, proto address, line, mcode, mcode size (v5+), **niv + { off, proto, line }** (v6) |
| `SYMTAB_VM` | address of a VM assembly function (v4+) |
| `SYMTAB_FINAL` | – |

The intervals of a trace are the exit snapshots of its machine code: `off` is
the byte offset of the snapshot in the trace, `proto`/`line` name the bytecode
executed there. A tool maps any address inside the trace to the last interval
whose `off` is not greater — the same rule `lj_trace_unwind()` uses to pick
the exit — and prints `chunk:line` instead of only the trace number. Version 5
records (mcode range only) still parse; the frame then shows as `TRACE [N]`.

The size of an image entry tells a tool whether an address belongs to that
image at all: a raw address is attributed to a module only when it falls into
`[base, base + size)`. Without the field (version 6 and older) the nearest
base below the address is used, which also claims JIT machine code and heap
addresses for the module before them.

## 5. Concurrency rules

| data | writer | reader | rule |
|---|---|---|---|
| `ljp` stream | timer thread (prologue-C, samples), profiled thread (proto/trace events) | – | the profiled thread sets `SPS_IDLE` around a symbol event; the sampler re-checks the state *after* `SuspendThread` and skips the sample if it is not `SPS_PROFILE` |
| `lj_wbuf` buffer | sampler | – | flush swapped out while frozen, written after `ResumeThread` |
| `lj_symtab` | timer thread (C part) | – | `malloc` only, no Lua allocator |
| mcode snapshot | profiled thread | sampler | slot updates with sampling paused, plus the timer lock during prologue handoff |
| `host_frames` (jit.profile) | profiled thread | profiled thread (callback) | no lock needed |

## 6. Where the profiled-thread side must stay single-writer

`lj_sysprof_add_proto()`/`add_trace()` run on the profiled thread and append
to the stream. On POSIX this is safe because the signal handler runs on the
same thread; on Windows the sampler is a different thread, hence:

* the state protocol above, plus
* `prologue_c_pending`, which makes those hooks return early while the timer
  thread still owns the stream (C symbol dump).

## 7. Build system

* `cmake/SetDynASMFlags.cmake`: pass `-D LJ_HASSYSPROF` (already present in
  tarantool).
* `src/msvcbuild.bat` (v2.1): add `-D LJ_HASSYSPROF` to `DASMFLAGS`, and add
  the new translation units to the compile list. Note that a v2.1 tree does
  not have the profiler support files at all: `lj_sysprof.c`, `lj_symtab.c`,
  `lj_profile_timer.c`, `lj_wbuf.c`, `lj_utils_leb128.c`, `lmisclib.h` and
  `lib_misc.c` come from the tarantool fork and must be brought along with
  the code that uses them (`misc.*` registration, `lj_symtab` collector).
* The `src/Makefile` + `src/Makefile.dep` in this tree are **not** part of
  the port: they are the upstream v2.1 makefiles brought in to build the
  tarantool sources with MinGW on Windows. A v2.1 branch has its own
  Makefile and `msvcbuild.bat`.

## 8. Tools

| file | change |
|---|---|
| `tools/utils/symtab.lua` | ljs 3..5, module base entries, VM markers, trace ranges, `trace_at()`, exact-start name lookup (`cfunc_name`, `lfunc_name`) |
| `tools/sysprof/parse.lua` | ljp 2..4; deterministic merge by `func-off`; frames are records (see below), so one parse feeds both the text report and `--format=json`; `TRACE [N]` for mcode addresses; `module+offset` for frames without an exact symbol |
| `tools/utils/symresolver.lua` | C name sources: PDB through DbgHelp (in-process, extent check), PDB without its image through `llvm-pdbutil`, addr2line/DWARF (batched), linker map (GNU/MSVC), embedded table; 64-bit-safe address parsing; a name is accepted only for the function that contains the frame |
| `tools/sysprof.lua` | `-ts` entry point, `--map=`, `--pdb=`, `--pdbutil=`, `--debug=`, `--addr2line=`, `--format=text\|json\|samples\|folded` (two-pass collection + batched resolution); `json` aggregates chains with their `first_us`/`last_us`, `samples` prints every sample with its `time_us`, `folded` prints flame graph input |
| `doc/ext_profiler.html` | `h` mode, `profile.hoststack`, `profile.mixedstack`, `profile.symtab`, C APIs |

The parser builds one record per frame and aggregates samples by the text
form of the whole chain; the default report prints `chain<TAB>count`, and
`--format=json` prints one object per aggregated chain:

```json
{"count":13,"frames":[
  {"kind":"host","module":"luajit.exe","symbol":"main","addr":"0x7ff76ea0457e","entry":"0x7ff76ea04500"},
  {"kind":"host","module":"luajit.exe","offset":26207,"addr":"0x…","entry":"0x…"},
  {"kind":"jit","chunk":"@f.lua","line":3,"addr":"0x…"},
  {"kind":"trace","traceno":2,"chunk":"@f.lua","line":3},
  {"kind":"lua","chunk":"@f.lua","line":7,"addr":"0x…"},
  {"kind":"cfunc","module":"lua51.dll","symbol":"lua_pcall","addr":"0x…","entry":"0x…"},
  {"kind":"vm","name":"ffi.meta.__call"}]}
```

`kind` is `host` (native frame of the profiled thread), `jit` (native frame
in JIT machine code, named by the interval that covers it), `trace` (the JIT
trace frame of a trace sample), `lua` (Lua frame), `cfunc` (a C function on
the Lua stack), `vm` (a VM handler such as a fast function). A frame carries
`module`+`symbol`, or `module`+`offset`, or only `addr` when the address is
outside every image; addresses are hex strings so that no consumer loses
them to a float.

Flame graphs: `--format=folded` prints one folded stack per aggregated
chain — frames separated by `;`, then a space and the sample count — which is
what `flamegraph.pl`, `inferno` and `flamegraph-rs` read:

```console
$ luajit -ts --format=folded --pdb=luajit.pdb p.bin > p.folded
$ flamegraph.pl p.folded > p.svg
```

Frame names are the same `module!function` / `module+offset` / `@chunk:line`
strings as the text report; a `;` inside one (a Lua chunk name may hold one)
cannot be represented in this format. The tool also switches stdout to binary
mode on Windows (`_setmode(1, O_BINARY)` through the executable's own C
runtime): without it every line ends in `CR LF`, and `flamegraph.pl` chomps
only the `LF`, so it rejects the whole file as "invalid format".

`-ts` needs `luajit.c`'s `-t<cmd>` support (tarantool extension): it does
`require("sysprof")` and calls the returned function with `arg`. A v2.1
branch either ports that option or runs the same module explicitly.

## 9. Port checklist for v2.1

1. `lj_arch.h`: gating. **Then** make every build system pass
   `-D LJ_HASSYSPROF` to dynasm (§3.1). Verifying step: a guest sample must
   produce a non-empty Lua chain; otherwise the VM never stashed BASE.
2. `lj_obj.h` + `vm_x64.dasc`: the stash macros (already in the tarantool
   tree; re-apply to v2.1's dasc) and the `WIN` caveat handling in
   `stream_backtrace_lua()`.
3. `lj_bcread.c`, `lj_parse.c`: `lj_sysprof_add_proto()` call sites.
4. `lj_trace.c`: `add_trace` in `trace_save`, `del_trace` in **both**
   `lj_trace_free` and `lj_trace_flushall`.
5. `lj_sysprof.c/.h`, `lj_symtab.c/.h`, `lj_profile_timer.c/.h`,
   `lj_profile.c/.h`, `lj_debug.c/.h`: new code and the small exported
   helpers.
6. `lib_misc.c`: `#if LJ_HASSYSPROF` registration, `O_BINARY` output.
7. `lib_jit.c`, `luajit.h`: new APIs; `luajit.c`: `-t` runner (optional).
8. Build files (§7).
9. Tools and `doc/ext_profiler.html`.
10. Optional: `test/win-probes/veh-unwind-probe.c` as the unwinder oracle.

Each step has a failure mode worth checking explicitly, because most of them
fail silently: a missing dynasm flag crashes on the first sample, a missing
`del_trace` hook mis-attributes samples after a flush, a missing
`prologue_c_pending` check corrupts the stream, and text-mode file output
corrupts the first symbol with a newline in it.

## 10. Verification

* `misc.sysprof` smoke: `mode="D"` (counters only), `"L"`, `"C"`; the parsed
  event count must equal `samples`, and `tools/sysprof.lua` must parse the
  file.
* Mixed stacks: `jit.profiling` with `-joff` and with JIT; the merged chain
  must show Lua frames, C frames and `[builtin#N]` in program order.
* JIT frames: a workload that calls a C function from a trace must produce
  `lua_pcall; TRACE [N]; ...` chains, and `jit.flush()` in the middle of a
  profile must not crash and must not attribute post-flush samples to the
  dead trace.
* `test/win-probes/veh-unwind-probe.exe 300` must exit 0 and report
  agreement between the manual unwinder and
  `RtlCaptureStackBackTrace` for every sample.

## 11. v2.1 port status

Branch `sysprof-v2.1` (worktree of `fesily/LuaJIT`, rebased onto
`a4c06453` = `v2.1` of LuaJIT/LuaJIT, with GC64 and LJ_FR2). Built and
exercised on Windows x64 with MSVC (`msvcbuild.bat`, VS 18 / v145 toolset)
and MinGW-w64 gcc 16.2 (`src/Makefile`, MSYS shell).

The rebase from the original base `dd3b2436` needed one adjustment: the
baseline moved `fs_finish()` from `(LexState *ls, BCLine line)` to
`(LexState *ls)` ("Add line number directive", `c41d727d`), and the profiler
hook that registers the new prototype goes into that function. Everything
else applied unchanged (`git range-diff`: 11 of the 12 commits identical, the
port commit re-applied to the new signature).

### 11.1 What the port needed beyond the tarantool tree

* `lj_obj.h`: `struct lj_sysprof_topframe` in `global_State`, the extended
  vmstate enum (`LFUNC`, `FFUNC`, `CFUNC`, `LJ_VMST_TRACE`), and
  `LJ_VMST_C` renamed in the `*.dasc` files;
* `vm_x64.dasc`: `TMPRb` alias, and the `set_vmstate_sync_base` /
  `set_vmstate_ffunc` macros plus their seven LFUNC/CFUNC transition sites
  re-applied to the v2.1 interpreter (the tarantool hunks do not apply: the
  dasc differs);
* build files: `-D LJ_HASSYSPROF` for **dynasm** (`msvcbuild.bat`
  `DASMFLAGS`, `Makefile` `DASM_AFLAGS`), the new objects, `lib_misc.o` in
  the `libdef` input list, and a `$(LJLIB_O): lj_libdef.h` dependency. No
  extra import library is needed: the symbol collector reads the COFF/export
  tables from the images and the unwinder uses the ntdll Rtl* routines, so
  DbgHelp is not involved;
* `luajit.h` does not exist in v2.1: the new APIs go into
  `luajit_rolling.h`, from which `host/genversion.lua` generates `luajit.h`;
* `lj_profile.c`: v2.1 keeps `lj_profile_lock()`/`lj_profile_unlock()` for
  `lj_dispatch_update(g, nolock)`; the ported file calls
  `lj_dispatch_update(g, 1)` because it always holds the profile lock;
* `lib_misc.c`: `SBuf` in v2.1 is `char *w, *e, *b` (no `sbufB()`), there is
  no `ssize_t`, and the POSIX I/O names are spelled `_write`/`_open`/
  `_close` by MSVC;
* `luajit.c`: the `-t<cmd>` tool runner (`-ts`), with
  `createargtable(..., argn - 1)` for tools so that `arg[1]` is the input
  file.

### 11.2 Verified on the v2.1 tree

| Check | Result |
|---|---|
| `misc.sysprof.start{mode="D"}` counters | `report()` counts samples and per-vmstate hits |
| `mode="C"` / `"L"`, interpreter (`jit.off()`) | Lua chain with `chunk:line`, C frames (`string.format`, `ffi.meta.__call`, `sqrt`), host frames from `RtlUserThreadStart` down |
| JIT samples (`mode="C"`, JIT on) | `...;lua_pcall;TRACE [N];` plus the trace's callees, callers continue down to `mainCRTStartup` |
| parsed events == `report().samples` | 158/158, 152/152, 500/500, 527/527 on four runs |
| `jit.flush()` every round during a `mode="C"` profile | clean, samples still attributed after the flush, `TRACE [N]` in the report |
| `-ts <file>` (`tools/sysprof.lua`) | parses, prints `chain\tcount`, trace names resolved |
| `jit.profile` `h` mode | `profile.hoststack()`, `profile.mixedstack()` (Lua + native frames), `profile.symtab()` (12000+ C symbols) |
| `jit.mixprof` (C-only sampling) | `start(24, 1)`, workload, `stop()`, `report()`: the counts sum to the reported ticks, chains contain Lua frames (`file.lua:line`) and host frames (`@0x...`); 180 start/stop sessions on MSVC + MinGW without a crash |
| trace intervals (`SYMTAB_TRACE` v6) | a loop compiled into one trace reports several lines (`file:6 [TRACE 1]`, `file:3 [TRACE 1]`) instead of the trace start only; every interval is inside its trace, increasing, and points at a proto present in the symbol table with `line >= linedefined` |
| soak: `misc.sysprof.start`/`stop` in a loop, `jit.off()`, `mode="C"`/`"L"` | ~1500 sessions on MSVC + MinGW, no crash |
| baseline rebase (`dd3b2436` -> `a4c06453`) | MSVC and MinGW build; counters, `jit.mixprof`, sample times, all four output formats, PDB naming, `flamegraph.pl` and the line-directive chunks behave as before; upstream test suite (`LuaJIT-test-cleanup/test/test.lua`): 532 passed / 4 failed, byte-identical to a stock `a4c06453` build modulo ASLR addresses (`lib/contents.lua` x2, `trace/exit_pargc.lua`, `opt/loop/unroll.lua` — Windows-environment failures) |
| flame graph data source (`--format=folded`) | every line matches `^(.*) (\d+)$`, the counts sum to `report().samples` and to the text report, and `flamegraph.pl` accepts the file and renders the frames (`RtlUserThreadStart` → `main` → `pmain` → `handle_script` → `lua_pcall` → `@f.lua:5 [TRACE 5]` → `ffi.meta.__call` → `Sleep`); output is LF-only on MSVC and MinGW builds, so the `CR` that made `flamegraph.pl` ignore every line is gone |
| sample times (`ljp` v5) | a profile taken at `interval = 1` reports monotonic `time_us` per sample (deltas 1.5-2.5 ms, the Sleep granularity), the first sample is within the file's lifetime, the chain aggregate carries `first_us`/`last_us`; profiles of format 2..4 still parse and simply have no times |
| `jit.mixprof` timeline | `report()` returns `chains, spans, ticks`; `spans` are in `tick` order, `sum(count)` equals `ticks` and the `chains` sum; `info()` gives `start_us`/`interval_us`, so `start_us + tick * interval_us` places every record on the wall clock |
| `--format=json` | every aggregated chain is one JSON object; `count` matches the text report line by line, `frames` keep `kind/module/symbol/offset/addr/entry/chunk/line/traceno`; the text report is byte-identical to the one before the frame records were introduced |
| module-qualified frames (`ljs` v7) | every host frame of a parsed profile reads `module!function` or `module+offset`; image sizes come from the symbol table, so JIT machine code and heap addresses are never attributed to the image before them |
| `--pdb=` naming | the symbol file is read standalone: `luajit.exe!main`, `luajit.exe!pmain`, `luajit.exe!handle_script`, `lua51.dll!lj_str_new` from the same profile that shows `luajit.exe+0x457e` without it; a PDB of another build names nothing (extent check) |
| MSVC and MinGW builds | both build the same sources and reproduce the numbers above |

Host symbol names are never guessed. The stream carries the start of the
function that contains every frame (`func-off`), and a name is printed only
when the symbol table has a symbol at exactly that address — so an internal
function between two exports is not shown as the nearest export above it
(`luaopen_jit`). Exported functions, COFF symbols and Lua prototypes are all
exact by construction.

Every host frame is printed as `module!function`, or `module+offset` when the
symbol table (or the symbol file) has no symbol for it:

```
ntdll.dll!RtlUserThreadStart;KERNEL32.DLL!BaseThreadInitThunk;
lua51.dll!lua_cpcall;luajit.exe!pmain;luajit.exe!handle_script;
lua51.dll!lua_pcall;@f.lua:4 [TRACE 1];lua51.dll+0x5e3a3
```

The module is the image whose `[base, base + size)` contains the address (the
size comes from the v7 symbol table, see §4.2); an address outside every image
keeps its raw hexadecimal form. Lua frames (`@chunk:line`), JIT frames
(`[TRACE n]`) and VM functions (`ffi.meta.__call`) are not qualified: they
belong to the VM that produced the profile, not to an image.

For the build that produces a PDB the tools do not guess either:

* `--pdb=<file>` (repeatable) names symbol files; each is matched to an image
  by its file name (`lua51.pdb` belongs to `lua51.dll`). The file is read on
  its own first — `llvm-pdbutil`, LLVM's PDB reader (`--pdbutil=` points at
  the tool), reports the section RVAs (`dump -section-headers`) and the
  procedures with section offset and size (`dump -symbols`, both in
  `section:offset` form with the offset in hex). The table is built once per
  module (a second or two for a LuaJIT-sized PDB) and a name is used only when
  the frame address falls into the procedure's extent — a symbol file of
  another build cannot name a neighbour. DIA (`msdia140.dll`,
  `loadDataFromPdb`) would do the same in-process through COM, at the price of
  a registered COM server and FFI vtable calls.
* Only when no symbol file matches an image is DbgHelp asked. Its answer is
  weaker for a profile of another process: `SymLoadModuleExW()` keys symbols
  to the module list of *this* process, so whether a foreign load address
  resolves depends on what the analysis process has loaded, and
  `SymFromAddr()` answers with the nearest symbol. A name is therefore used
  only when the symbol's extent contains both the frame and its function
  start; anything else falls through to `module+offset`.
* `--map=` / `--debug=` remain for builds whose symbols are gone.

A map or a PDB of one module never names frames of another one.

### 11.3 Defects found while verifying (fixed)

Four independent bugs produced the symptoms that the tarantool tree did not
show. All of them failed silently or crashed only under load.

**a. Incomplete machine code snapshot.** `lj_sysprof_add_trace()` returned
before updating the snapshot while `prologue_c_pending` (the timer thread
was still dumping C symbols). Every trace compiled in that window — in
practice the first traces of a profile — was then unknown to the sampler:
`RtlPcToFileHeader()` failed, `sysprof_trace_at()` failed, and the walk
stopped at the JIT frame, so all callers below a trace were missing and the
chain degraded into the leaf/VM fallback (the "repeated frames" symptoms).
The VM now updates the index before returning and leaves the stream with
the timer thread until the prologue completes.

**b. A resolver answer dropped by multi-value truncation.** The parser asked
the resolver with `local _, name = resolver and resolver:resolve(addr, entry)`.
A conjunction yields a single value in Lua, so `name` was always `nil` and
every host frame fell back to the symbol table embedded in the profile: PDB
and map files could name nothing, and the table lookup rebuilt the same
answer twice per frame. The resolver is now called first and its second
return value taken. This is why `--pdb=` used to change nothing at all.

**c. Generic unwinding through the VM assembly.** The `.xdata` that
`host/buildvm_peobj.c` emits describes the interpreter frame for the SEH
dispatch path; `RtlVirtualUnwind` is not guaranteed to agree with it. Under
load it faulted inside `ntdll!RtlVirtualUnwind` (read at a near-NULL
address) — the sampler crashed the process. VM frames are now recognised by
their function entry (`lj_symtab_vm_functions()`, shared with the symtab
dump) and skipped with the entry-frame contract instead of being unwound.

**d. The skipped frames consumed the wrong entry frame.** The end of a
chain that re-enters the VM (`lua_pcall` → interpreter → ...) made the walk
reuse the same `L->cframe` and loop (`lua_pcall; main; lua_pcall; ...`
until the frame limit). The walk now keeps a cursor into the cframe chain
(`cframe_prev()`) and consumes one entry frame per skipped frame.

**e. A stale Lua frame slot was dereferenced.** A sample taken while the
stack is mid-update (Windows does not restore the VM state around C calls)
can leave a slot that is no longer a function cell; `frame_func()` then read
freed memory and the sampler crashed. Only cells that pass
`tvisfunc(frame - LJ_FR2)` are dereferenced now.

Tool side: a trace sample now keeps the trace at its real depth
(`...;lua_pcall;TRACE [N];sqrt`), and `utils/symresolver.lua` no longer
applies a map to addresses of a different module (it checks that the
resolved link-time address lies inside the map range).
