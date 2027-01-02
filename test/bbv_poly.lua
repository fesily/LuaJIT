-- Differential test for type changes across joins, calls and table writes.
local bbv = require("jit.bbv")
local cases, seed = tonumber(arg[1]) or 100, tonumber(arg[2]) or 8761
local initial = seed
assert(select(2, bbv.status()), "this build has no BBV backend")
jit.off(true, true)

local function choice(t)
  seed = seed * 16807 % 2147483647
  return t[seed % #t + 1]
end
local marker = {}
local atoms = {false, true, 0, -0.0, 0/0, 1.5, -2, 2^31,
               "", "x", "123", marker, print, 3, 0}
local function value()
  if choice({0,1,2,3,4,5,6}) ~= 0 then return choice(atoms) end
end
local dests = {"a", "b", "c", "d", "t.x", "t[k]", "t[2]"}
local function read()
  return choice({"a","b","c","d","t.x","t[k]","t[2]","t.y","i","true","false",
                 "nil","0","2.5","'123'","'abc'","box?.field"})
end
local function expression()
  local op = choice({"and","or","??","==","~=","or","and","not","call",
                     "truth","copy","??","==","~=","not","call"})
  local x, y = read(),read()
  if op == "not" then return "not "..x end
  if op == "call" then return "pick("..x..","..y..")" end
  if op == "truth" then return "("..x.." and "..y.." or "..read()..")" end
  if op == "copy" then return x end
  return "("..x.." "..op.." "..y..")"
end
local function make()
  local lines = {"return function(pick,t,k,box,a,b,c,d)", "for i=1,4 do"}
  for _=1,choice({6,12,16,24,38}) do
    local dst = choice(dests)
    if choice({0,1,2}) == 0 then
      lines[#lines+1] = "if "..expression().." then "..dst.."="..expression()
                      .." else "..dst.."="..expression().." end"
    else
      lines[#lines+1] = dst.."="..expression()
    end
  end
  lines[#lines+1] = "end return a,b,c,d,t.x,t[k],t[2],t.y end"
  return table.concat(lines,"\n")
end

local function equal(a,b)
  if a==b then return a~=0 or 1/a==1/b end
  return a~=a and b~=b
end
local function fresh(x,y,z,mt)
  return setmetatable({x=x,y=y,[2]=z},mt)
end
local function pick(x,y) if x==nil then return y end return x end

local blocks, calls = 0, 0
for i=1,cases do
  local source=make()
  local ref=assert(loadstring(source,"=kernel"))()
  local fn=assert(loadstring(source,"=kernel"))()
  jit.off(ref)
  bbv.on(1,choice({1,2,3,4,5,8}))
  bbv.flush()
  for j=1,16 do
    local x,y,z,a,b,c,d = value(),value(),value(),value(),value(),value(),value()
    local key = choice({"x","y","other",1,2,0,-1,0.5,250,false,marker})
    local box
    if j%2 == 0 then box={field=value()} end
    local mt = choice({false, false, {}, {__index={x=123,y=false}},
      {__index=function(_,k) return k end, __newindex=function(t,k,v)
        rawset(t,k,v)
        rawset(t,"_count",(rawget(t,"_count") or 0)+1)
      end}})
    local t1,t2 = fresh(x,y,z,mt or nil), fresh(x,y,z,mt or nil)
    local expected = {ref(pick,t1,key,box,a,b,c,d)}
    local actual = {fn(pick,t2,key,box,a,b,c,d)}
    for k=1,8 do
      if not equal(expected[k],actual[k]) then
        error(("seed %d case %d call %d result %d, expected %s got %s\n%s")
          :format(initial,i,j,k,tostring(expected[k]),tostring(actual[k]),source))
      end
    end
    for _,k in ipairs{"x","y","_count",2,key} do
      if not equal(rawget(t1,k),rawget(t2,k)) then
        error(("seed %d case %d call %d table key %s\n%s")
          :format(initial,i,j,tostring(k),source))
      end
    end
    calls = calls + 1
  end
  local s=bbv.stats()
  assert(s.failures==0 and s.executed>0)
  blocks=blocks+s.executed
end
print(("ok - %d mixed kernels, %d calls, %d native blocks, seed %d")
  :format(cases,calls,blocks,initial))
