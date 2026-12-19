local function f(n)
  local sum=0
  for i=1,n do sum=sum+i end
  return sum
end
local s=string.dump(f)
assert(s:sub(1,5)=="\27LuaQ")
local g=assert(loadstring(s))
assert(g(100)==5050)
local h=assert(loadstring(string.dump(g,true)))
assert(h(10)==55)
assert(not loadstring(s:sub(1,20)))
collectgarbage()
