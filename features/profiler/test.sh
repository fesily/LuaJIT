#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/profiler/test.lua
echo "PASS profiler"
