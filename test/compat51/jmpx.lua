-- CMake passes vmdef.lua, jit/bc.lua and the expected JMPX setting.
local mode = arg[3] or "off"
assert(mode == "on" or mode == "off", "expected JMPX on or off")
local enabled = mode == "on"

-- One addition per bytecode, with no line breaks for the parser to rely on.
local util = require("jit.util")
local function pad(n) return string.rep("x=x+1 ", n) end
local function chunk(body)
  return loadstring("return function(c,...) local x=0 " .. body ..
                    " end", "@jmpx.lua")
end
local function compile(body) return assert(chunk(body))() end
local function check(f, test)
  test(f)
  test(assert(loadstring(string.dump(f))))
  test(assert(loadstring(string.dump(f, true))))
end
local function length(f) return util.funcinfo(f).bytecodes end
-- CMake supplies the generated vmdef for the tested VM variant.
if arg[1] then package.loaded["jit.vmdef"] = dofile(arg[1]) end
local listing = arg[2] and dofile(arg[2]) or require("jit.bc")
local function opcode(f, pc)
  return listing.line(f, pc):match("^%d+%s+(%w+)")
end

local function tail(f) return opcode(f, length(f)-2) end

-- The largest positive J must stay a direct branch in both builds.
local function branch(n)
  return "if c then " .. pad(n) .. "end return x"
end
local short = compile(branch(32767))
local pc = length(short)-2-32767
assert(opcode(short, pc) == "JMP" and select("#", util.funcbc(short, pc)) == 2)
assert(listing.targets(short)[length(short)-1])
check(short, function(f) assert(f(false) == 0 and f(true) == 32767) end)

-- Even short functions use the dump layout of the selected build.
local version = string.dump(short):byte(4)
if enabled then
  assert(version == 0x86 or version == 0x87)
else
  assert(version == 2 or version == 0x81)
end
local has_jmpx = require("jit.vmdef").bcnames:find("JMPX  ", 1, true) ~= nil
assert(has_jmpx == enabled)

local ordinary = compile("for i=1,c do x=x+1 end return x")
assert(ordinary(4000) == 4000)
assert(tail(ordinary) == (jit.status() and "JFORL" or "FORL"))

if not enabled then
  local function reject(body, reason)
    local f, err = chunk(body)
    assert(f == nil and err:find(reason, 1, true), err or "unexpected long jump")
  end
  reject(branch(32768), "control structure too long")
  reject("for i=1,c do " .. pad(32767) .. "end return x", "control structure too long")
  reject("if c then return 42,... end " .. pad(32768) ..
         "local function get() return x end return get()", "function too long for return fixup")
  print("JMPX off tests passed")
  return
end

local wide = compile(branch(32768))
assert(opcode(wide, pc) == "JMPX" and select(3, util.funcbc(wide, pc)) == 32768)
assert(listing.targets(wide)[length(wide)-1])
assert(length(wide) == length(short) + 1)
check(wide, function(f) assert(f(false) == 0 and f(true) == 32768) end)

-- At 32767 additions FORI overflows first. FORL still fits.
for _, n in ipairs({32767, 50000, 131072}) do
  local f = compile("for i=1,c do " .. pad(n) .. "end return x")
  local fori = length(f) - n - 3
  assert(opcode(f, fori) == "FORIX")
  assert(opcode(f, length(f)-2) == (n == 32767 and "FORL" or "FORLX"))
  local targets = listing.targets(f)
  assert(targets[fori+1] and targets[length(f)-1])
  if n == 50000 then
    local small = compile("for i=1,c do x=x+1 end return x")
    assert(length(f) == length(small) + n - 1)
  end
  check(f, function(g)
    assert(g(0) == 0 and g(1) == n and g(3) == 3*n)
  end)
end

-- With pairs(), ITERL overflows one instruction before ISNEXT does.
-- Keep both halves of the iterator protocol in sync.
for n=32766,32768 do
  local f = compile("for k,v in pairs(c) do " .. pad(n) .. "end return x")
  local last = length(f)-2
  assert(opcode(f, last-n-2) == (n == 32766 and "ISNEXT" or
                                 n == 32767 and "JMP" or "JMPX"))
  assert(opcode(f, last-1) == (n == 32766 and "ITERN" or "ITERC"))
  assert(opcode(f, last) == (n == 32766 and "ITERL" or "ITERLX"))
  check(f, function(g) assert(g({}) == 0 and g({a=1, b=2}) == 2*n) end)
