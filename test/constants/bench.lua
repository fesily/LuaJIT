-- Source preparation is excluded from CPU times, included in process peak RSS.
local kind,n=arg[1],tonumber(arg[2])
local s
if kind=="list" then s="local x=...;return {"..string.rep("x,",n).."}"
elseif kind=="literal" then s="return {"..string.rep("1,",n).."}"
else
  local a={}
  for i=1,n do
    a[i]=kind=="nested" and ("{x="..i..".5,y=0}") or ("x="..i..".5")
  end
  s=kind=="nested" and ("return {"..table.concat(a,",").."}")
                    or ("local x;"..table.concat(a,";")..";return x")
end
collectgarbage()
local function rss()
  for l in io.lines("/proc/self/status") do
    if l:match("^VmHWM:") then return tonumber(l:match("%d+"))/1024 end
  end
end
local start=os.clock()
local f,err=loadstring(s,"=large")
local compiled=os.clock()
if not f then print("limit",err) return end
-- Isolate collection during first execution, leaving compilation unchanged.
if arg[3]=="stop-after-compile" then collectgarbage("stop") end
local t=f(4)
local done=os.clock()
local peak=rss()
local blob=string.dump(f)
if kind=="num" then assert(t==n+.5)
else
  for i=1,n do
    if kind=="nested" then assert(t[i].x==i+.5 and t[i].y==0)
    else assert(t[i]==(kind=="list" and 4 or 1)) end
  end
end
local u=require("jit.util")
local info=u.funcinfo(f)
if info.children and info.gcconsts==1 then info=u.funcinfo(u.funck(f,-1)) end
print((compiled-start)*1000,(done-compiled)*1000,peak,#blob/1048576,info.nconsts,info.gcconsts)
