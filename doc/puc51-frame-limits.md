# Lua 5.1 frame limits on x64 GC64

The interpreter enforces these limits. With the JIT engine enabled, the
host can call `jit.off(chunk, true)` before running a compatibility chunk.
This also covers its nested functions. Separately loaded modules can still
compile, so apply the same setting to any module that needs the exact limits.

The initial PUC 5.1 CallInfo capacity allows 16,383 live calls. After
the first overflow the limit is 19,999. A tail call needs a free record
before the VM can replace the caller. Ordinary tail recursion therefore
uses constant space. Vararg markers do not consume a separate record.
When a call overflows, the handler runs with the doubled capacity. The
VM trims it after unwinding enough frames to fit the normal limit.

C re-entry has a separate limit of 200, including protected calls,
callbacks and metamethods. The interpreter counts live entries on calls,
returns and error unwinds. Each resume replaces the previous resumer's
contribution in constant time. This preserves suspended entries and keeps
each coroutine's Lua frame budget independent.

Compiled calls can cross a limit without raising an error inside the trace.
Snapshot restoration adds the newly materialized protected calls and
metamethod continuations to the C depth. The interpreter refreshes the
CallInfo upper bound on trace exit and recounts live frames when that
bound runs out of room.
