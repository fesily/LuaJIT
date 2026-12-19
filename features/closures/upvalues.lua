local a={}
for i=1,160 do a[i]="v"..i end
local s="local "..table.concat(a,",").."; v160=42;return function() return {"..table.concat(a,",").."} end"
local f=assert(loadstring(s))()
assert(debug.getinfo(f,"u").nups==160)
for i=1,200 do assert(f()[160]==42) end
