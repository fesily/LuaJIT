## Capacity experiment

Based on iteration-ds at 1d814bbe. The experiment applies to x64 GC64
with LUA_COMPAT_TABLE_ITERATION enabled. No change to the public Lua API.
GCtab.asize holds the number of usable positive indices. TNEW, bytecode
templates and the table allocation API retain their existing size encoding.
The VM compares the unsigned offset key - 1 with capacity. AREF keeps
logical keys for alias analysis and snapshot reconstruction.

Run from src after a clean static build. Use both -joff and -jon for the
bounds, memory and timing scripts. Run ir.lua with the JIT enabled.

    ./luajit -jon ../test/iteration/bounds.lua
    ./luajit -jon ../test/iteration/memory.lua
    ./luajit -jon ../test/iteration/ir.lua
    ./luajit -jon ../test/iteration/cross.lua write /tmp/array-source
    ./luajit -jon ../test/iteration/cross.lua read /tmp/array-source

Use a different VM for read to check interoperability. The two files have
.bc and .buf extensions. memory.lua measures live bytes charged to the VM
per preallocated table, excluding the outer table. It does not measure RSS.
ir.lua dumps linear, masked and indirect accesses in that order. traceinfo
counts IR slots including instructions eliminated during optimization.

This branch stores key 1 at physical slot 0. The x64 JIT adjusts the
register on a table array FLOAD and folds the offset into colocated
references. The GC pointer in the table still points to the real allocation.
