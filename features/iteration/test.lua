for i=1,1000 do
  local t={a=1,b=2,c=3,d=4,e=5}
  local s=""
  for k in pairs(t) do s=s..k end
  assert(s=="acbed",s)
end
