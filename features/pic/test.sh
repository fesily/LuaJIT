#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
for file in test dispatch; do
  src/luajit -joff features/pic/$file.lua
  src/luajit -jon features/pic/$file.lua
done
if [ "${1:-}" = stats ]; then
  src/luajit -jon features/pic/dispatch.lua stats
fi
