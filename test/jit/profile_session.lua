-- Switching sampling sessions must only discard incompatible machine code.
local profile = require("jit.profile")
local util = require("jit.util")
local irnames = (arg[1] and dofile(arg[1]) or require("jit.vmdef")).irnames
jit.off(true, true)  -- Compile only the two loops loaded below.
jit.opt.start("hotloop=10", "hotexit=250")
local calls, lines = assert(loadstring([[
  local function add(x) return x + 1 end
  return function()
    local x = 0
    for i = 1, 1000 do x = add(x) end
    return x
  end, function()
    local x = 0
    for i = 1, 1000 do
      x = x + 1
      x = x + 2
    end
    return x
  end
]]))()

local function hasprof(id)
  local t = assert(util.traceinfo(id), "missing loop trace")
  for i = 1, t.nins do
    local _, ot = util.traceir(id, i)
    local k = bit.rshift(ot, 8) * 6
    if irnames:sub(k+1, k+6) == "PROF  " then return true end
  end
  return false
end

local function noop() end
local flushes = 0
local function ontrace(what)
  if what == "flush" then flushes = flushes + 1 end
end
jit.flush()
local events = pcall(jit.attach, ontrace, "trace")  -- May be compiled out.
local mode = ""
local function check(request, expected)
  local before = flushes
  local code, addr = util.tracemc(1)
  if request then profile.start(request, noop) else profile.stop() end
  local changed = mode ~= expected
  if events then assert(flushes - before == (changed and 1 or 0)) end
  local after, ptr = util.tracemc(1)
  if changed then
    assert(not after, "incompatible trace survived")
  else
    assert(after == code and ptr == addr, "compatible trace was lost")
  end
  assert(lines() == 3000 and calls() == 1000)
  -- Function sampling instruments the inlined call, line sampling both loops.
  assert(hasprof(2) == (expected ~= ""), "wrong call instrumentation")
  assert(hasprof(1) == (expected == "l"), "wrong line instrumentation")
  mode = expected
end

assert(lines() == 3000 and calls() == 1000)
check("i10", "")
check("i5", "")
check(nil, "")
check(nil, "")
check("i5", "")
check("fi5", "f")
check("fi10", "f")
check("li5", "l")
check("li10", "l")
check("fi5", "f")
check(nil, "")
check("i5", "")
check("li5", "l")
check("i5", "")
check("li5", "l")
check(nil, "")

-- The profiler is shared. A second VM cannot take it over or alter its
-- own instrumentation by trying to start an unavailable session.
local ok, ffi = pcall(require, "ffi")
if ok then
  ffi.cdef[[
    typedef struct lua_State lua_State;
    lua_State *luaL_newstate(void);
    void luaL_openlibs(lua_State *L);
    int luaL_loadstring(lua_State *L, const char *s);
    int lua_pcall(lua_State *L, int nargs, int nresults, int errfunc);
    void lua_close(lua_State *L);
  ]]
  local C = ffi.C
  local other = C.luaL_newstate()
  assert(other ~= nil)
  C.luaL_openlibs(other)
  local function run(src)
    assert(C.luaL_loadstring(other, src) == 0)
    assert(C.lua_pcall(other, 0, 0, 0) == 0, "second VM check failed")
  end
  check("fi10", "f")
  run[[
    p, u = require("jit.profile"), require("jit.util")
    local n = 0
    for i = 1, 1000 do n = n + i end
    assert(n == 500500 and u.traceinfo(1))
    p.start("li10", function() end)
    p.stop()
    assert(u.traceinfo(1))
  ]]
  check(nil, "")
  run[[
    p.start("li10", function() end)
    assert(not u.traceinfo(1))
    p.stop()
  ]]
  C.lua_close(other)
end
if events then jit.attach(ontrace) end
print("profile sessions: ok")
