-- Source preparation is excluded from CPU times, included in process peak RSS.
local kind,n=arg[1],tonumber(arg[2])
local s
local nested=kind=="nested" or kind=="fixed"
if kind=="list" then s="local x=...;return {"..string.rep("x,",n).."}"
elseif kind=="literal" then s="return {"..string.rep("1,",n).."}"
else
  local a={}
  for i=1,n do
    a[i]=kind=="fixed" and "{x=1,y=0}" or kind=="nested" and ("{x="..i..".5,y=0}") or ("x="..i..".5")
  end
  s=nested and ("return {"..table.concat(a,",").."}")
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
local t=f(4)
local done=os.clock()
local peak=rss()
local blob=string.dump(f)
if kind=="num" then assert(t==n+.5)
else
  for i=1,n do
    if nested then assert(t[i].x==(kind=="fixed" and 1 or i+.5) and t[i].y==0 and t[i]~=t[i-1])
    else assert(t[i]==(kind=="list" and 4 or 1)) end
  end
end
local u=require("jit.util")
local info=u.funcinfo(f)
if info.children and info.gcconsts==1 then info=u.funcinfo(u.funck(f,-1)) end
print((compiled-start)*1000,(done-compiled)*1000,peak,#blob/1048576,info.nconsts,info.gcconsts)

-- Optional static instruction counts, outside all timed regions.
if arg[3]=="count" then
  local names=require("jit.vmdef").bcnames
  local counts={TDUP=0,TNEW=0,KEXT=0}
  local function scan(fn)
    local fi=u.funcinfo(fn)
    local prev
    for i=1,fi.bytecodes-1 do
      local ins=u.funcbc(fn,i)
      local ix=(ins%256)*6
      local op=names:sub(ix+1,ix+6):match("%S+")
      if counts[op] then counts[op]=counts[op]+1 end
      if prev=="KEXT" then
        local key="wide_"..op
        counts[key]=(counts[key] or 0)+1
      end
      prev=op
    end
    if fi.children then
      for i=1,fi.gcconsts do
        local child=u.funck(fn,-i)
        if type(child)=="proto" then scan(child) end
      end
    end
  end
  scan(f)
  for k,v in pairs(counts) do io.write(k,"=",v," ") end
  print()
end
