# Large source constructors on dontstarve

The KEXT option requires x64 GC64. Both switches default off.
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

The independent KEXT option reuses the native numeric and GC pools.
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
host's optional PUC dump callback are outside this test suite. The 24-bit
operand capacity is an encoding limit. Allocation, register, branch and
bytecode size limits still apply. The input here is synthetic Lua source.
