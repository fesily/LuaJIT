local f=assert(loadstring("return function(n) local x=0 for i=1,n do x=x+i end return x end"))()
assert(assert(loadstring(string.dump(f)))(20)==210)
