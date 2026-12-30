-- Run with no arguments for Lua 5.1, or "graph" for LUA_COMPAT_PATTERN_G=0.
local graph = arg and arg[1] == "graph"
local s = "Ag G!"
local function check(p, first, matches, replaced)
  local i, j = s:find(p)
  assert(i == first and j == first)
  assert(s:match(p) == matches:sub(1, 1))
  local seen = {}
  for c in s:gmatch(p) do seen[#seen+1] = c end
  assert(table.concat(seen) == matches)
  local result, count = s:gsub(p, "_")
  assert(result == replaced and count == #matches)
end

if graph then
  check("%g", 1, "AgG!", "__ __")
  check("%G", 3, " ", "Ag_G!")
  assert(("\0!"):match("[%G]") == "\0")
  assert(("A!"):match("[^%g]") == nil)
else
  check("%g", 2, "g", "A_ G!")
  check("%G", 4, "G", "Ag _!")
  assert(("\0Gg"):match("[%G]") == "G")
  assert(("gA"):match("[^%g]") == "A")
  assert(("Gg"):match("%g%G") == nil)
  assert(("gG"):match("%g%G") == "gG")
end

-- Adjacent character classes and numeric formatting are independent.
assert(("1a"):match("%d%a") == "1a")
assert(string.format("%g %G", 1.5, 1.5) == "1.5 1.5")
print("pattern_g: ok")
