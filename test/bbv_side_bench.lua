-- Time a normally recorded branch or a terminal side exit. Use a fresh
-- process for each combination, e.g. test/bbv_side_bench.lua tiered retry.
local mode = arg[1] or "tiered"
local case = arg[2] or "retry"
local n, trials = tonumber(arg[3]) or 500000, tonumber(arg[4]) or 7
local limit = ({normal=100, capped=0, retry=100})[case]
local copies = tonumber(arg[5]) or (case=="capped" and 12 or 96)
assert(limit and n>=100 and n%2==0 and trials>0 and trials%2==1)
assert(copies>0 and copies%1==0 and copies<=1024)
local b, u = require("jit.bbv"), require("jit.util")
jit.off(true,true)
if mode == "tiered" then b.tiered(4)
elseif mode == "hybrid" then b.hybrid()
else assert(mode=="trace") b.off() end
jit.opt.start("hotloop=128", "hotexit=4", "maxside="..limit,
              case=="retry" and "maxrecord=48" or "maxrecord=4000")
-- Start the root on an odd iteration. Every even iteration takes the
-- side path. Both branches use exactly representable binary fractions.
local run = assert(loadstring("return function(n) local x=0.5 " ..
    "for i=1,n do if i%2==0 then " .. ("x=x+0.5 "):rep(copies) ..
    "else x=x+0.25 end end return x end", "=side"))()
local function check(m,x) assert(x == 0.5 + m/2*(copies*0.5+0.25)) end
check(20000,run(20000))
local root, side = u.traceinfo(1), u.traceinfo(2)
assert(root and root.linktype == "loop" and side)
if case == "normal" then assert(side.linktype ~= "interpreter") end
if case == "capped" or (case == "retry" and copies>=96) then
  assert(side.linktype == "interpreter")
end
local before, times = b.stats(), {}
for i=1,trials do
  local start = os.clock()
  local result = run(n)
  times[i] = (os.clock()-start)*1e9/n
  check(n,result)
end
local s = b.stats()
local exits = s.sideprobes-before.sideprobes
local joins = s.tracejoins-before.tracejoins
assert(s.failures==0)
if mode ~= "tiered" or case=="normal" then assert(exits==0) end
if mode=="tiered" and side.linktype=="interpreter" and copies>=12 then
  assert(exits>=n*trials/2 and joins>=n*trials/2)
end
table.sort(times)
print(("%s %s copies=%d n=%d trials=%d ns=%.3f link=%s probes=%.0f joins=%.0f")
  :format(mode,case,copies,n,trials,times[(trials+1)/2],side.linktype,
          exits,joins))
