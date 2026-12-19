local function target() return debug.traceback() end
local function wrapper() return target() end
local trace=wrapper()
assert(trace:find("(tail call)",1,true),trace)
