local u=require("jit.util")
local ops=require("jit.vmdef").bcnames
local counts={TNEW=0,TDUP=0,KEXT=0}
local maxgc=0
local function scan(f)
  local info=u.funcinfo(f)
  maxgc=math.max(maxgc,info.gcconsts)
  for pc=1,info.bytecodes-1 do
    local ix=(u.funcbc(f,pc)%256)*6
    local op=ops:sub(ix+1,ix+6):match("%S+")
    if counts[op] then counts[op]=counts[op]+1 end
  end
  if info.children then
    for i=1,info.gcconsts do
      local child=u.funck(f,-i)
      if type(child)=="proto" then scan(child) end
    end
  end
end
for _,path in ipairs(arg) do scan(assert(loadfile(path))) end
print("TNEW",counts.TNEW,"TDUP",counts.TDUP,"KEXT",counts.KEXT,"max GC constants",maxgc)
