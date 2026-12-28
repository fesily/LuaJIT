-- From the source tree, run src/luajit test/sysprof/symbols.lua.
package.path = "tools/?.lua;src/?.lua;" .. package.path
local sym = require "utils.symtab"
local sysprof = require "sysprof.parse"

-- Present decoded fields to the same parsers used for real profile streams.
local function reader(...)
  local fields, i = {...}, 0
  local function read()
    i = i + 1
    assert(fields[i] ~= nil, "missing field")
    return fields[i]
  end
  return {read_octets = read, read_octet = read, read_uleb128 = read,
          read_string = read, eof = function() return i == #fields end}
end

-- LJS v3/v4 have no mcode ranges. Version 5 has ranges but no intervals.
for v = 3, 5 do
  local s = sym.parse(reader("ljs", string.char(v), "", 0x80))
  sym.parse_sym_trace(reader(1, 11, 3, 100, 10), s, v)
  assert(s.trace[1].start.line == 3)
  if v == 5 then
    assert(sym.trace_at(s, 100) == 1 and sym.trace_at(s, 110) == nil)
  else
    assert(sym.trace_at(s, 100) == nil)
  end
  sym.parse_sym_trace(reader(1, 12, 4, 120, 10), s, v)
  assert(s.trace[1].start.line == 4 and sym.trace_at(s, 100) == nil)
end

for v = 6, 7 do
  local s = sym.parse(reader("ljs", string.char(v), "",
    0, 11, "a.lua", 1, 0, 12, "b.lua", 1,
    2, 1, 11, 3, 100, 20, 1, 0, 11, 3, 0x80))
  -- Host samples before and after reusing ID 1 and then its new address.
  local _, samples = sysprof.parse(reader("ljp", string.char(4), "",
    0, 101, 0, 0,
    12, 1, 12, 5, 200, 40, 1, 0, 12, 5,
    0, 101, 0, 0,
    0, 205, 0, 0,
    12, 2, 11, 7, 200, 16, 2, 0, 11, 7, 8, 11, 9,
    0, 209, 0, 0,
    0, 220, 0, 0, 0x80), s)
  local function frame(i) return samples[i].frames[1] end
  assert(frame(1).chunk == "a.lua" and frame(1).line == 3)
  assert(frame(2).kind == "host")
  assert(frame(3).chunk == "b.lua" and frame(3).line == 5)
  assert(frame(4).chunk == "a.lua" and frame(4).line == 9)
  assert(frame(5).kind == "host")

  -- Overlap retires the entire old trace, including both unused tails.
  -- Adjacent live traces must not be removed.
  local function add(id, addr, size)
    sym.parse_sym_trace(reader(id, 11, 3, addr, size, 0), s, v)
  end
  add(3, 216, 16)
  add(4, 232, 16)
  add(5, 248, 16)
  add(6, 220, 24)
  assert(sym.trace_at(s, 215) == 2 and sym.trace_at(s, 216) == nil)
  assert(sym.trace_at(s, 220) == 6 and sym.trace_at(s, 243) == 6)
  assert(sym.trace_at(s, 244) == nil and sym.trace_at(s, 248) == 5)
  -- Reassign an already retired ID. Its former address now belongs to 6.
  add(4, 300, 8)
  assert(sym.trace_at(s, 232) == 6 and sym.trace_at(s, 300) == 4)
end
print("sysprof symbols: ok")
