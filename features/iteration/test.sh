#!/bin/sh
set -eu
cd "$(dirname "$0")/../../src"
export STARVEJIT_REPORTS=0
d=../features/iteration
for mode in -joff -jon; do
  ./luajit "$mode" "$d/test.lua"
  ./luajit "$mode" "$d/regression.lua"
  ./luajit "$mode" "$d/deadkey.lua"
done
if [ -n "${PUC51:-}" ]; then
  tmp=$(mktemp -d)
  trap 'rm -f "$tmp/reference" "$tmp/current"; rmdir "$tmp"' EXIT
  "$PUC51" "$d/deadkey.lua"
  for interval in 0 30 60 90 120 150 210; do
    if [ "$interval" = 0 ]; then set -- stop; else set -- collect "$interval"; fi
    "$PUC51" "$d/churn.lua" "$@" >"$tmp/reference"
    for mode in -joff -jon; do
      ./luajit "$mode" "$d/churn.lua" "$@" >"$tmp/current"
      cmp "$tmp/reference" "$tmp/current"
    done
  done
fi
echo "PASS iteration"
