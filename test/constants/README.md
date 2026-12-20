# Large source constructors on dontstarve

Experimental x64 GC64 build on b376687c. Both switches default off.
Use clean, separate build directories for each set of flags, including host tools.

    make -C src -j4 BUILDMODE=static XCFLAGS="-DLJ_OPT_LIST_COUNTER=1 -DLJ_OPT_KEXT=1"
    src/luajit -joff test/constants/check.lua both
    src/luajit -jon test/constants/check.lua both
    src/luajit -jon test/constants/bench.lua list 1000000
    src/luajit -jon test/constants/bench.lua nested 200000
    src/luajit -jon test/constants/small.lua

For a single switch use counter or ext as the check.lua argument.
The list counter is inspired by the StarveJIT giant save work in
[expr_table](https://github.com/f1sherb0y/StarveJIT/blob/df9ff50/vm/src/lj_parse.c).
It begins at index 32768 or later after observing a runtime list store.
Pure constant lists keep their TDUP template. The table moves above two
counter slots so the final TSETM can still use its normal register layout.
Starting late can cost one numeric constant. Register pressure can prevent
activation or limit the complexity of nested expressions.

The independent KEXT experiment reuses the native numeric and GC pools.
An escaped D operand (65535) takes the full index from the upper 24 bits
of the following KEXT word. That word dispatches as a no-op. This adds a
test to selected VM instructions and an extra dispatch for large indices.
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

## Measurements

Linux x64 static builds, classic GC, CPU 2, median of five fresh processes
per workload and JIT setting, alternating the build order. bench.lua reports
compile CPU ms, first execution CPU ms, peak process RSS through execution
in MiB (including source generation), native dump MiB, numeric and GC
constant counts. For DS-wrapped constructors the counts refer to the child.
Validation and dumping are outside the timed region. One-shot source
construction need not trigger tracing. check.lua also exercises a hot loop.

| Input | Flags | Compile off/on ms | Execute off/on ms | Peak on MiB | Dump MiB |
|---|---|---:|---:|---:|---:|
| 90k dynamic list | base | 7.24 / 6.77 | 0.43 / 0.42 | 5.47 | 1.02 |
| 90k dynamic list | both | 4.59 / 4.25 | 0.49 / 0.49 | 3.79 | 0.86 |
| 1M dynamic list | counter | 44.95 / 43.87 | 4.92 / 5.03 | 28.37 | 9.54 |
| 1M dynamic list | ext | 70.45 / 69.85 | 4.62 / 4.74 | 54.90 | 16.60 |
| 1M dynamic list | both | 44.19 / 44.53 | 4.79 / 5.18 | 28.37 | 9.54 |
| 200k nested tables | ext | 159.43 / 159.51 | 16.33 / 16.47 | 85.81 | 7.52 |
| 200k nested tables | both | 131.61 / 125.17 | 14.62 / 14.07 | 80.99 | 6.55 |

Base fails on both larger inputs. Counter alone fails on 200k templates.
A separate stress run checked 1M distinct nested templates and 2.2M numeric
constants in both modes. The small workload took 54.85 / 35.26 ns on base
and 55.48 / 35.70 ns with both flags (nine processes, seven samples each).
