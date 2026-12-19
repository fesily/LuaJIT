for r=1,12 do
  local a={}
  for i=1,5000 do a[i]={i,string.rep("a",i%1650)..i} end
  for i=1,5000,2 do a[i]=nil end
  collectgarbage()
  for i=2,5000,2 do assert(a[i][2]==string.rep("a",i%1650)..i) end
end
collectgarbage()
