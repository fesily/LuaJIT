-- Run with LJ_OPT_MCODE_REUSE on Linux x64 GC64. For an unmodified VM,
-- pass "stock" to expect a full cache flush instead of in-place reuse.
local util = require("jit.util")
local stock = arg[1] == "stock"
jit.off(true, true)  -- Only the dynamically loaded loops should compile.
local maxtrace = 20000
jit.opt.start("hotloop=16", "hotexit=250", "maxtrace="..maxtrace,
              "sizemcode=64", "maxmcode=128")

local function snapshot()
  local traces = {}
  for id = 1, maxtrace do
    local code, addr = util.tracemc(id)
    if code then
      traces[id] = {code = code, lo = addr, hi = addr + #code}
    end
  end
  return traces
end

-- An uncalled, pinned loop cannot be recompiled after a global flush.
-- Check its patched bytecode before accepting any address overlap. This
-- avoids mistaking a newly mapped area at an old address for reuse.
local function bytecode(f)
  local ins = {}
  for pc = 1, util.funcinfo(f).bytecodes - 1 do
    ins[pc] = util.funcbc(f, pc)
  end
  return table.concat(ins, ",")
end

local function loop(n)
  local src = "local x = ...; for j = 1, 100 do "..
              string.rep("x = x + j ", n).."end return x"
  local f = assert(loadstring(src))
  assert(f(n) == n + 5050*n)
  return f
end

local function round()
  local anchor = assert(loadstring([[
    local x, stop = ...
    for j = 1, 100 do
      if j == stop then return -x end
      x = x + j*1.25
    end
    return x
  ]]))
  local original = bytecode(anchor)
  assert(anchor(0, 0) == 5050*1.25)
  local patched = bytecode(anchor)
  assert(patched ~= original, "anchor loop did not compile")

  -- Leave live traces between runs of differently sized disposable ones.
  local keep, drop = {}, {}
  for i = 1, 100 do
    local n = 60 + i%41
    local f = loop(n)
    if i%9 == 0 then keep[n] = f else drop[#drop+1] = f end
  end
  local before = snapshot()
  for i = 1, #drop, 2 do jit.flush(drop[i]) end
  drop = nil
  collectgarbage()
  collectgarbage()
  local live, holes = snapshot(), {}
  for id, old in pairs(before) do
    if not live[id] then holes[#holes+1] = old end
  end
  assert(#holes > 0 and bytecode(anchor) == patched, "failed to create holes")

  local replacements, reused, flushed = {}, false, false
  for batch = 1, 64 do
    for j = 1, 16 do
      local n = 1 + (batch + j*11)%32
      replacements[#replacements+1] = {f = loop(n), n = n}
    end
    if bytecode(anchor) ~= patched then flushed = true; break end
    local current = snapshot()
    for id, old in pairs(live) do
      local t = current[id]
      assert(t and t.lo == old.lo and t.code == old.code, "live code changed")
    end
    for id, t in pairs(current) do
      if not live[id] then
        for _, old in ipairs(holes) do
          if t.lo < old.hi and old.lo < t.hi then reused = true; break end
        end
      end
    end
    if reused then break end
  end
  if stock then
    assert(flushed and not reused, "expected stock cache exhaustion")
  else
    assert(reused and not flushed, "no dead trace body reused before flush")
  end

  -- Exercise old and new code, including a guard exit from the anchor.
  assert(anchor(5, 0) == 5 + 5050*1.25)
  assert(anchor(5, 81) == -(5 + 3240*1.25))
  for n, f in pairs(keep) do assert(f(-n) == 5049*n) end
  for _, r in ipairs(replacements) do assert(r.f(0) == 5050*r.n) end
  jit.flush()
  assert(bytecode(anchor) == original and not next(snapshot()))
end

jit.flush()
round()
round()  -- Reuse must also work after the allocator has been reset.
print("mcode reuse: ok")
