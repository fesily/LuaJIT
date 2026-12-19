#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
export SJ_IR_VERIFY=1 SJ_IR_VERIFY_LOG=1
src/luajit features/ir-verifier/test.lua
echo "PASS ir-verifier"
