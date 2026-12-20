-- Compare stdout byte for byte with the unmodified prefix build.
-- Exercise both the two-slot shortcut and the ordinary rebuild path.
collectgarbage("stop")
local pad=""
for i=1,tonumber(arg[1]) or 0 do pad=pad.."pad='"..i.."';" end
if pad~="" then pad="local pad;"..pad end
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
      a.."=1,"..b.."=2,11", a.."=1,[0]=4", a.."=1,"..b.."=2,z=5"
    } do
      local f=assert(loadstring("local x,k=...;"..pad.."return {"..fields.."}","=order"))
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
