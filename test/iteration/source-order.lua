-- Compare stdout with PUC 5.1.5. Source constructors only.
collectgarbage("stop")
local function emit(t)
  local a={}
  for k,v in pairs(t) do
    assert(t[k]==v)
    a[#a+1]=tostring(k).."="..tostring(v)
  end
  print(table.concat(a,","))
end
local cases={"a","b",0,1,2,3,9,-1,1.5,true,false}
local function single(k,v) return {[k]=v} end
local function prefix(k,v) return {11,[k]=v} end
local function dynamic(k,v) return {v,[k]=v} end
for _,f in ipairs{single,prefix,dynamic} do
  for _,k in ipairs(cases) do
    for _,j in ipairs(cases) do
      for _,r in ipairs(cases) do
        local t=f(k,22)
        t[j]=33
        t[r]=44
        emit(t)
      end
    end
  end
end

local function g(v) return v+1,66 end
local keyset={0,1,2,3,4,5,8,49,50,51,52,255,256,257,"a",true,false,0.5,-2}
for _,n in ipairs{2,3,7,49,50,51,53,98,102,257,299} do
  for _,suffix in ipairs{"[k]=v","[k]=v,[k]=false","[k]=v,[1]=99,nil,22,[k]=15",
                         "[k]=v,true,31,[k]=g(v),g(v)"} do
    for _,kind in ipairs{"dense","mixed","explicit"} do
      local list={}
      for j=1,n do
        list[j]=kind=="mixed" and ({"v","nil","false","'a'","45.5","g(v)"})[j%6+1]
          or (j==1 and "false" or tostring(j))
      end
      local code="return function(k,v,g) return {"..(kind=="explicit" and "a=10," or "")..
        table.concat(list,",")..","..suffix.."} end"
      local f=assert(loadstring(code))()
      for _,k in ipairs(keyset) do emit(f(k,55,g)) end
    end
  end
end

-- Exercise post-construction updates and the hot TSETM path.
local function tail(n)
  if n==1 then return 1 elseif n==2 then return nil,2
  elseif n==3 then return 1,nil,3 elseif n==4 then return 1,2,3,4 end
end
for _,prefix in ipairs{"","nil,","nil,nil,","1,","a=1,","[0]=1,","a=1,2,",
                         "a=1,b=2,","a=1,b=2,c=3,"} do
  for n=0,4 do
    local f=assert(loadstring("return function(n,g) return {"..prefix.."g(n)} end"))()
    for i=1,500 do
      local t=f(n,tail)
      local len=#t
      t[n+1]=88
      t[0]=90
      if i==1 or i==500 then
        io.write(len,";")
        emit(t)
      end
    end
  end
end
