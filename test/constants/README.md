# Large source constructors on dontstarve

Experimental x64 GC64 build on b376687c. Both switches default off.
Use clean, separate build directories for each set of flags, including host tools.

    make -C src -j4 BUILDMODE=static XCFLAGS="-DLJ_OPT_LIST_COUNTER=1 -DLJ_OPT_KEXT=1"
    src/luajit -joff test/constants/check.lua both
    src/luajit -jon test/constants/check.lua both
    src/luajit -jon test/constants/bench.lua list 1000000
    src/luajit -jon test/constants/bench.lua nested 200000
    src/luajit -jon test/constants/small.lua
    src/luajit -jon test/constants/wide.lua
    src/luajit -jon test/constants/prefix.lua

For a single switch use counter or ext as the check.lua argument.
The list counter is inspired by the StarveJIT giant save work in
[expr_table](https://github.com/f1sherb0y/StarveJIT/blob/df9ff50/vm/src/lj_parse.c).
It begins at index 32768 or later after observing a runtime list store.
Pure constant lists keep their TDUP template. The table moves above two
counter slots so the final TSETM can still use its normal register layout.
Starting late can cost one numeric constant. Register pressure can prevent
activation or limit the complexity of nested expressions.

The independent KEXT experiment reuses the native numeric and GC pools.
Indices through 65535 retain a single AD instruction. Higher indices
emit a KEXT prefix and the original AD instruction. The VM dispatches
once, at the prefix. It combines the high eight and low sixteen bits
and enters the selected operation with the full index. TDUP and TSETM
use dedicated copies generated from the same DynASM helpers so retries
recover high bits after GC or array growth. The recorder reads both
words with the snapshot PC on KEXT. MULTRES handling recognizes a
prefixed TSETM at dispatch, stitching and trace exits.
The parser reserves space for high TDUP indices when starting a constructor.
If an inner field first crosses the threshold, the outer constructor can
continue with TNEW and explicit stores. Comparison and upvalue assignment
can use a temporary register. This design needs no pinned constant map,
GCproto extension, separate GC traversal or new dump section.

The private dump version changes with KEXT. Tests check native string.dump
output from source. Cross-version loading, third-party readers and the game
host's optional PUC dump callback are outside this experiment. The 24-bit
operand capacity is an encoding limit. Allocation, register, branch and
bytecode size limits still apply. The input here is synthetic Lua source.

## Verification and measurements

Compared to the suffix version at 9638b2d3 with both switches enabled.
Linux x64 GC64 static builds, CPU 2, classic GC. Run the same scripts
on both binaries. Alternate builds for each process and repeat with
-joff and -jon. All inputs are synthetic. The bench.lua timings cover
compilation and first execution separately. Peak process RSS includes
source generation and is read before dumping or checking results.
Large one-shot constructors may run entirely in the interpreter.

Disassembly of lj_vm.o matches dontstarve b376687c for KSTR, KNUM,
KCDATA, GGET, GSET, FNEW, TDUP and TSETM after normalizing relocation
addresses. Use objdump -d --disassemble=lj_BC_KNUM src/lj_vm.o for
one example. The VM object text reported by size grows by 297 bytes
compared to the suffix build.

Nine-process medians off / on. small.lua measures ns per iteration.
wide.lua times a call containing 70k initializations and one million
additions using a large numeric index in ms. It checks for a trace with
JIT enabled.

| Case | Suffix | Prefix |
|---|---:|---:|
| Small mixed loop, ns | 51.94 / 34.70 | 52.05 / 34.26 |
| Wide numeric loop, ms | 3.178 / 0.542 | 3.094 / 0.518 |

Ten-process medians off / on from bench.lua.

| Input | Encoding | Compile ms | Execute ms | Peak MiB | Dump MiB |
|---|---|---:|---:|---:|---:|
| 1M dynamic list | suffix | 42.400 / 42.273 | 4.435 / 4.400 | 28.387 / 28.371 | 9.5356 |
| 1M dynamic list | prefix | 42.642 / 41.832 | 4.469 / 4.409 | 28.375 / 28.387 | 9.5356 |
| 200k nested tables | suffix | 114.832 / 103.538 | 12.578 / 18.738 | 80.850 / 82.953 | 6.5528 |
| 200k nested tables | prefix | 120.757 / 125.779 | 13.364 / 19.925 | 80.832 / 82.953 | 6.5528 |
| 262144 numeric loads | suffix | 52.482 / 48.307 | 0.301 / 0.266 | 29.797 / 29.270 | 3.6876 |
| 262144 numeric loads | prefix | 46.248 / 48.914 | 0.160 / 0.155 | 29.830 / 29.270 | 3.6875 |

Nested table timings varied substantially across runs. In a separate
16-pair alternating run per mode, the median paired compile change was
+4.5% / +6.0% and the execution change was -0.8% / +2.3%. The observed
compile cost merits investigation before enabling this by default.

check.lua passed with counter, ext and both. prefix.lua exercises the
65535/65536 boundary, relocated globals and closures, GC pressure,
MULTRES growth with a count hook and numeric loop initializers. Both
JIT modes passed on classic and Arena GC assertion builds. The upstream
suite retained the same five baseline failures (136, 137, 294, 295, 366).
Both modes completed and dumped one million nested tables and 2.2M
numeric loads on the combined build.

## Delayed key log experiment

This branch starts at 63880fe6, retaining Counter and the standalone
KEXT prefix. There is no direct jump table. Add either or both options
to the clean build above. They default off.

* -DLJ_OPT_TDUP_LAZY=1 keeps up to two string keys in local TValue slots.
  Parser constants anchor the strings. A third logged key or a non-string
  key moves the log to a stack-rooted table. Hash replay still runs.
* -DLJ_OPT_TDUP_SMALL=1 skips replay for one or two distinct logged string
  fields at the final two-node capacity with no array.

For a diagnostic control only, apply test/constants/no-tdup.patch in a
separate clean tree and use the baseline flags. It forces runtime stores
for the benchmark. It may change semantics for mixed constructors.
Do not use this control in production.

    scenes=../StarveJIT/tests/dst_gameplay
    for mode in off on; do
      src/luajit -j$mode test/constants/spill.lua
      src/luajit -j$mode test/constants/order.lua > order-$mode.txt
      src/luajit -j$mode test/constants/bench.lua nested 200000
      src/luajit -j$mode test/constants/usage.lua "$scenes"/scenes/*.lua "$scenes"/harness.lua
    done
    LUA_PATH='src/?.lua;;' src/luajit test/constants/count.lua "$scenes"/scenes/*.lua "$scenes"/harness.lua
    gcc -O2 -Isrc test/constants/profile.c \
      -Wl,--wrap=lj_parse,--wrap=lj_gc_step,--wrap=lj_mem_grow \
      -Wl,--wrap=lj_mem_newgco,--wrap=lj_mem_realloc,--wrap=lj_tab_rehash_bykeys \
      src/libluajit.a -lm -ldl -o profile
    ./profile

Seven rotating process runs per build and JIT mode, pinned to one CPU,
Linux x64 GC64. Medians below are JIT off / on. Each total is the median
of paired compile plus first call times. Peak RSS includes source creation.
The profiler counts requests visible through linker wrappers during parsing.

| 200k nested tables | Compile ms | Total ms | Peak MiB | Requests | Hash replays |
|---|---:|---:|---:|---:|---:|
| Prefix | 137.7 / 127.0 | 152.3 / 148.0 | 80.8 / 83.0 | 1200028 | 200000 |
| Lazy | 99.4 / 95.3 | 125.0 / 132.5 | 71.4 / 71.2 | 800027 | 200000 |
| Small | 100.7 / 122.5 | 134.3 / 135.3 | 75.5 / 76.1 | 800028 | 0 |
| Both | 83.1 / 83.0 | 93.9 / 94.1 | 70.3 / 70.2 | 400027 | 0 |
| No TDUP control | 61.4 / 66.6 | 73.2 / 75.2 | 44.7 / 49.8 | 200028 | 0 |

The giant source contains 200k independent two-field constructors used
once. Without TDUP its dump grew from 6.55 to 8.46 MiB. First execution
includes GC and varies with how much work happened during compilation.

| Build | Six scripts compile ms | Two fields ns/table | Eight fields ns/table |
|---|---:|---:|---:|
| Prefix | 3.46 / 3.47 | 39.9 / 30.0 | 49.8 / 40.1 |
| Lazy | 3.38 / 3.26 | 41.5 / 26.7 | 50.0 / 36.3 |
| Small | 3.43 / 3.73 | 39.9 / 28.8 | 49.7 / 38.1 |
| Both | 3.38 / 3.44 | 38.9 / 27.4 | 48.7 / 37.2 |
| No TDUP control | 3.42 / 3.24 | 46.7 / 31.0 | 83.3 / 62.8 |

The StarveJIT gameplay simulations were compiled only. Their 272 TDUP
and 62 TNEW sites are static counts. No KEXT was needed. Classic GC
dumps matched 63880fe6 byte for byte with Lazy and Both. The repeated
construction tests are synthetic and keep the last 64 tables alive.
Small timing changes on unchanged bytecode should be treated as noise.
Compare order files to 63880fe6 within the same GC configuration.

## GC constant threshold experiment

Based on b6fde5f1 with Counter, standalone KEXT, lazy logging and small
hash replay elision. The following optional switches default off.

* LJ_OPT_TDUP_LIMIT=N stops starting templates when the current function
  has N GC constants. Existing templates still finish. The unconditional
  variant is a diagnostic control with known semantic differences.
* Add LJ_OPT_TDUP_GUARD=1 to restrict fallback to a pair of distinct
  string keys with constant non-nil values, no intervening instructions
  and a closing brace immediately after the second field. The first
  field reserves a template slot while parsing the second expression.
  Unmatched constructors keep TDUP, including wide TDUP when necessary.
  This experiment requires KEXT, lazy logging and the DS parser patch.

Use clean directories for each build. Omit both final switches for the
baseline. Use 8 instead of 65280 to force fallback in small test inputs.

    make -C src -j4 BUILDMODE=static XCFLAGS="-DLJ_OPT_LIST_COUNTER=1 -DLJ_OPT_KEXT=1 -DLJ_OPT_TDUP_LAZY=1 -DLJ_OPT_TDUP_SMALL=1 -DLJ_OPT_TDUP_LIMIT=65280 -DLJ_OPT_TDUP_GUARD=1"
    export LUA_PATH='src/?.lua;;'
    for mode in off on; do
      src/luajit -j$mode test/constants/check.lua both
      src/luajit -j$mode test/constants/prefix.lua
      src/luajit -j$mode test/constants/spill.lua
      src/luajit -j$mode test/constants/limit.lua 65280
      src/luajit -j$mode test/constants/order.lua 8 > order-$mode.txt
      src/luajit -j$mode test/constants/bench.lua nested 200000 count
      src/luajit -j$mode test/constants/bench.lua fixed 200000 count
    done

Run limit.lua only on guarded builds with the matching threshold. For the
order comparison use the baseline and both threshold-8 builds. All 16384
guarded snapshots matched the baseline in both JIT modes. Unconditional
fallback changed 220 snapshots after subsequent mutations of tables with
nil fields. For a dynamic v=7, {a=v,a=2} gives 7 with the baseline and
guarded build, 2 with unconditional fallback. This compares against the
existing compiler. It does not specify a portable order for repeated keys.
The classic GC upstream suite retained the five known failures in both
modes. Arena GC assertion tests included the guarded threshold-8 build.

### Static prefix counts

200k nested {x=i.5,y=0} constructors, with a different decimal per row.
65536 means filling every narrow slot, including index 65535.

| Policy | Wide TDUP | Wide KSTR | Wide KNUM | Total KEXT |
|---|---:|---:|---:|---:|
| Baseline | 134464 | 0 | 0 | 134464 |
| Limit 65536 | 0 | 268928 | 68928 | 337856 |
| Limit 65534 | 0 | 0 | 68930 | 68930 |
| Limit 65280, either variant | 0 | 0 | 69184 | 69184 |

Two slots suffice for x and y in this dataset. Reserving 256 slots is an
experimental margin and cannot guarantee narrow operands. Once the key
or number pools grow, runtime stores can require additional prefixes.
With repeated small integers the guarded 65280 build used zero prefixes
for 200k rows. With one million distinct decimals the count went from
934464 to 869184. KEXT remains necessary for other large constants.

### Linux x64 GC64, guarded limit 65280

Rotating processes pinned to one CPU. Each pair is JIT off / on. CPU
times in ms, medians of 9 runs for decimals, 7 for fixed values and 5
for a million rows. Total is the median of compile plus first execution
per process. Peak RSS includes source generation and excludes dumping.
Static counts were collected separately. The outer chunk runs once.

| Input | Build | Compile | First execution | Total | Peak MiB | Dump MiB |
|---|---|---:|---:|---:|---:|---:|
| 200k decimals | Base | 88.6 / 75.9 | 9.4 / 10.5 | 97.4 / 84.9 | 70.3 / 70.5 | 6.55 |
| 200k decimals | Guard | 82.0 / 91.1 | 10.1 / 9.8 | 91.8 / 104.6 | 57.4 / 57.6 | 8.81 |
| 200k fixed | Base | 70.4 / 69.7 | 9.5 / 9.2 | 79.4 / 78.8 | 67.2 / 67.4 | 5.60 |
| 200k fixed | Guard | 49.9 / 50.1 | 15.8 / 15.3 | 69.5 / 65.7 | 48.5 / 48.6 | 7.40 |
| 1M decimals | Base | 454.6 / 513.3 | 51.7 / 52.6 | 515.3 / 580.6 | 341.2 / 341.3 | 34.02 |
| 1M decimals | Guard | 532.8 / 451.4 | 50.7 / 49.8 | 581.2 / 498.1 | 253.5 / 253.7 | 51.54 |

The decimal workloads show no consistent speedup across modes and sizes.
Memory savings are more consistent, at the cost of larger dumps. These
synthetic cases do not measure steady-state game execution.
