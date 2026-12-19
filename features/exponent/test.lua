assert(tonumber("1e1048576")==math.huge)
assert(1e-1048576==0 and 0e1048576==0)
assert(tonumber("1e9999999999999999x")==nil)
