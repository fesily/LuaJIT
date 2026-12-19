#!/bin/sh
set -eu
cd "$(dirname "$0")/../../src"
export STARVEJIT_REPORTS=0
for mode in -joff -jon; do
  ./luajit "$mode" ../features/iteration/test.lua
  ./luajit "$mode" ../features/iteration/regression.lua
done
echo "PASS iteration"
