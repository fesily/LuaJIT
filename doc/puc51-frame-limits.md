# Lua 5.1 frame limits on x64 GC64

The initial PUC 5.1 CallInfo capacity allows 16,383 live calls. After
the first overflow the limit is 19,999. A tail call needs a free record
before the VM can replace the caller. Ordinary tail recursion therefore
uses constant space. Vararg markers do not consume a separate record.
When a call overflows, the handler runs with the doubled capacity. The
VM trims it after unwinding enough frames to fit the normal limit.

C re-entry has a separate limit of 200, including protected calls,
callbacks and metamethods. Resuming a coroutine transfers the resumer's
C depth while leaving the coroutine's Lua frame budget independent.
The recorder guards inlined calls by stack size and checks the inherited
depth for C re-entry. Near either limit, the interpreter counts live
frames and reports the failing call site.
