local buf=require("string.buffer")
local function make() return {1,2,3,4,[0]=77,[-1]=88,k=99} end
local function write(file,s)
  local f=assert(io.open(file,"wb")); f:write(s); f:close()
end
local function read(file)
  local f=assert(io.open(file,"rb"));local s=f:read("*a");f:close();return s
end
local function check(t)
  assert(t[0]==77 and t[-1]==88 and t.k==99 and #t==4)
  for i=1,4 do assert(t[i]==i) end
end
if arg[1]=="write" then
  write(arg[2]..".bc",string.dump(make))
  write(arg[2]..".buf",buf.encode(make()))
else
  check(assert(loadstring(read(arg[2]..".bc")))())
  check(buf.decode(read(arg[2]..".buf")))
end