end

-- A comparison resumed after a metamethod call consumes the same paired JMPX.
local large = pad(50000)
local cmp = compile("if c < (...) then " .. large .. "end return x")
local mt = {__lt=function(a,b) return a.v < b.v end}
local a, b = setmetatable({v=1}, mt), setmetatable({v=2}, mt)
check(cmp, function(f)
  assert(f(a,b) == 50000 and f(b,a) == 0)
  assert(f(1,2) == 50000 and f(2,1) == 0)
end)

local factory = compile("return function(b) local x=0 if b then " ..
                        large .. "end return x end")
check(factory, function(f) assert(f()(true) == 50000) end)

for _, loop in ipairs({
  "while x<100000 do " .. large .. "end",
  "repeat " .. large .. "until x>=100000",
  "for i=3,1,-1 do if i==2 then continue end " .. large .. "end",
  "for k,v in ipairs({1,2}) do " .. large .. "end",
  "for k,v in pairs({a=1,b=2}) do " .. large .. "end",
  "local pairs=ipairs for k,v in pairs({1,2}) do " .. large .. "end",
}) do
  check(compile(loop .. " return x"), function(f) assert(f() == 100000) end)
end

-- Closing a captured local on a long goto, then reusing its slot.
check(compile("local get do local v=17 get=function() return v end " ..
              "if c then goto done end " .. large .. "end " ..
              "::done:: local v=42 return get()+x+v"), function(f)
  assert(f(true) == 59 and f(false) == 50059)
end)

