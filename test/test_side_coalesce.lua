-- From src/ run ./luajit ../test/test_side_coalesce.lua [enabled]
-- Pass enabled on a supported build with -DLJ_OPT_SIDE_COALESCE.
local strict = arg[1] == "enabled"
local errors = require("jit.vmdef").traceerr
local nyicoal
for id, message in pairs(errors) do
  if message == "NYI: register coalescing too complex" then nyicoal = id end
end
assert(nyicoal)
jit.off()
local failures, sides = 0, 0
local side
local function trace(event, tr, fn, pc, err)
  if event == "abort" and err == nyicoal then failures = failures + 1 end
  if event == "start" then side = err end  -- Parent trace number on start.
  if event == "stop" and side then sides = sides + 1 end
end

-- Keep integers, GC pointers and doubles live across a table shape exit.
local function exercise(ng, nf, mixed)
  local init, body, names = {}, {}, {}
  for j = 1, ng + nf do
    local v = "v"..j
    names[j] = v
    if j > ng then
      init[j] = "local "..v.."="..j..".125"
      body[j] = v.."="..v.."+x*"..j.."+i"
    elseif not mixed or j%2 == 0 then
      init[j] = "local "..v.."="..j
      body[j] = v.."=bit.bxor("..v.."+i*"..j..",i+"..j..")"
    else
      init[j] = "local "..v.."=b["..j.."]"
      body[j] = "sum=sum+"..v..".y*"..j..";"..v.."=b[i+"..j.."]"
    end
  end
  local src = "return function(a,b,count) local sum=0;"..table.concat(init,";")..
    ";for k=1,count do for i=1,#a do local x=a[i].x;sum=sum+x;"..
    table.concat(body,";").." end end return sum,"..table.concat(names,",").." end"
  local f, ref = assert(loadstring(src))(), assert(loadstring(src))()
  jit.off(ref, true)
  jit.on(f, true)
  local a, b = {}, {}
  local u, v, w = {x=1.125}, {x=-2.5,y=2,z=3}, {x=3.75,foo=4,bar=5,t=6,b=2}
  for i = 1, 2000 do a[i] = i%3 == 0 and v or u end
  for i = 1, 2100 do b[i] = {y=i*0.25} end
  local function check()
    local expected = {ref(a,b,4)}
    for j = 1, 3 do
      local got = {f(a,b,4)}
      assert(#got == #expected)
      for i = 1, #got do assert(got[i] == expected[i], i) end
    end
  end
  check()
  for i = 1, #a, 13 do a[i] = w end
  collectgarbage()
  check()
  jit.flush()
  check()
end

jit.on()
jit.off(true, true)
jit.opt.start("hotloop=10", "hotexit=3", "maxrecord=4000")
jit.attach(trace, "trace")
exercise(20, 0, false)
exercise(20, 20, true)
exercise(24, 24, true)
jit.attach(trace)
print("NYICOAL", failures, "side traces", sides)
if strict then
  assert(failures == 0, "unexpected LJ_TRERR_NYICOAL")
  assert(sides > 0, "no side trace compiled")
end
