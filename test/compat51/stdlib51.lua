-- Lua 5.1 defaults after opening all libraries.
assert(type(math.mod) == "function" and math.mod == math.fmod)
assert(math.mod(-5, 3) == -2)
assert(math.mod(5, -3) == 2)
assert(math.mod(5.5, 2) == 1.5)

local function check_error(message, ...)
  local ok, err = pcall(table.setn, ...)
  assert(not ok and err:find(message, 1, true), tostring(err))
end

assert(type(table.setn) == "function")
local t = {1, 2}
check_error("'setn' is obsolete", t, 1)
check_error("'setn' is obsolete", t)
assert(#t == 2 and t[1] == 1 and t[2] == 2 and t.n == nil)
check_error("table expected, got boolean", false, 1)
check_error("table expected, got no value")
print("stdlib51: ok")
