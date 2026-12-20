-- Install a call hook from a VM event. Target the traced coroutine explicitly.
jit.off(true)
local u=require("jit.util")
local phase,shape=assert(arg[1]),assert(arg[2])
local data={}
for i=1,1000 do data[i]=i end
local function add(i) return i+1 end
local function numeric()
  local s=0
  for i=1,1000 do s=s+add(i) end
  return s
end
local function iterator()
  local s=0
  for _,i in pairs(data) do s=s+add(i) end
  return s
end
local run=shape=="pairs" and iterator or numeric
local calls,starts,records,stops=0,0,0,0
local owner,installed
local function callback()
  if debug.getinfo(2,"f").func==add then calls=calls+1 end
end
local function install()
  installed=true
  debug.sethook(owner,callback,"c")
end
local function trace(what,id,fn)
  if installed then
    if what=="start" then starts=starts+1 end
    if what=="stop" then stops=stops+1 end
  elseif what==phase and fn==run then
    install()
  end
end
local function record(id,fn)
  if installed then
    records=records+1
  elseif phase=="record" and fn==add then
    install()
  end
end
jit.flush()
jit.opt.start("hotloop=3")
for i=1,60 do assert(add(i)==i+1) end
local code,addr=u.tracemc(1)
assert(code)
local function drive()
  owner=coroutine.running()
  jit.attach(trace,"trace")
  jit.attach(record,"record")
  assert(run()==501500 and installed)
  calls=0
  assert(run()==501500)
  debug.sethook()
  jit.attach(record)
  jit.attach(trace)
  local blob,p=u.tracemc(1)
  assert(calls==1000 and starts==0 and stops==0 and records==0,
         table.concat({calls,starts,stops,records},","))
  assert(code==blob and addr==p)
  assert(run()==501500)
end
coroutine.wrap(drive)()
print(phase,shape,"OK")
