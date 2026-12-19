math.randomseed(1)
assert(math.random()==1804289383/2147483647)
local function seq()
  math.randomseed(123)
  local t={}
  for i=1,5000 do t[i]=math.random(-10,10) end
  return table.concat(t,",")
end
local a=seq()
jit.off(seq)
assert(a==seq())
