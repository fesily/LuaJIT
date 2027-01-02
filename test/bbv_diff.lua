-- Compare generated kernels against interpreter-only copies. A failing
-- case can be reproduced with the seed and case count on the command line.
local bbv = require("jit.bbv")
local cases, seed = tonumber(arg[1]) or 120, tonumber(arg[2]) or 937
local initial = seed
assert(select(2, bbv.status()), "this build has no BBV backend")
jit.off(true, true)

local function random(n)
  seed = (seed * 16807) % 2147483647
  return 1 + seed % n
end

local function pick(t)
  return t[random(#t)]
end

local function same(a, b)
  if a == b then return a ~= 0 or 1/a == 1/b end
  return a ~= a and b ~= b
end

local values = {
  0, -0.0, 1, -1, 2.5, -3.5, 7, 2^-600, 2^600, -2^31, 2^31-1, 2^32,
  0/0, 1/0, -1/0, 9007199254740991,
}
local op = {"+", "-", "*", "/", "%", "+", "*", "-", "/", "%"}
local cmp = {"<", "<=", ">", ">=", "==", "~="}
local literal = {"0", "2", "3.125", "100000", "(-4)", "(-2.5)"}

-- Vary the frame width, source/destination aliases, block length, and
-- placement of joins. Operands can be live-ins, constants or recent writes.
local function generate(n, length)
  local names = {}
  for i = 1, n do names[i] = "x" .. i end
  local function operand()
    if random(5) == 1 then return pick(literal) end
    if random(7) == 1 then return "t[" .. random(3) .. "]" end
    return pick(names)
  end
  local function expr()
    if random(7) == 1 then return "-" .. operand() end
    return operand() .. " " .. pick(op) .. " " .. operand()
  end
  local vars = table.concat(names, ",")
  local code = {"return function(t,flag,"..vars..")", "for i = 1, 4 do"}
  for i = 1, length do
    local dst = pick(names)
    local r = random(10)
    if r <= 2 then
      local cond = r == 1 and operand().." "..pick(cmp).." "..operand() or "flag"
      code[#code+1] = "if "..cond.." then "..dst.." = "..expr()..
                      " else "..dst.." = "..operand().." end"
    elseif r == 3 then
      code[#code+1] = "t["..random(3).."] = "..expr()
    else
      code[#code+1] = dst.." = "..expr()
    end
  end
  code[#code+1] = "end"
  code[#code+1] = "return t[1],t[2],t[3],"..vars.." end"
  return table.concat(code, "\n")
end

local checks, count, blocks = 0, 0, 0
for case = 1, cases do
  local n = pick({2, 3, 5, 8, 11, 13, 17, 30})
  local code = generate(n, 2 + random(50))
  local ref = assert(loadstring(code))()
  local fn = assert(loadstring(code))()
  jit.off(ref)
  local cap = pick({1, 2, 3, 4, 8})
  bbv.on(1, cap)
  bbv.flush()
  for j = 1, 12 do
    local args = {}
    for i = 1, n do
      args[i] = j <= 3 and random(20)-10 or pick(values)
    end
    local a, b, c = pick(values), pick(values), pick(values)
    local flag = ({false, 1, true, "", {}, nil})[1 + j % 6]
    local expected = {ref({a,b,c}, flag, unpack(args))}
    local actual = {fn({a,b,c}, flag, unpack(args))}
    for i = 1, n+3 do
      if not same(expected[i], actual[i]) then
        error(("case %d seed %d input %d result %d, expected %s, got %s\n%s")
              :format(case, initial, j, i, tostring(expected[i]),
                      tostring(actual[i]), code))
      end
      checks = checks + 1
    end
    count = count + 1
  end
  for _, v in ipairs(bbv.versions(fn)) do
    assert(v.id <= cap and (not v.generic or v.id == cap))
  end
  local s = bbv.stats()
  assert(s.compiled > 0 and s.executed > 0 and s.failures == 0)
  blocks = blocks + s.executed
end
print(("ok - %d kernels, %d calls, %d results, %d native blocks, seed %d")
      :format(cases, count, checks, blocks, initial))
