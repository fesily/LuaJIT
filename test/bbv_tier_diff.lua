-- Run distinct interpreter and tiered copies. Vary backedges, side effects
-- and thresholds, including code which the trace recorder has to abandon.
-- Usage: src/luajit test/bbv_tier_diff.lua [cases] [seed]
local b = require("jit.bbv")
local cases, seed = tonumber(arg[1]) or 60, tonumber(arg[2]) or 1493
local initial = seed
assert(select(2, b.status()))
jit.off(true, true)

local function random(n)
  seed = seed * 16807 % 2147483647
  return 1 + seed % n
end
local function choose(t) return t[random(#t)] end

-- Exact integer and binary-fraction arithmetic. The closed upvalue is
-- independent in each copy and persists across flushes and mode changes.
local function generate()
  local code = {"local state = 0.5",
    "local function bump(v) state = state + 0.25 return v + state end",
    "return function(n,t,x,flag)",
    "local s, a, j = 0.5, x, 0"}
  local loop = random(4)
  code[#code+1] = ({
    "for i=1,n do",
    "for i=n,1,-1 do",
    "while j<n do j=j+1 local i=j",
    "local i=0 repeat i=i+1",
  })[loop]
  local lhs = {"s","a","s","t[1]","t.y"}
  local rhs = {"i","x","0.125","1.5","t[2]","s%13","a%17","t.x","t.y%7"}
  for _=1,choose({3,4,6,10,19,33}) do
    local dst, op, src = choose(lhs), choose({"+","-"}), choose(rhs)
    local stmt = dst.."="..dst..op..src
    local what = random(10)
    if what <= 3 then
      local cond = choose({"flag", "i%3==0", "a<s", "t.y>i", "not flag"})
      stmt = "if "..cond.." then "..stmt.." else "..dst.."="..dst.."+0.25 end"
    elseif what == 4 then
      stmt = dst.."=bump("..dst..")"
    elseif what == 5 then
      stmt = "for k=1,3 do "..stmt.." end"
    end
    code[#code+1] = stmt
  end
  code[#code+1] = loop == 4 and "until i>=n" or "end"
  code[#code+1] = "return s,a,j,state,t[1],t.y,t.x end"
  return table.concat(code, "\n")
end

local function copy(src, reference)
  local chunk = assert(loadstring(src, "=tiered"))
  if reference then jit.off(chunk, true) end
  return chunk()
end
local mt = {__index = function(t)
  t.reads = t.reads+1
  return 2.25
end}
local function fresh(x, missing)
  local t = {x,-0.25,y=0.5,reads=0}
  if missing then return setmetatable(t,mt) end
  t.x = 1.25
  return t
end

local calls, blocks, handoffs, promotions = 0, 0, 0, 0
local probes, joins = 0, 0
for k=1,cases do
  jit.flush()
  local cap = choose({1,2,4,8})
  b.tiered(1,cap)
  local hot = choose({5,11,23,56})
  jit.opt.start("hotloop="..hot, k%4 == 0 and "hotexit=1" or "hotexit=3",
                k%4 == 0 and "maxside=0" or "maxside=100",
                k%5 == 0 and "maxrecord=48" or "maxrecord=4000")
  local src = generate()
  local ref, fn = copy(src,true), copy(src,false)
  for j=1,12 do
    if j==6 then jit.flush(fn,true) end
    if j==9 then jit.off(fn) end
    if j==10 then jit.on(fn) end
    if j==11 then collectgarbage() end
    local n = j == 1 and 2 or random(3*hot)+7
    local x = choose({1,-3,2.25,0.5})
    local flag = ({false,true,0,nil,"ok"})[j%5+1]
    local t,u = fresh(x,j%4==0), fresh(x,j%4==0)
    local expected, actual = {ref(n,t,x,flag)}, {fn(n,u,x,flag)}
    for i=1,7 do
      if expected[i] ~= actual[i] or t.reads ~= u.reads then
        error(("seed %d case %d call %d result %d expected %s got %s, reads %d/%d\n%s")
          :format(initial,k,j,i,tostring(expected[i]),tostring(actual[i]),
                  t.reads,u.reads,src))
      end
    end
    calls=calls+1
  end
  local s=b.stats()
  assert(s.failures==0)
  for _,v in ipairs(b.versions(fn)) do assert(v.id<=cap) end
  blocks=blocks+s.executed
  handoffs=handoffs+s.handoffs
  promotions=promotions+s.promotions
  probes,joins=probes+s.sideprobes,joins+s.tracejoins
end
assert(blocks>0)
if cases>=50 then assert(handoffs>0 and promotions>0) end
print(("ok - %d tiered kernels, %d calls, %d BBV blocks, %d handoffs, %d promotions, " ..
       "%d side probes, %d trace joins, seed %d")
  :format(cases,calls,blocks,handoffs,promotions,probes,joins,initial))
