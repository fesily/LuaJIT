#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
export STARVEJIT_MJIT=1 STARVEJIT_MJIT_HOTFUNC=4
src/luajit features/mjit-late/test.lua
echo "PASS mjit-late"
