-- Lua 5.1 replaces the running result only on a strict improvement.
local min, max, inf = math.min, math.max, math.huge
local nan, pos, neg = 0/0, 1/inf, -1/inf
local function isnan(x) return x ~= x end

-- Exercise constant operands on a hot trace.
-- Compute negative zero since PUC 5.1 can intern both zero literals together.
for i = 1, 200 do
  assert(1/min(-1/(1/0), 0) == -inf)
  assert(1/max(0, -1/(1/0)) == inf)
  assert(min(1.5, 0/0) == 1.5 and max(1.5, 0/0) == 1.5)
end

-- Load both operands at runtime, including both orders of signed zero.
local zeros = {pos, neg}
local args = {nan, 1.5, -3.5, inf, -inf, pos, neg}
for i = 1, 500 do
  local x, y = zeros[1+i%2], zeros[2-i%2]
  assert(1/min(x, y) == 1/x and 1/max(x, y) == 1/x)
  local a = args[1+i%#args]
  local b = i + 0.5
  assert(min(b, nan) == b and max(b, nan) == b)
  assert(isnan(min(nan, b)) and isnan(max(nan, b)))
  assert(min(b, a, -1) == (a < -1 and a or -1))
  assert(max(-b, a, 1) == (a > 1 and a or 1))
end
assert(min("3.5", nan, 2) == 2 and max(-2, nan, "3.5") == 3.5)
print("minmax: ok")
