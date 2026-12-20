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

## Direct dispatch and nested constructor experiments

Keep Counter and KEXT enabled as above. Add either or both flags to
XCFLAGS in clean builds. Both are experimental and default off.

* -DLJ_OPT_KEXT_JUMP=1 selects one of eight static targets using B.
  The second word still carries its opcode. The jump table costs 64 bytes
  per x64 VM. The VM object text shrank from 18707 to 18647 bytes.
  Ordinary handlers have no new checks. This private dump format differs
  from the earlier prefix format.
* -DLJ_OPT_TDUP_SMALL=1 skips the dontstarve template hash rebuild only
  for one or two distinct logged string keys, no array and two hash nodes.
  The temporary key log remains available for all other cases. This switch
  does not require KEXT or change the dump format.

On Linux x64 GC64, ten alternating processes per mode pinned to one CPU
gave these medians in ms per call including a 70k assignment prelude and
1M loop iterations. Each process used the median of nine warmed calls.
The JIT results include the prelude and any interpreter work.

| Workload | Chain off | Jump off | Chain on | Jump on |
|---|---:|---:|---:|---:|
| wide.lua | 3.282 | 5.086 | 0.512 | 0.538 |
| str | 3.160 | 3.068 | 0.277 | 0.293 |
| get | 3.202 | 3.234 | 0.291 | 0.293 |
| set | 3.252 | 3.083 | 0.280 | 0.282 |
| mixed | 9.156 | 8.764 | 3.030 | 3.054 |

    for mode in off on; do
      src/luajit -j$mode test/constants/wide.lua
      for op in str get set mixed; do
        src/luajit -j$mode test/constants/dispatch.lua $op
      done
      src/luajit -j$mode test/constants/order.lua > order-$mode.txt
      src/luajit -j$mode test/constants/bench.lua nested 200000
      src/luajit -j$mode test/constants/bench.lua nested 200000 stop-after-compile
    done

Compare order files with the previous prefix build using the same GC.
All 16384 snapshots matched within each GC configuration. Classic and
Arena produce different orders even on the baseline. The upstream tests
retained failures 136, 137, 294, 295 and 366 on classic GC.

### Where the compilation time goes

To control for process layout, a separate diagnostic linked renamed
suffix (9638b2d3) and prefix (63880fe6) parser objects into one executable.
Forked children started with the same Lua state and input, rotated
parser order, and compiled without executing the resulting prototypes.
Across 20 pairs per GC mode the median paired change in parser CPU time
was +1.50% with automatic GC and +0.60% with GC stopped. Descriptive 95%
bootstrap intervals were [-1.89%, +9.43%] and [-1.80%, +2.83%].
This does not establish a repeatable prefix penalty or rule one out.
Disabling wide TDUP relocation gave no clear improvement. Bytecode
buffer growth took about 0.13 ms over 18 calls in both layouts.

For the common parser cost, build this probe against each static library.

    gcc -O2 -Isrc test/constants/profile.c \
      -Wl,--wrap=lj_parse,--wrap=lj_gc_step,--wrap=lj_mem_grow \
      -Wl,--wrap=lj_mem_newgco,--wrap=lj_mem_realloc,--wrap=lj_tab_rehash_bykeys \
      src/libluajit.a -lm -ldl -o profile
    ./profile

For 200k nested {x=i.5,y=0} templates, jumping alone left all 200k
hash rebuilds in place. The small-template shortcut removed all of them.
Observed nonzero requests at the wrapped allocation entry points fell
from 1200028 to 800028 and cumulative requested bytes from 80254645 to
57854645. These counts exclude calls resolved inside an object file.
They do not measure peak memory. Instrumentation affects timing.

16 alternating processes per variant, JIT off, chain dispatch. Each column
is a separate median. Peak RSS includes input preparation through first
execution. The last two rows stop GC only after compilation.

| Variant | Compile ms | First call ms | Total ms | Peak MiB |
|---|---:|---:|---:|---:|
| Prefix | 135.64 | 13.56 | 149.59 | 80.84 |
| Small | 107.77 | 33.47 | 140.37 | 75.47 |
| Prefix, stop | 131.16 | 13.90 | 144.90 | 80.84 |
| Small, stop | 98.58 | 11.87 | 110.42 | 82.86 |

GC timing shifts work into the first call. Compare totals with automatic
GC for normal use. In a separate eight-run rotation with JIT enabled,
compile medians were 113.98 ms for prefix, 126.26 for jump, 101.89 for
small and 94.23 for both. Timings vary across processes. This workload
constructs the outer table once and does not measure steady-state traces.
