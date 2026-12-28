#!/bin/sh
# Linux x64, with JIT, FFI and sysprof enabled. Override LUAJIT to test another build.
set -eu
root=$(CDPATH= cd "$(dirname "$0")/../.." && pwd)
vm=${LUAJIT:-"$root/src/luajit"}
export LUA_PATH="$root/tools/?.lua;$root/src/?.lua;;"
tmp=$(mktemp -d)
trap 'rm -f "$tmp/native.so" "$tmp/profile" "$tmp/samples"; rmdir "$tmp"' EXIT
"${CC:-cc}" -O2 -fPIC -shared -fasynchronous-unwind-tables \
  "$root/test/sysprof/native.c" -o "$tmp/native.so"

for mode in D L C; do
  count=$("$vm" "$root/test/sysprof/native.lua" "$mode" "$tmp/native.so" "$tmp/profile")
  if [ "$mode" = D ]; then continue; fi
  "$vm" -ts --format=samples "$tmp/profile" > "$tmp/samples"
  python3 - "$mode" "$count" "$tmp/samples" <<'PY'
import json, sys
mode, count, path = sys.argv[1:]
with open(path) as stream:
    records = [json.loads(line) for line in stream]
assert len(records) == int(count), (mode, len(records), count)
# The signal can also land in the driver. Require a real mixed sample.
for record in records:
    frames = record["frames"]
    if not any(f["kind"] == "trace" and f["traceno"] == 1 for f in frames):
        continue
    pcs = {f["addr"] for f in frames if f["kind"] == "host" and int(f["addr"], 16)}
    if len(pcs) >= (2 if mode == "C" else 1):
        break
else:
    raise AssertionError("missing native frames above Trace 1 in mode " + mode)
PY
done
echo "sysprof native: ok"
