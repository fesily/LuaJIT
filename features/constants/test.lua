local a={}
for i=1,70000 do a[i]="x="..(100000+i) end
local f=assert(loadstring("local x;"..table.concat(a,";")..";return x"))
collectgarbage()
assert(f()==170000)
assert(not pcall(string.dump,f))
for i=1,70000 do a[i]="x='v"..i.."'" end
local g=assert(loadstring("local x;"..table.concat(a,";")..";return x"))
collectgarbage()
assert(g()=="v70000")
