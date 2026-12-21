-- Requires LuaJIT FFI and external unwinding. Exercise root and side exits.
local ffi = require("ffi")
local ptr = ffi.new("char[8]", "abcdef")
local a, size = {}, {}
for i = 1, 128 do a[i], size[i] = i, 2 end
local util = require("jit.util")
jit.on()
jit.off(true, true)
local total = 0
local function exercise(opt, expr, side)
  jit.flush()
  jit.opt.start("3", opt, "hotloop=3", "hotexit=2")
  local src = [[return function(a, size, ptr, ffi)
    local s = 0
    for i = 1, 128 do
      if ]]..expr..[[ then s = s+1 end
      ]]..(side and "if i%4==0 then " or "")..[[
      s = s+#ffi.string(ptr, size[i])
      ]]..(side and "end" or "")..[[
    end
    return s
  end]]
  local run = assert(loadstring(src, "@snapshot_range_body.lua"))()
  jit.off(run, true)
  local expected = run(a, size, ptr, ffi)
  jit.on(run, true)
  local function call() return run(a, size, ptr, ffi) end
  local function nest(n)
    if n == 0 then return call() end
    return nest(n-1)+1
  end
  for _ = 1, 12 do assert(call() == expected) end
  assert(util.traceinfo(1))
  for _, idx in ipairs{32, 64, 96, 128} do
    -- LuaJIT rejects this length before reading the buffer. Warm up with
    -- valid lengths so the error comes from the compiled string helper.
    size[idx] = -1
    local ok, msg = pcall(nest, 8)
    assert(not ok and msg:find("string length overflow", 1, true), tostring(msg))
    local traceback
    ok, msg = xpcall(call, function(e)
      traceback = debug.traceback(e)
      return "handled"
    end)
    assert(not ok and msg == "handled")
    assert(traceback:find("snapshot_range_body.lua", 1, true), traceback)
    local co = coroutine.create(call)
    ok, msg = coroutine.resume(co)
    assert(not ok and msg:find("string length overflow", 1, true))
    assert(coroutine.status(co) == "dead")
    size[idx] = 2
    collectgarbage()
    assert(nest(8) == expected+8)
    total = total+3
  end
end
for _, opt in ipairs{"3","-fuse","-loop"} do
  for _, expr in ipairs{
    "bit.tobit(a[i]+0x7fffffff)<0", "bit.tobit(a[i]-0x7fffffff)<=0",
    "bit.band(a[i],255)~=0", "bit.bxor(a[i],0xffff) > 0",
    "bit.bor(a[i],0x100)~=0", "a[i]*3+4>0"
  } do
    exercise(opt, expr, false)
    exercise(opt, expr, true)
  end
end
assert(total == 432)

-- Calls on either side of a fused guard must restore distinct PCs. The
-- snapshot PC can precede the call, so compare their order, not exact lines.
local function two_calls(a, first, second, ptr, ffi)
  local s = 0
  for i = 1, 128 do
    s = s+#ffi.string(ptr, first[i])
    if bit.tobit(a[i]+0x7fffffff) < 0 then s = s+1 end
    s = s+#ffi.string(ptr, second[i])
  end
  return s
end
local function error_line(msg)
  assert(msg:find("string length overflow", 1, true))
  for level = 2, 10 do
    local info = debug.getinfo(level, "fl")
    if not info then break end
    if info.func == two_calls then return info.currentline end
  end
end
local second = {}
for i = 1, 128 do second[i] = 3 end
local function call_both() return two_calls(a, size, second, ptr, ffi) end
jit.on(two_calls, true)
for _, opt in ipairs{"3", "-fuse", "-loop"} do
  jit.flush()
  jit.opt.start("3", opt, "hotloop=3", "hotexit=2")
  for _ = 1, 12 do assert(call_both() == 768) end
  assert(util.traceinfo(1))
  for _, idx in ipairs{32, 64, 96, 128} do
    local prev = 0
    for _, lengths in ipairs{size, second} do
      local saved = lengths[idx]
      lengths[idx] = -1
      local ok, line = xpcall(call_both, error_line)
      lengths[idx] = saved
      assert(not ok and type(line) == "number" and line > prev, tostring(line))
      prev = line
      assert(call_both() == 768)
    end
  end
end
print("snapshot range unwind OK")
