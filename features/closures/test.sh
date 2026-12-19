#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/closures/test.lua
src/luajit features/closures/upvalues.lua
echo "PASS closures"
