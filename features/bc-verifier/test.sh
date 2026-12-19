#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
export SJ_BC_VERIFY=1 SJ_BC_VERIFY_LOG=1
src/luajit features/bc-verifier/test.lua
echo "PASS bc-verifier"
