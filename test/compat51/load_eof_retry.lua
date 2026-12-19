-- PUC 5.1 f_parser chooses the parser from the first luaZ_lookahead. When that
-- first read is EOF it selects luaY_parser; the second luaZ_fill (inside
-- luaX_setinput) belongs to that text parser. A bytecode signature delivered by
-- the retry must therefore not reclassify the chunk as binary.
--
-- Pins LJ_DS_PUC51_LOAD_EOF_RETRY together with the first-lookahead rule.

local calls = 0
local function retry(first, source)
  calls = 0
  return load(function()
    calls = calls + 1
    if calls == 1 then return first end
    if calls == 2 then return source end
    return nil
  end, "=eof_retry")
end

local function check(name, cond, detail)
  if not cond then
    io.write("FAIL: "..name.." -- "..tostring(detail).."\n")
    os.exit(1)
  end
end

local f, err = retry(nil, "\27LJ\2")
check("reader called twice", calls == 2, calls)
check("retried chunk is parsed as text", f == nil, "accepted")
check("not a binary policy error",
      not tostring(err):find("Disallowed functionality", 1, true), err)

-- The retry supplies source bytes, not a new chance to skip a file header.
for _, header in ipairs({"#!/bin/lua\n", "\239\187\191"}) do
  f, err = retry(nil, header.."return 42")
  check("retried header rejected", f == nil and err ~= nil, err)
  check("no read past retried header", calls == 2, calls)
end
f, err = retry("", "return 42")
check("empty string then source", f and f() == 42, err)
f, err = retry(nil, nil)
check("two EOFs give an empty chunk", f and f() == nil and calls == 2, calls)

print("load_eof_retry: ok")
