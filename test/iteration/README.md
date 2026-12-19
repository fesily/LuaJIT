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

CTest runs regression.lua and deadkey.lua with JIT off and on for both
collectors. For manual testing from src, run the following for each JIT
mode, passing on to deadkey.lua for the opt-in build.

    ./luajit -jon ../test/iteration/regression.lua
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
