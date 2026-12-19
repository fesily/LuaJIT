local function target() return debug.traceback() end
local function wrapper() return target() end
local trace=wrapper()
assert(trace:find("(tail call)",1,true),trace)

local function probe() local s=debug.traceback() return s end
local function fail() error("expected") end
local function nested() return fail() end
for i=1,200 do
  assert(not pcall(nested))
  local ok,t=pcall(probe)
  assert(ok and not t:find("(tail call)",1,true),t)
end
