# StarveJIT Tier-1 Baseline Method JIT (`vm/src/mjit/`)

Ordered single-TU `.inc` slices included by [lj_mjit.c](../lj_mjit.c) inside `#if SJ_HAS_MJIT`.
Splitting as unity slices keeps all `static` helpers, inline caches, and codegen bit-for-bit identical to the original single file (zero `.text` diff).

| Slice | Lines | Scope |
|---|---:|---|
| `01_arena_unwind.inc` | 572 | 2 MB RWX arena allocator, DWARF2 (`__register_frame`) / Win64 SEH unwind tables, `STUB_*` enum, `MjitCtx` & lifecycle APIs |
| `02_runtime_helpers.inc` | 1,421 | OSR runtime C helpers (`mjit_h_*`), Direct-Bridge IC slow-path binder, table/arith/call/iter/upvalue/T2 promotion fallbacks |
| `03_x64_emitter.inc` | 1,043 | Compact x86-64 machine-code emitter (`e_*`, Win64/SysV ABI regs, struct-offset `LJ_STATIC_ASSERT`s) + stub-emitter helpers |
| `04_stubs_table_arith.inc` | 2,211 | Out-of-line shared stubs (inside `mjit_emit_arena_stubs`): Win64 C-call adapter, `GGET`/`TGETS`/`TSETS`/`TGETV`/`TSETV`, arith, `CAT`, `LEN` |
| `05_stubs_call_dispatch.inc` | 1,768 | Out-of-line shared stubs (inside `mjit_emit_arena_stubs`): `STUB_CALLM` / `STUB_CALL` / `STUB_CALL_IC` (FF builtins, Direct-Bridge IC, `__call`, Lua calls) |
| `06_stubs_iter_alloc_t2.inc` | 1,007 | Out-of-line shared stubs (inside `mjit_emit_arena_stubs`): `STUB_ITERC` (`ipairs_aux`), `TNEW`/`TDUP`/`FNEW`/`GSET`, `CALLT`, `T2_PROMOTE`, `TAIL_PRED` |
| `07_bc_compiler.inc` | 2,110 | Single-pass bytecode-to-x64 compiler (`mjit_compile_impl`), diamond control-flow merge, OSR exit patching, and `lj_mjit_compile` |

## Notes
- Slices `04..06` are internally brace- and `#if`-balanced statement blocks included inside `mjit_emit_arena_stubs(SJMjitArena *a)` in `vm/src/lj_mjit.c` to preserve exact single-function codegen.
- Every `.inc` slice has balanced `#if` depth == 0 and `{}` depth == 0; the outer `#if SJ_HAS_MJIT` guard lives in `vm/src/lj_mjit.c`.
- Never compile `.inc` files standalone — always build through `vm/src/lj_mjit.c` (or `vm/src/ljamalg.c`).