-- An early open return gets moved to the end by the first closure. Count
-- hooks must preserve *all* results across UCLOX.
check(compile("if c then return 42,... end " .. pad(110000) ..
              "local function get() return x end return get()"), function(f)
  local function hook() local a,b,c,d,e,f = 1,2,3,4,5,6 end
  debug.sethook(hook, "", 1)
  local t = {f(true, 1,2,3,4,5,6,7,8,9,10,11,12)}
  debug.sethook()
  assert(#t == 13 and t[1] == 42)
  for i=1,12 do assert(t[i+1] == i) end
  assert(f(false) == 110000)
end)

-- Both parent and child use the lexer stack while a wide jump is pending.
local nested = compile("if c then " .. large .. "end " ..
  "local function g(b) local x=0 if b then " .. large ..
  "end return x end return g(not c)+x")
check(nested, function(f) assert(f(false) == 50000 and f(true) == 50000) end)
assert(not loadstring("local x=0 if x then " .. large .. "end x=1 local ="))

if jit.status() then
  jit.flush()
  jit.opt.start("hotloop=5")

  -- Neither the long loop itself nor a short loop in the same prototype
  -- may start a trace, even after jit.on or a bytecode reload.
  local loop = "for i=1,4000 do x=x+1 end "
  local function interpreted(f, expected)
    for i=1,3 do
      if i == 2 then jit.off(f, true); jit.flush(f) end
      if i == 3 then jit.flush() end
      jit.on(f, true)
      assert(f(false) == 4000 and tail(f) == expected)
    end
  end
  check(compile("for i=1,4000 do if c then " .. large ..
                "end x=x+1 end return x"), function(f)
    interpreted(f, "FORLX")
  end)
  check(compile("if c then " .. large .. "end " .. loop .. "return x"),
        function(f) interpreted(f, "IFORL") end)

  -- Total size alone must not disqualify a prototype.
  local straight = compile(large .. loop .. "return x")
  assert(straight() == 54000 and tail(straight) == "JFORL")

  -- Recursive mode changes still reach ordinary children of a wide parent.
  local parent = compile("if c then " .. large ..
    "end return function() local x=0 " .. loop .. "return x end")
  jit.off(parent, true)
  local child = parent(false)
  assert(child() == 4000 and tail(child) == "IFORL")
  jit.on(parent, true)
  assert(child() == 4000 and tail(child) == "JFORL")

  -- Only the loop that calls a wide function reaches the blacklist.
  -- Flush removes compiled loops. Re-enabling resets the blacklisted loop.
  local caller = assert(loadstring("return function(f) local x=0 " .. loop ..
    "for i=1,200000 do x=x+f(false) end " .. loop .. "return x end"))()
  local function loops()
    local states = {}
    for i=1,length(caller)-1 do
      local op = opcode(caller, i)
      if op:find("FORL") then states[#states+1] = op end
    end
    return table.concat(states, "/")
  end
  assert(caller(wide) == 8000 and loops() == "JFORL/IFORL/JFORL")
  jit.flush(caller)
  assert(loops() == "FORL/IFORL/FORL")
  jit.on(caller)
  assert(caller(short) == 8000 and loops() == "JFORL/JFORL/JFORL")
  -- A later guard exit must run the new target and keep the original traces.
  local changed = compile("if c then " .. large .. "end return x+1")
  assert(caller(changed) == 208000 and loops() == "JFORL/JFORL/JFORL")
  assert(caller(short) == 8000 and loops() == "JFORL/JFORL/JFORL")
end

-- A skipped lexical scope must not be visible from the count hook.
local skip = compile("if c then return 42,... end local skipped=7 " ..
  large .. "local function g() return x end return g()+skipped")
local seen = 0
debug.sethook(function()
  if debug.getinfo(2, "f").func == skip then
    for i=1,8 do
      if debug.getlocal(2,i) == "skipped" then seen = seen+1 end
    end
  end
end, "", 1)
local a,b,c,d = skip(true,1,2,3)
debug.sethook()
assert(seen == 0 and a == 42 and b == 1 and c == 2 and d == 3)

-- No synthetic relay lines when breaking over the rest of a block.
local stop = assert(loadstring("return function(c)\n local x=0 repeat\n" ..
  " if c==1 then break end\n x=x+1\n if c==2 then break end\n" ..
  " do local hidden=123\n " .. large .. "\n end\n until true return x\nend"))()
local lines = {}
debug.sethook(function(_, line)
  if debug.getinfo(2, "f").func == stop then lines[#lines+1] = line end
end, "l")
local result = stop(1)
debug.sethook()
assert(result == 0)
if util.funcinfo(stop).linedefined > 0 then
  assert(table.concat(lines, ",") == "2,3,9")
end

-- Long branches must not use up a single user-visible constant slot.
do
  local assignments = {}
  for i=1,65536 do assignments[i] = "x=" .. (100000+i) .. " " end
  local fn = assert(loadstring("return function(b) local x=0 if b then " ..
    table.concat(assignments) .. "end return x end", "@full-knum"))()
  assert(util.funcinfo(fn).nconsts == 65536)
  assert(fn(false) == 0 and fn(true) == 165536)
end

-- Return fixups append one RET per UCLOX in source order. Vary the
-- arity so landing on a neighboring RET changes the result count.
do
  local count = 100000
  local source = {"return function(at) local x=0 "}
  for i=1,count do
    source[#source+1] = "x=x+1 if at==x then return x," .. (i%7) ..
                        string.rep(",x", i%5) .. " end "
  end
  source[#source+1] = "local function read() return x end return read(),-1 end"
  local fn = assert(loadstring(table.concat(source), "@many-returns"))()
  check(fn, function(f)
    local function verify(at, ...)
      local x,tag = ...
      assert(x == at and tag == at%7 and select("#", ...) == 2 + at%5)
    end
    local first = length(f) - count
    local seen, page = 0, -1
    for pc=1,first-1 do
      local _,_,delta = util.funcbc(f, pc)
      if delta then
        if pc+1+delta ~= first+seen then
          error("wrong return target at PC " .. pc)
        end
        seen = seen+1
        -- Execute both sides of each jump-table page boundary.
        local current = math.floor(pc/65536)
        if current ~= page then
          page = current
          if seen > 1 then verify(seen-1, f(seen-1)) end
          verify(seen, f(seen))
        end
      end
    end
    assert(seen == count)
    for _,at in ipairs({1,2,32767,32768,65535,65536,65537,count-1,count}) do
      verify(at, f(at))
    end
    local x,tag = f(count+1)
    assert(x == count and tag == -1)
  end)
end
print("JMPX on tests passed")
