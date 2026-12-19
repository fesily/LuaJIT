#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
src/luajit features/msvcr90/test.lua
echo "PASS msvcr90"
