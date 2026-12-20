# Reversible trace entries for debug hooks

LJ_OPT_HOOK_REPATCH defaults to 0. Enable it for synchronous hook
changes on x64 GC64. From a clean Linux checkout run

    make -C src -j4 BUILDMODE=static XCFLAGS="-DLJ_OPT_HOOK_REPATCH=1"
    python3 test/hook-repatch/run.py

The runner also accepts a path to a built executable beside its headers
and jit/vmdef.lua. It needs Python 3 and a C compiler. It builds a
temporary C module and sends SIGINT only to its own child process.

## Behavior

The first active event mask restores the interpreter bytecodes of
installed root traces. The last mask removal restores eligible entries.
Changing one nonempty mask to another does not trigger a scan. Each
trace saves its own instruction in existing GC64 padding. A dead or
flushed trace cannot reclaim its old entry. Repatch checks the original
instruction and prototype JIT policy, including the matching FORI for
numeric loops. Existing compiled callers can still link to code after
an individual trace ID is flushed, as in normal LuaJIT.

Both transitions scan the allocated trace table, including empty slots.
Trace memory stays allocated until normal collection or invalidation.
The event mask is shared by the VM. Lua callbacks remain per coroutine
in dontstarve. Hook changes do not preempt running machine code.

Use the option only when the host changes hooks synchronously on the
VM thread. The command-line frontend marks its own asynchronous SIGINT
installation to skip the trace walk. This exception does not apply to
arbitrary host signal handlers or concurrent calls into the same VM.

## Coverage

- Compare filtered event counts and hashes for five hook masks and five
  execution shapes with the interpreter. Check code bytes, addresses
  and recording events across warm and cold transitions.
- Install hooks from trace start, record and stop observers. Verify
  numeric and pairs loops stop recording immediately.
- Exercise GC, reuse of freed IDs, flush by ID/function/all, function
  disable and re-enable, recursive disable inside a callback and iterator
  despecialization. Inspect entry instructions directly.
- Install a C hook from a linked stitch and count calls after its return.
  Check the frontend still reports an interrupt with warmed traces.
