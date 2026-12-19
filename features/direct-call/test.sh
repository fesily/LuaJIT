#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export STARVEJIT_REPORTS=0
cc -Isrc features/direct-call/test.c src/libluajit.a -lm -ldl -o src/check-direct
src/check-direct
echo "PASS direct-call"
