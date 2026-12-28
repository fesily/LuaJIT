# Sysprof regression tests

Run from the repository root on Linux x64 with JIT, FFI and sysprof enabled.
The native test also uses a C compiler and Python 3.

```sh
make -j4
sh test/sysprof/native.sh
src/luajit test/sysprof/lifecycle.lua
src/luajit test/sysprof/symbols.lua
src/luajit -joff test/sysprof/symbols.lua
cc -Isrc test/sysprof/owner.c src/libluajit.a -lm -ldl -pthread -o /tmp/sysprof-owner
/tmp/sysprof-owner
```

* `native.sh` exercises counters, leaf and callgraph sampling through a
  compiled loop calling two nested C functions. The Linux native walk
  terminates at the first JIT frame. Set `LUAJIT` to test a different binary.
* `lifecycle.lua` checks live source positions through trace GC, ID reuse,
  growing the trace array and a full flush. For a VM with the optional
  machine code reuse patch enabled, run
  `src/luajit test/sysprof/lifecycle.lua reuse` to also require actual
  address reuse while a pinned trace survives a 128 KiB code budget.
* `symbols.lua` checks older stream versions, recycled IDs and overlapping
  machine code ranges, including partial overwrites of multiple ranges.
* `owner.c` checks VM ownership, implicit shutdown, a writer stopping during
  a sample and subsequent restart via the public C API.
