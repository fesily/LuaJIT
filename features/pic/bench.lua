-- Run in a fresh process for each class count and dispatch mode.
local n = assert(tonumber(arg[1]))
local mode = arg[2] or "direct"
assert(n >= 1 and n <= 480 and n%1 == 0)
assert(mode == "direct" or mode == "meta" or mode == "store")
local a = {}
jit.off()
for i=1,n do
  local f = assert(loadstring("return function(self) return "..i.." end"))()
  if mode == "meta" then
    a[i] = setmetatable({}, {__index={step=f}})
  elseif mode == "store" then
    a[i] = {x=0, step=f}
  else
    a[i] = {step=f}
  end
end
for i=n+1,480 do a[i] = a[(i-1)%n+1] end
local function run(a,r)
  local s = 0
  for j=1,r do
    for i=1,480 do s = s + a[i]:step() end
  end
  return s
end
if mode == "store" then
  run = function(a,r)
    local s = 0
    for j=1,r do
      for i=1,480 do a[i].x=i; s = s + a[i]:step() end
    end
    return s
  end
end
local expected = run(a,1)
jit.on()
jit.off(true,true)
jit.on(run)
assert(run(a,200) == expected*200)
local t = {}
for i=1,5 do
  local start = os.clock()
  local result = run(a,1000)
  t[i] = (os.clock()-start)*1e9/480000
  assert(result == expected*1000)
end
table.sort(t)
print(mode,n,t[3],"ns/call")
