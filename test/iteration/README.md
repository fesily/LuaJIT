# Lua 5.1 table iteration

On x64 GC64, LUA_COMPAT_TABLE_ITERATION follows LUAJIT_ENABLE_LUA51COMPAT
(default on). Other targets leave it disabled. Explicitly defining the
macro to 1 requires x64 GC64. Disable it with CMake
-DLUA_COMPAT_TABLE_ITERATION=OFF or
Make XCFLAGS=-DLUA_COMPAT_TABLE_ITERATION=0 to use the previous DS paths.
CTest registers the order checks when the build enables iteration
compatibility, the DS Lua 5.1 string hash and the JIT.

LUA_COMPAT_DEADKEY defaults to 0. Use -DLUA_COMPAT_DEADKEY=ON in CMake
or XCFLAGS=-DLUA_COMPAT_DEADKEY=1 with Make. Rebuild the host tools and
the target together in a clean directory when changing flags.

When enabled, collection can change where a deleted string key lands
on reinsertion. This matches the Lua 5.1 mechanism. Different GC schedules
can still produce different orders. Pointer keys, arbitrary dynamic
constructors and serialized templates are not guaranteed to iterate
identically across VMs.

CTest runs constructors.lua and deadkey.lua with JIT off and on for both
collectors. It also runs regression.lua when jit.util is available.
For manual testing from src, run the following for each JIT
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
table. In the first unfinished batch, a simple local followed by
locals and constants allows delayed list stores around the first keyed
write. Keeping one early local store gives the recorder a snapshot
boundary. For other writes the parser can save and restore pending
values. When registers are scarce or several writes affect a long batch,
it probes a temporary table of pending indices. Repeated probes share
one template per range to limit bytecode growth. Using a table lookup
keeps cdata keys distinct from numeric indices. A full frame can use
slot 250 for this lookup while the expression limit stays at 249 slots.

TNEW can preallocate up to 2048 positive array indices. Larger fixed
lists use TDUP even when the first field is dynamic. This preserves
Lua 5.1's rounded capacity and avoids an early rehash that can change
the order of subsequent iteration.

A final open call contributes no fixed fields to either kind of table.
Array growth and table.clear preserve the logical singleton hash.
When TSETM grows
a fresh list initialized by straight-line array stores, the trace can
allocate its final size directly. Other resizes fall back to the VM to
preserve the array boundary and reinsertion order. This can prevent
loop compilation. The length checks for lists with holes target the
specific PUC 5.1.5 implementation.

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

source-order.lua emits 6591 snapshots with GC stopped. The last 90
include length before the subsequent writes and order after them.
bench-constructors.lua reports the median ns per construction over seven
rounds, retaining tables in a ring. Each workload gets its own loop
prototype to isolate JIT blacklisting. Dynamic keys alternate between 0 and
1. The 49-entry cases stress the largest possible unflushed list batch.

For parser cost, run bench-parse.lua with -joff and -jon. It compiles
source without executing the generated chunk. For process medians,
alternate the two builds on the same CPU and collect five runs each.
