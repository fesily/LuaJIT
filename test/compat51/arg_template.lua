-- The template is shared by a trace. Every materialized argument table
-- still needs its own hash, array and identity, including on side exits.
local function read(...) return arg.n + arg[1] end
local function run(n)
  local s = 0
  for i=1,n do s = s + read(i, nil, 3, nil) end
  return s
end
local function escape(...) return arg end
local function exit(i, ...)
  local sum = arg.n + arg[1]
  if i == 1001 then return sum, arg end
  return sum
end
local function mutate(...)
  local old = arg.n + arg[1]
  arg.n = 9
  arg[1] = 100
  return old + arg.n + arg[1]
end
local function stress()
  local last
  for i=1,4000 do
    local s,t = exit(i, i, nil, "x", nil)
    assert(s == i+4)
    if i == 1001 then
      assert(t.n == 4 and t[1] == i and t[3] == "x" and t[4] == nil)
    end
    local u = escape(i,nil,{},nil)
    assert(u ~= last and u.n == 4 and u[1] == i and type(u[3]) == "table")
    u.n, u[1], u.key = nil, 0, i
    assert(mutate(i,nil) == i+111)
    last = u
    if i%127 == 0 then collectgarbage() end
  end
end
if jit then jit.off(true) end
stress()
local n = 20000
if jit and jit.status() then
  local util = require("jit.util")
  local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
  jit.flush()
  jit.opt.start("hotloop=5")
  assert(run(n) == n*(n+9)/2)
  local info = assert(util.traceinfo(1))
  assert(info.linktype == "loop")
  local dup = false
  for i=1,info.nins do
    local _, ot = util.traceir(1,i)
    local k = bit.rshift(ot,8)*6
    local op = vm.irnames:sub(k+1,k+6)
    assert(op ~= "NEWREF" and op ~= "HSTORE", "unexpected "..op)
    if op == "TDUP  " then dup = true end
  end
  assert(dup, "expected a preinitialized arg template")
  collectgarbage()
  collectgarbage("stop")
  local kb = collectgarbage("count")
  local sum = run(n)
  local delta = collectgarbage("count") - kb
  collectgarbage("restart")
  assert(sum == n*(n+9)/2 and delta < 1, "hot loop grew by "..delta.." KiB")
else
  assert(run(n) == n*(n+9)/2)
end
