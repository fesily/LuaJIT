#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
export LUA_PATH="src/?.lua;;"
src/luajit -joff features/hetero-href/test.lua
src/luajit features/hetero-href/test.lua
echo "PASS hetero-href"
