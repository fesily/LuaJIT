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
