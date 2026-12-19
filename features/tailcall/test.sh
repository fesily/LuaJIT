#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/tailcall/test.lua
src/luajit features/tailcall/debug-hooks.lua
echo "PASS tailcall"
