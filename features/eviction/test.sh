#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/eviction/test.lua
echo "PASS eviction"
