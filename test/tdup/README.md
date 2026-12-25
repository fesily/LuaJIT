# TDUP key logging and replay

Both options default off and apply inside LJ_DS_PARSER_TABLE_PATCH.
Build the base and candidate in separate clean trees with the same GC.
Run from the candidate root, setting BASE to the base executable.

    make -C src -j4 BUILDMODE=static XCFLAGS="-DLJ_OPT_TDUP_LAZY=1 -DLJ_OPT_TDUP_SMALL=1"
    "$BASE" -joff test/tdup/order.lua > base.order
    for mode in off on; do
      src/luajit -j$mode test/tdup/spill.lua || exit 1
      src/luajit -j$mode test/tdup/order.lua > candidate.order || exit 1
      cmp base.order candidate.order || exit 1
    done

LJ_OPT_TDUP_LAZY keeps at most two parser-rooted string keys inline.
A non-string or third key spills the log to a stack-rooted table.
LJ_OPT_TDUP_SMALL skips replay for one or two distinct recorded string
keys with no array and the final two-node hash. Other templates still
use the original insertion order. The order test compares 22528
snapshots, including mutations after construction. The spill test
covers GC pressure, syntax errors, nested constructors and log growth.
