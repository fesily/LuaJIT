-- Initial arg can be skipped only when the original value is never read.
local function replace(...) arg = 17; return arg end
local function after(...)
  arg = 17
  return function() return arg end
end
local function before(...)
  local f = function() return arg end
  local initial = f()
  arg = 17
  return initial, f
end
local function rhs(...) arg = arg[1] + arg.n; return arg end
local function captured_rhs(...)
  arg = (function() return arg[1] + arg.n end)()
  return arg
end
local function write_field(...) arg[1] = 17; return arg end
local function swap(...) local v=17; arg,v = v,arg; return v,arg end
local function conditional(flag, ...)
  if flag then arg = 17 end
  return arg
end
local function loop(n, ...)
  for i=1,n do arg = i end
  return arg
end
local function jump(flag, ...)
  if flag then goto done end
  arg = 17
  ::done::
  return arg
end
local function shadow(...) local arg = arg; return arg end
local function mixed(...) arg = 17; return arg, ... end

local function check(reload)
  assert(reload(replace)(4,nil) == 17)
  assert(reload(after)(4,nil)() == 17)
  local t, f = reload(before)(4,nil)
  assert(t[1] == 4 and t.n == 2 and f() == 17)
  assert(reload(rhs)(4,nil) == 6 and reload(captured_rhs)(4,nil) == 6)
  t = reload(write_field)(4,nil)
  assert(t[1] == 17 and t.n == 2)
  local old, value = reload(swap)(4,nil)
  assert(old.n == 2 and old[1] == 4 and value == 17)
  assert(reload(conditional)(false,4,nil).n == 2)
  assert(reload(conditional)(true,4,nil) == 17)
  assert(reload(loop)(0,4,nil).n == 2 and reload(loop)(2,4,nil) == 2)
  assert(reload(jump)(true,4,nil).n == 2 and reload(jump)(false,4,nil) == 17)
  assert(reload(shadow)(4,nil).n == 2)
  local a, b = reload(mixed)(4,nil)
  assert(a == 17 and b == 4)
end
check(function(f) return f end)
check(function(f) return assert(loadstring(string.dump(f, true))) end)

-- Only the marked implicit prologue can become ARG, including after reload.
if jit and jit.status() then
  local util = require("jit.util")
  local names = (arg[1] and dofile(arg[1]) or require("jit.vmdef")).bcnames
  local function check_op(fn, expected)
    for _, f in ipairs{fn, assert(loadstring(string.dump(fn, true)))} do
      for pc=1,util.funcinfo(f).bytecodes-1 do
        local k = bit.band(util.funcbc(f, pc), 255)*6
        assert((names:sub(k+1,k+6) == "ARG   ") == (expected and pc == 1))
      end
    end
  end
  for _, f in ipairs{before, rhs, captured_rhs, write_field, swap, conditional,
                     loop, jump, shadow} do
    check_op(f, true)
  end
  for _, f in ipairs{replace, after, mixed, function(...) return {...} end,
                     function(arg) return arg end} do
    check_op(f, false)
  end
end

-- The store-only case must skip the allocation even without JIT sinking.
if jit then jit.off() end
collectgarbage()
collectgarbage("stop")
local kb = collectgarbage("count")
for i=1,20000 do assert(replace(i,nil) == 17) end
local delta = collectgarbage("count") - kb
collectgarbage("restart")
assert(delta < 8, "overwrite allocated "..delta.." KiB")
