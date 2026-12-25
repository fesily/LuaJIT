"""Run from the project root against an enabled Linux static build."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
exe = Path(sys.argv[1] if len(sys.argv) > 1 else "src/luajit").resolve()
os.environ["LUA_PATH"] = str(exe.parent / "?.lua") + ";;"


def run(name, *args, mode="-jon"):
    return subprocess.check_output(
        [exe, mode, tests / name, *args], text=True, timeout=30
    ).strip()


for shape in ("numeric", "generic", "pairs", "loop", "func"):
    for mask in ("c", "r", "l", "count", "crl"):
        ref = run("events.lua", mask, shape, mode="-joff").split()
        got = run("events.lua", mask, shape).split()
        assert int(ref[0]) > 0 and got[:2] == ref[:2], (shape, mask, ref, got)
        assert got[2:] == ["true", "true", "0", "0"], (shape, mask, got)
print("25 event and cache checks passed")
for phase in ("start", "record", "stop"):
    for shape in ("numeric", "pairs"):
        print(run("observer.lua", phase, shape))
print(run("state.lua"))
print(run("invalidation.lua"))
with tempfile.TemporaryDirectory() as tmp:
    lib = Path(tmp) / "stitch.so"
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-shared", "-fPIC",
                    "-I", exe.parent, tests / "stitch.c", "-o", lib], check=True)
    for mode in ("-joff", "-jon"):
        print(run("stitch.lua", lib, mode=mode))

# The frontend installs its interrupt hook asynchronously. Interrupt only
# the subprocess started here, after it has warmed a separate function.
script = """
jit.off(true)
local function warm()
  local s=0
  for i=1,10000 do s=s+i end
  return s
end
assert(warm()==50005000)
assert(require("jit.util").traceinfo(1))
print("ready")
io.flush()
while true do end
"""
with subprocess.Popen([exe, "-e", script], stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, text=True) as child:
    try:
        assert child.stdout.readline().strip() == "ready"
        child.send_signal(signal.SIGINT)
        _, error = child.communicate(timeout=10)
        assert child.returncode > 0 and "interrupted!" in error, error
    finally:
        if child.poll() is None:
            child.kill()
print("interrupt OK")
