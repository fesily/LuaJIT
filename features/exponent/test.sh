#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/exponent/test.lua
echo "PASS exponent"
