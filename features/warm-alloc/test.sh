#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/warm-alloc/test.lua
echo "PASS warm-alloc"
