#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/wide-jumps/test.lua
echo "PASS wide-jumps"
