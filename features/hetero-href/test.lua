-- 5. Heterogeneous table layouts (HREFK -> HREF) for loads, stores, missing keys, metatables
do
  local base_mt = { __index = { fallback_val = 42 } }
  local tabs = {}
  for i = 1, 200 do
    local t = { id = i, score = i * 2 }
    -- Vary key count & hash size across 0..20 extra keys (hmask = 1, 3, 7, 15, 31)
    for e = 1, (i % 19) do
      t["k_" .. e .. "_" .. (i % 5)] = e
    end
    if (i % 2) == 0 then t.tag_a = true end
    if (i % 3) == 0 then t.tag_b = true end
    if (i % 5) == 0 then t.bonus = 10 end
    setmetatable(t, base_mt)
    tabs[i] = t
  end
  local sum = 0
  for rep = 1, 80 do
    for i = 1, #tabs do
      local t = tabs[i]
      t.score = t.score + 1
      local v = t.score + (t.tag_a and 1 or 0) + (t.tag_b and 2 or 0) + (t.bonus or t.fallback_val)
      sum = sum + v
    end
  end
  -- Verify against exact values
  local check = 0
  local expected = 0
  for i = 1, #tabs do
    assert(tabs[i].score == i * 2 + 80)
    check = check + tabs[i].score
    local extra = (i%2 == 0 and 1 or 0) + (i%3 == 0 and 2 or 0) + (i%5 == 0 and 10 or 42)
    expected = expected + 80*(2*i+extra) + 80*81/2
  end
  assert(sum == expected and check == 200 * 80 + 200 * 201)
end

local new = require("table.new")
local a = {}
for i=1,512 do
  a[i] = new(0, i%2 == 0 and 4 or 16)
  a[i].score = i
end
local function read(t)
  local s = 0
  for i=1,#t do s = s + t[i].score end
  return s
end
if jit.status() then jit.flush() end
for i=1,100 do assert(read(a)==512*513/2) end
if jit.status() then
  local u, vm = require("jit.util"), require("jit.vmdef")
  local found = false
  for n=1,64 do
    local tr = u.traceinfo(n)
    if tr then
      for k=1,tr.nins do
        local _,ot = u.traceir(n,k)
        local op = bit.band(bit.rshift(ot,8),255)*6
        if vm.irnames:sub(op+1,op+6)=="HREF  " then found=true end
      end
    end
  end
  assert(found, "expected generic HREF after a layout mismatch")
end
