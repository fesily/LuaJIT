local new = require("table.new")
local clear = require("table.clear")
local buffer = require("string.buffer")
local function pack(...) return {11,22,...} end
local function touch(t,k,v)
  t[k]=v
  return t[k],rawget(t,k)
end
local function ctor(x) return {x,x+1,x+2} end
local function exercise()
  for round=1,64 do
    for _,n in ipairs{1,2,3,7,8,15,16,31,32,63,64,65,257} do
      local t=new(n,0)
      for i=1,n do t[i]=i end
      assert(#t==n and table.maxn(t)==n)
      for j,k in ipairs{1,n,0,-1,-2147483648,2147483647,n+1,-0.0} do
        local a,b=touch(t,k,j)
        assert(a==j and b==j)
      end
      assert(t[0]==8 and #t==n+1)
      local seen,c={},0
      for k,v in pairs(t) do
        assert(not seen[k] and v==t[k])
        seen[k],c=true,c+1
      end
      assert(c==n+5)
      local pos=0
      for k,v in ipairs(t) do
        pos=pos+1
        assert(k==pos and v==t[pos])
      end
      assert(pos==n+1)
      local copy=buffer.decode(buffer.encode(t))
      for k,v in pairs(t) do assert(copy[k]==v) end
      clear(t)
      assert(next(t)==nil and #t==0)
      for i=n,1,-1 do t[i]=i end
      assert(t[n]==n and #t==n)
      if round%16==0 then collectgarbage("collect") end
      assert(t[n]==n and t[1]==1)
    end
    local p=pack(33,nil,55)
    assert(p[1]==11 and p[2]==22 and p[3]==33 and p[4]==nil and p[5]==55)
  end
end
exercise()
for i=1,2000 do
  local t=ctor(i)
  if i%53==0 then collectgarbage("step") end
  assert(t[3]==i+2 and t[1]==i and t[0]==nil)
end
-- An explicit iterator call can start at a negative control value.
local iter=ipairs({})
local k,v=iter({[0]=9,1},-1)
assert(k==0 and v==9)
