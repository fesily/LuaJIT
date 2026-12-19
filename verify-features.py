"""Build isolated feature branches from the current repository."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

NAMES = ['mjit', 'pic', 'eviction', 'vararg-trace', 'band-fold', 'string-case', 'table-remove', 'patterns', 'gengc', 'slab', 'warm-alloc', 'profiler', 'bc-verifier', 'gc-verifier', 'ir-verifier', 'luac51', 'constants', 'wide-jumps', 'upvalues', 'bytecode-policy', 'namespace', 'vararg', 'iteration', 'tailcall', 'debug-hooks', 'random', 'minmax', 'msvcr90', 'exponent', 'lexer', 'reader', 'format', 'stdlib51']
NAMES += ['mjit-late', 'direct-call', 'closures', 'shapes', 'mcode']
BASE = "b82d612fe6d4d9901e63cb9fb9d7ddd201b03180"

def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()

def verify(name):
    if name not in NAMES:
        raise SystemExit("Unknown feature " + name)
    for prefix in ("refs/heads/", "refs/remotes/origin/"):
        ref = prefix + "feature/" + name
        if subprocess.run(["git", "show-ref", "--verify", "--quiet", ref]).returncode == 0:
            break
    else:
        raise SystemExit("Missing branch feature/" + name)
    commit = git("rev-parse", ref)
    if git("show", "-s", "--format=%P", commit) != BASE:
        raise SystemExit("Unexpected parent of " + ref)
    with tempfile.TemporaryDirectory(prefix="vm-", dir=".") as temp:
        root = Path(temp)
        archive = root / "vm.tar"
        subprocess.run(["git", "archive", "-o", archive, commit], check=True)
        subprocess.run(["tar", "-xf", "vm.tar"], cwd=root, check=True)
        subprocess.run(["make", "-C", "src", "-j4", "BUILDMODE=static"], cwd=root, check=True)
        subprocess.run(["sh", "features/" + name + "/test.sh"], cwd=root, check=True, timeout=90)

if __name__ == "__main__":
    os.chdir(Path(__file__).resolve().parent)
    for name in sys.argv[1:] or NAMES:
        verify(name)
