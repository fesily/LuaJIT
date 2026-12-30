-- Run with -jon and -joff. Pass "stock" when LJ_DS_BIG_UPVAL_PATCH=0.
local limit = arg and arg[1] == "stock" and 60 or 160
local tracing = jit and jit.status()
if tracing then jit.opt.start("hotloop=3") end

local function make(n, body)
  local names = {}
  for i = 1, n do names[i] = "v"..i end
  local list = table.concat(names, ",")
  -- The cold path fixes the capture order. Only the last slot is hot.
  return loadstring("local "..list.."; v"..n.."=7; return function(count) "..
    "if count < 0 then return {"..list.."} end; "..
    body:gsub("VALUE", "v"..n).." end")
end

local function check(n, body, expected, last)
  local fn = assert(make(n, body))()
  assert(debug.getinfo(fn, "u").nups == n)
  assert(debug.getupvalue(fn, n) == "v"..n)
  if tracing then jit.flush() end
  assert(fn(2000) == expected)
  assert(fn(-1)[n] == last)
  if tracing then
    -- Index 127 fits the literal. Index 128 and above must fall back.
    assert((require("jit.util").traceinfo(1) ~= nil) == (n <= 128), n)
  end
end

local function run()
  for _, n in ipairs({60, 61, 127, 128, 129, 159, 160}) do
    if n <= limit then
      check(n, "local s=0; for i=1,count do s=s+VALUE end; return s", 14000, 7)
      check(n, "for i=1,count do VALUE=i end; return count", 2000, 2000)
    end
  end
  local too_many, err = make(limit+1, "return 0")
  assert(not too_many and err:find("upvalues"))
  -- Original all-slots workload, including the highest supported index.
  local f = assert(make(limit, "return 0"))()
  for i = 1, 200 do assert(f(-1)[limit] == 7) end
end
if tracing then jit.off(run); jit.off(check); jit.off(make) end
run()
print("upvalue recorder boundaries passed", limit)
