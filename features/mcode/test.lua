local info=require("jit.util").mcodeinfo
jit.opt.start("hotloop=4","maxtrace=500","sizemcode=64","maxmcode=512")
local function batch()
  for i=1,32 do
    local f=assert(loadstring("local s="..i.."; for j=1,100 do s=s+j end return s"))
    assert(f()==5050+i)
  end
end
batch()
local size,free=info()
assert(size>0 and free>0)
collectgarbage()
collectgarbage()
local _,_,returned=info()
assert(returned>0)
for i=1,10 do batch();collectgarbage() end
assert(select(3,info())>returned)
jit.flush()
assert(info()==0)
batch()
