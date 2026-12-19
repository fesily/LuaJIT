for r=1,8 do
  local t={}
  for i=1,12000 do t[i]=string.rep("a",500)..i end
  assert(#t==12000)
  t=nil
  collectgarbage()
end
