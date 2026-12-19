#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
export SJ_GC_VERIFY=1 SJ_GC_VERIFY_LOG=1
src/luajit features/gc-verifier/test.lua
echo "PASS gc-verifier"
