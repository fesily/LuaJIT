local function keys(t)
  local s = {}
  for k,v in pairs(t) do
    assert(t[k] == v)
    s[#s+1] = k
  end
  return table.concat(s, ",")
end

-- PUC 5.1.5 fingerprints, including the singleton rehashes at 70 and 88.
local expected = {
  1287495375, 162462177, 1137024790, 407790167, 392275701, 1286554729, 654457664, 1252981663,
  1941539735, 1334929654, 1798305596, 1206182221, 1304362784, 430640525, 790694821, 1506970678,
  316515456, 805828526, 874266682, 826464205, 1493085422, 1390683335, 1751280668, 498382895,
  1281843421, 323253124, 590267378, 1799267035, 1289704999, 443296098, 134445022, 792931849,
  129512351, 1439668161, 728707410, 608085899, 1412257017, 1512050366, 1817745085, 1068614136,
  1215284113, 98072128, 200206782, 1486393454, 2142266743, 227402643, 1593562816, 75269143,
  519280104, 1304416609, 621221102, 916013468, 597309679, 1099258650, 1693870874, 1751564843,
  92082549, 870796135, 28331963, 1412556852, 1164628077, 418280112, 1051559756, 1249326755,
  1186509884, 1778103614, 693182153, 51009229, 500975909, 1641095944, 304402037, 380979334,
  748324900, 1671936422, 492443245, 894909108, 1798952482, 1532717901, 466426041, 344297141,
  275913702, 10048762, 1888055786, 2107262690, 376113979, 1785259695, 2020763246, 1101780705,
  1621540168, 790408195, 1053288935, 1514695593, 415922769, 1777531325, 1263327844, 28816120,
  2134387649, 1751084630, 915975396, 1816343113,
}
for n=1,100 do
  local t = {}
  for j=1,100 do t[(n*17+j*13)%101] = j end
  for j=1,75 do t[(n*23+j*37)%101] = nil end
  for j=1,40 do t["field"..j] = j end
  local h = 0
  for k in pairs(t) do
    local id = type(k) == "number" and k or 100+tonumber(k:sub(6))
    h = (h*257+id)%2147483647
  end
  assert(h == expected[n], n)
end

local function ctor() return {key50=1,key63=2,key76=3,key89=4} end
local function mix() return {11,22,[0]=33,a=4,b=5} end
local function dup() return {11,[1]=22} end
local function dynamic(k,v) return {a=1,[k]=v,a=3} end
local function pack(...) return {11,22,...} end
-- PUC 5.1 rehashes on the second key, even for a dynamic first field.
local function named(v) return {a=v} end
local function indexed(k,v) return {[k]=v} end
local function mixed(v) return {11,a=v} end
local function boolkey() return {[false]=42} end
local function check_singleton(make, makekey, makearray, makebool)
  for i=1,200 do
    local t = make(i)
    assert(t.a == i and next(t) == "a")
    t[1] = i
    assert(keys(t) == "1,a")
    local z = makekey(0,i)
    z[1] = i
    assert(z[0] == i and keys(z) == "1,0")
    local b = makekey(false,i)
    b[1] = i
    assert(b[false] == i and next(b) == 1 and next(b,1) == false)
    local a = makearray(i)
    a[2] = i
    assert(a[1] == 11 and a.a == i and keys(a) == "1,2,a")
    assert(makebool()[false] == 42)
  end
end
check_singleton(named, indexed, mixed, boolkey)
for _,strip in ipairs{false,true} do
  local function reload(f) return assert(loadstring(string.dump(f,strip))) end
  local fromdump = reload(indexed)
  -- Stock dumps omit unused capacity. Check contents, not reloaded order.
  assert(reload(named)(42).a == 42 and reload(boolkey)()[false] == 42)
  local ma = reload(mixed)(42)
  assert(ma[1] == 11 and ma.a == 42 and fromdump(0,42)[0] == 42)
  assert(not pcall(next, fromdump("a",1), false))
  assert(keys(fromdump(false,nil)) == "")
  for _,make in ipairs{ctor,reload(ctor)} do
    local t = make()
    assert(t.key50==1 and t.key63==2 and t.key76==3 and t.key89==4)
    if make==ctor then assert(keys(t) == "key50,key89,key63,key76") end
    t.key50 = nil
    assert(make().key50 == 1)
  end
  assert(keys(mix()) == "1,2,0,a,b")
  local mt=reload(mix)()
  assert(mt[1]==11 and mt[2]==22 and mt[0]==33 and mt.a==4 and mt.b==5)
  assert(reload(dup)()[1] == 11)
  assert(reload(dynamic)("a",2).a == 3)
  local t = reload(pack)(33,nil,55)
  assert(t[1] == 11 and t[3] == 33 and t[5] == 55)
end

-- Cross the 50-element SETLIST boundary with duplicate integer keys.
local fields = {}
for i=1,51 do fields[i] = i end
local t = assert(loadstring("return {"..table.concat(fields,",")..",[1]=77,[51]=88}"))()
assert(t[1] == 77 and t[51] == 51)

-- Explicitly starting the ipairs iterator at -1 must probe hash key 0.
local iter = ipairs({})
local zero = {[0]=9,1}
for i=1,200 do
  local k,v = iter(zero,-1)
  assert(k == 0 and v == 9)
  k,v = iter(zero,0)
  assert(k == 1 and v == 1)
end
zero[0] = nil
assert(iter(zero,-1) == nil)

local z = {1,2,3,[0]=4}
for i=1,10000 do
  local k = i%4
  z[k] = i
  assert(rawget(z,k) == i and z[k] == i)
  if k == 0 then
    assert(z[-0.0] == i)
    rawset(z,-0.0,i+1)
    assert(z[0] == i+1)
  end
end
assert(keys(z) == "1,2,3,0" and next(z,0) == nil and #z == 3)
local n = 0
local proxy = setmetatable({1,2}, {
  __index=function(_,k) assert(k==0); return 42 end,
  __newindex=function(_,k,v) assert(k==0); n=n+v end
})
for i=1,1000 do proxy[0]=1; assert(proxy[0]==42) end
assert(n==1000 and rawget(proxy,0)==nil)

-- A descending loop and an indirect index must still guard against zero.
for j=1,500 do
  local total=0
  for i=3,0,-1 do total=total+z[i] end
  assert(total==z[3]+z[2]+z[1]+z[0])
end
if not jit then return end
jit.off(true)
local util = require("jit.util")
local vm = arg[1] and dofile(arg[1]) or require("jit.vmdef")
local function opcode(f,pc)
  local pos = bit.band(util.funcbc(f,pc),255)*6
  return vm.bcnames:sub(pos+1,pos+6):match("%S+")
end
assert(opcode(ctor,1)=="TDUP")
local function dense(k,v) return {false,11,22,[k]=v} end
assert(opcode(dense,1)=="TDUP" and opcode(named,1)=="TDUP")

-- A simple local batch keeps TDUP without a save/load per list field.
local function batch(k,x) return {x,x,x,x,[k]=42} end
assert(opcode(batch,1)=="TDUP")
local stores=0
for pc=2,util.funcinfo(batch).bytecodes-1 do
  local op=opcode(batch,pc)
  assert(op~="TGETB")
  if op=="TSETB" then stores=stores+1 end
end
assert(stores==5)

-- TSETR/TGETR are raw bytecodes not normally emitted by the parser.
local function access(t,k,v) t[k]=v; return t[k] end
local function rawop(op)
  return string.char((assert(vm.bcnames:find(op.." ",1,true))-1)/6)
end
local body = string.dump(access,true)
local pc = assert(body:find(rawop("TSETV")..string.char(2,1,0),1,true))
assert(opcode(access,1)=="TSETV" and opcode(access,2)=="TGETV")
body = body:sub(1,pc-1)..rawop("TSETR")..body:sub(pc+1,pc+3)..
       rawop("TGETR")..body:sub(pc+5)
local raw = assert(loadstring(body))
for i=1,1000 do assert(raw(proxy,0,i)==i and rawget(proxy,0)==i) end
assert(n==1000 and keys(proxy)=="1,2,0")

-- Old string.buffer payloads can encode key 0 in the array part.
do
  local ok, buffer = pcall(require, "string.buffer")
  if ok then
    local t = buffer.decode(string.char(10, 1, 2))
    local k, v = next(t)
    assert(t[0] == true and k == 0 and v == true and next(t, k) == nil)
    -- Repeat slot 0 as an integer hash key (tag 6 and four zero bytes).
    local dup = string.char(11, 1, 1, 2, 6, 0, 0, 0, 0, 2)
    local decoded, err = pcall(buffer.decode, dup)
    assert(not decoded and err:find("duplicate table key", 1, true))
  end
end

-- Leave all 249 expression slots live. The probe alone may use slot 250.
local hasffi, ffi = pcall(require, "ffi")
local function wide(fields, expected)
  local src = "local k,x,y=...; return "..string.rep("nil,",245)..
    "{"..fields..",[k]=y}"
  local f = assert(loadstring(src))
  assert(util.funcinfo(f).stackslots == 250)
  assert(not loadstring(src..",1"))  -- Still no room for another expression.
  for _,fn in ipairs{f,assert(loadstring(string.dump(f,true)))} do
    local function get(k) return select(246, fn(k,7,99)) end
    assert(get(1)[1] == 10 and get(2)[2] == expected)
    assert(get(3)[3] == 99 and get("1")["1"] == 99)
    if hasffi then
      local k = ffi.new("int64_t",1)
      local t = get(k)
      assert(t[1] == 10 and t[k] == 99)
    end
  end
end
wide("10,x", 7)
wide("10,20", 20)
wide("10,x,[k]=y", 7)

if hasffi then
  local ct = ffi.metatype("struct { int x; }", {
    __eq = function() error("constructor invoked cdata equality") end
  })
  local function mixed(k,x) return {false,x,[k]=99} end
  local x = ct()
  assert(rawequal(mixed(2,x)[2],x) and mixed(1,x)[1]==false)
end

-- The implicit arg table also starts with one hash entry for arg.n.
local function implicit(...) return arg end
if opcode(implicit,1) == "ARG" then
  local t = implicit(nil,2)
  t[0] = 3
  assert(keys(t) == "0,2,n")
end

-- Inserting index 1 into a singleton hash must rehash on and off trace.
do
  local tnew = require("table.new")
  local clear = require("table.clear")
  for _,size in ipairs{1,2} do
    local t = tnew(0,size)
    clear(t)
    t.b = 1
    if size == 2 then t.j = 2 end  -- Exhaust a real two-node hash.
    clear(t)
    t.a = 1
    t[1] = 2
    assert(keys(t) == (size == 1 and "1,a" or "a,1"))
  end
  local function fill()
    local out = {}
    for i=1,200 do
      local t = tnew(0, 1)
      t.a = 1
      t[1] = i
      out[i] = t
    end
    return out
  end
  jit.flush()
  local out = fill()
  if jit.status() then assert(util.traceinfo(1)) end
  assert(keys(out[1]) == "1,a" and keys(out[200]) == "1,a")
end

if not jit.status() then return end
local function linear(t)
  local s=0
  for i=1,64 do s=s+t[i] end
  return s
end
local function masked(t)
  local s=0
  for i=1,640 do s=s+t[i%64+1] end
  return s
end
local a={}
for i=1,64 do a[i]=i end
jit.opt.start("hotloop=4")
for _,f in ipairs{linear,masked} do
  jit.flush()
  assert(f(a)==(f==linear and 2080 or 20800))
  local info=assert(util.traceinfo(1))
  assert(info.linktype=="loop")
  local abc=false
  for i=1,info.nins do
    local _,ot=util.traceir(1,i)
    local pos=bit.rshift(ot,8)*6
    local op=vm.irnames:sub(pos+1,pos+6)
    assert(op~="GT    ", "redundant positive-index guard")
    if op=="ABC   " then abc=true end
  end
  assert(abc)
end

-- An indirect index can change sign after the same trace has warmed up.
local function indirect(t, indices)
  local sum=0
  for i=1,640 do sum=sum+t[indices[i%64+1]] end
  return sum
end
local indices={}
for i=1,64 do indices[i]=i end
a[0],a[-1]=700,800
jit.flush()
assert(indirect(a,indices)==20800)
local loop,checks=false,0
for i=1,assert(util.traceinfo(1)).nins do
  local _,ot=util.traceir(1,i)
  local pos=bit.rshift(ot,8)*6
  local op=vm.irnames:sub(pos+1,pos+6)
  if op=="LOOP  " then loop=true end
  if loop then
    assert(op~="GT    ", "dynamic lower bound should be loop invariant")
    if op=="ABC   " then checks=checks+1 end
  end
end
assert(checks==2)
indices[1],indices[2]=0,-1
assert(indirect(a,indices)==20800+10*(700+800-3))
local empty=setmetatable({}, {__index=function() return 42 end})
assert(indirect(empty,indices)==640*42)

-- Open varargs should use the trace's exact array allocation. Keep the
-- table alive outside the loop so allocation sinking cannot erase it.
local function packlist(...) return {...} end
local function hotpack()
  local t
  for i=1,200 do t=packlist(i,nil,3) end
  return t
end
jit.flush()
local packed=hotpack()
assert(packed[1]==200 and packed[2]==nil and packed[3]==3)
local sized=false
for i=1,assert(util.traceinfo(1)).nins do
  local _,ot,a,h=util.traceir(1,i)
  local pos=bit.rshift(ot,8)*6
  local op=vm.irnames:sub(pos+1,pos+6)
  if op=="TNEW  " and a==4 and h==0 then sized=true end
  assert(op~="NEWREF")
end
assert(sized)
