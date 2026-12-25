-- Compare stdout byte for byte with the unmodified dontstarve build with the same GC.
-- Exercise both the two-slot shortcut and the ordinary rebuild path.
collectgarbage("stop")
local function emit(t)
  local s={}
  for k,v in pairs(t) do
    assert(t[k]==v)
    s[#s+1]=tostring(k).."="..tostring(v)
  end
  print(table.concat(s,","))
end
for i=1,32 do
  for j=1,32 do
    local a,b="field"..i,"field"..j
    for _,fields in ipairs{
      a.."=1", a.."=1,"..b.."=2", a.."=nil,"..b.."=false",
      a.."=x,"..b.."=x+1", a.."=1,"..b.."=2,[k]=3",
      a.."=1,"..b.."=2,11", a.."=1,[0]=4", a.."=1,"..b.."=2,z=5",
      "[true]=1", a.."=1,[true]=2", "[false]=1,"..b.."=2"
    } do
      local f=assert(loadstring("local x,k=...;return {"..fields.."}","=order"))
      local t=f(7,"dynamic")
      emit(t)
      t[a]=nil
      t[3]=42
      t[a]=5
      t.extra=20
      emit(t)
    end
  end
end
