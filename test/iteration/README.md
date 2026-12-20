# Lua 5.1 table iteration

On x64, LUA_COMPAT_TABLE_ITERATION follows LUAJIT_ENABLE_LUA51COMPAT
(default on). Disable it with CMake -DLUA_COMPAT_TABLE_ITERATION=OFF or
Make XCFLAGS=-DLUA_COMPAT_TABLE_ITERATION=0 to use the previous DS paths.
The order checks assume the DS Lua 5.1 string hash is enabled.

LUA_COMPAT_DEADKEY defaults to 0. Use -DLUA_COMPAT_DEADKEY=ON in CMake
or XCFLAGS=-DLUA_COMPAT_DEADKEY=1 with Make. Rebuild the host tools and
the target together in a clean directory when changing flags.

When enabled, collection can change where a deleted string key lands
on reinsertion. This matches the Lua 5.1 mechanism. Different GC schedules
can still produce different orders. Pointer keys, arbitrary dynamic
constructors and serialized templates are not guaranteed to iterate
identically across VMs.

CTest runs regression.lua, constructors.lua and deadkey.lua with JIT off and on for both
collectors. For manual testing from src, run the following for each JIT
mode, passing on to deadkey.lua for the opt-in build.

    ./luajit -jon ../test/iteration/regression.lua
    ./luajit -jon ../test/iteration/constructors.lua
    ./luajit -jon ../test/iteration/deadkey.lua off
    ./luajit -jon ../test/iteration/bench.lua
    ./luajit -jon ../test/iteration/bench-deadkey.lua
    ./luajit -jon ../test/iteration/seeded.lua auto bench

The first two benchmarks report ns per operation. pairs128 measures a
whole traversal. The churn benchmark includes the cost of any GC and the
allocation pressure used to trigger automatic GC. The seeded benchmark
reports microseconds per synthetic seed, including table construction,
mixed numeric and string updates, traversal and random draws.

For differential checks, compare stdout with PUC Lua 5.1.5. Run churn.lua
with stop, collect 90 or auto for 10,000 snapshots. Run seeded.lua with
stop or auto and omit bench for 1,000 placement scores. A matching score
does not prove identical traversal. Neither script runs actual game code.

## Source constructors

Lua 5.1 flushes list fields in batches of 50. A pending list value wins
over a keyed write to its slot, even when the RHS has side effects.
The compiler keeps constant prefixes in TDUP. For a first dynamic key
after a dense constant prefix, it can probe the freshly duplicated
table. Mixed batches may require saving dynamic values and restoring
them after a keyed store. Near the register limit the compiler can use
a temporary membership table instead. Large mixed batches cost more
than ordinary list constructors.

The final multi-result expression does not contribute a fixed element
to a mixed table's initial array size. When TSETM would grow the array
of a table with a hash part, the recorder defers that resize to the VM
to preserve reinsertion order. This can prevent compilation of the loop.
List-only constructors retain the original size hint.

The bytecode writer uses the existing dontstarve format. There is no
capacity padding, hint or instruction scan. A dump can lose spare slots
and change later traversal. Recompile from source when order matters.

From src, run the same source on PUC Lua 5.1.5 and the compatibility VM.

    lua5.1 ../test/iteration/source-order.lua >puc.out
    ./luajit -joff ../test/iteration/source-order.lua >off.out
    ./luajit -jon ../test/iteration/source-order.lua >on.out
    cmp puc.out off.out
    cmp puc.out on.out
    ./luajit -joff ../test/iteration/bench-constructors.lua
    ./luajit -jon ../test/iteration/bench-constructors.lua

source-order.lua emits 6501 ordered key/value snapshots with GC stopped.
bench-constructors.lua reports the median ns per construction over seven
rounds, retaining tables in a ring. Dynamic keys alternate between 0 and
1. The 49-entry cases stress the largest possible unflushed list batch.

For parser cost, run bench-parse.lua with -joff and -jon. It compiles
source without executing the generated chunk. For process medians,
alternate the two builds on the same CPU and collect five runs each.
