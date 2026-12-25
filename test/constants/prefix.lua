-- x64 source-only KEXT checks. Run with both feature flags or KEXT alone.
local util=require("jit.util")
local function compile(src)
  local f=assert(loadstring(src,"=prefix"))
  assert(#string.dump(f)>0)
  return f
end
local a={}
for i=1,65538 do a[i]="x='v"..i.."'" end
local str="local x;"..table.concat(a,";")..";"
-- Slot 65535 remains a single KSTR. The prefix belongs to slot 65536.
local f=compile(str.."return x")
local function op(pc) return assert(util.funcbc(f,pc))%256 end
local plain=op(3)
local start
for pc=65534,65541 do
  if op(pc)~=plain then start=pc break end
end
assert(start and start>65536 and op(start+1)==plain)
assert(math.floor(util.funcbc(f,start-1)/65536)%65536==65535)
assert(math.floor(util.funcbc(f,start+1)/65536)%65536==0)
assert(f()=="v65538")
if pcall(require,"ffi") then
  local c=compile(str.."return 123456789123LL")
  assert(tostring(c())=="123456789123LL")
end
-- A relocated wide result, a global with a metatable, and a child proto.
local env=setmetatable({},{
  __index=function(_,k) assert(k=="missing_key") return 73 end,
  __newindex=function(t,k,v) assert(k=="out_key") rawset(t,k,v) end})
local global=compile(str..[[
  out_key=missing_key
  local function child() return out_key end
  return x,missing_key,child
]])
setfenv(global,env)
local x,y,g=global()
assert(x=="v65538" and y==73 and g()==73)
local tables=compile(str..[[
  local t={}
  for i=1,2000 do
    local item={x=42,y="yes",i}
    t[i]=item
    if i%100==0 then collectgarbage("step",10) end
  end
  return t
]])
collectgarbage("setpause",50)
local r=tables()
collectgarbage()
for i=1,2000 do assert(r[i].x==42 and r[i].y=="yes" and r[i][1]==i) end
-- Large start index constant in TSETM, including the resize retry.
for i=1,65538 do a[i]="x="..i..".25" end
local num="local x;"..table.concat(a,";")..";"
local tail=compile(num..[[
  local function many(...) return ... end
  local last
  for i=1,200 do
    last={x,many(i,nil,i+1,4,5,6,7,8,9,10)}
  end
  return last
]])
local function check()
  local t=tail()
  assert(t[1]==65538.25 and t[2]==200 and t[3]==nil and t[4]==201 and t[11]==10)
end
jit.flush()
check()
local hooks=0
debug.sethook(function() hooks=hooks+1 end,"",17)
check()
debug.sethook()
assert(hooks>0)
local test=compile(num..[[
  local sum=0
  for i=65537.25,65737.25,1 do sum=sum+i end
  return sum
]])
assert(test()==201*65637.25)
-- Discarded wide constant loads in boolean expressions must neutralize KEXT.
local disc_str = compile(str .. "return not ('v65538' or false)")
assert(disc_str() == false)
local disc_num = compile(num .. "return not (65538.25 or false)")
assert(disc_num() == false)
-- predict_next should still specialize pairs/next past 65536 GC constants.
local ref_iter = assert(loadstring("local s=0; for k,v in pairs({a=1}) do s=s+v end; return s"))
local isnext_op
do
  local info = util.funcinfo(ref_iter)
  -- The ISNEXT instruction immediately precedes the loop body; find its opcode by matching
  -- a pairs loop vs a custom iterator loop (which emits JMP instead of ISNEXT).
  local ref_custom = assert(loadstring("local function p(t) return next,t,nil end; local s=0; for k,v in p({a=1}) do s=s+v end; return s"))
  local n1, n2 = util.funcinfo(ref_iter).bytecodes, util.funcinfo(ref_custom).bytecodes
  local ops_custom = {}
  for pc = 1, n2 - 1 do ops_custom[util.funcbc(ref_custom, pc) % 256] = true end
  for pc = 1, n1 - 1 do
    local o = util.funcbc(ref_iter, pc) % 256
    if not ops_custom[o] then isnext_op = o end
  end
  assert(isnext_op)
end
local iter_f = compile(str .. [[
  local sum = 0
  for k, v in pairs({a = 10, b = 20}) do sum = sum + v end
  return sum
]])
assert(iter_f() == 30)
local found_isnext = false
do
  local n = util.funcinfo(iter_f).bytecodes
  for pc = n - 20, n - 1 do
    if pc >= 1 and util.funcbc(iter_f, pc) % 256 == isnext_op then
      found_isnext = true
      break
    end
  end
end
assert(found_isnext, "expected ISNEXT for wide pairs")
-- Multi-line constructor TSETM must preserve the final item's line number.
local ml_src = [[
local function pair() return 1, 2 end
return function()
  local t = {
    10,
    pair()
  }
  return t
end
]]
local ml_f = assert(loadstring(ml_src, "=ml"))()
local ml_t = ml_f()
assert(ml_t[1] == 10 and ml_t[2] == 1 and ml_t[3] == 2)
for pc = 1, util.funcinfo(ml_f).bytecodes - 1 do
  assert(util.funcinfo(ml_f, pc).currentline ~= 6, "TSETM should not be on closing brace line 6")
end
print("prefix OK")
