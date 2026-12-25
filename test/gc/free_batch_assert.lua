-- Keep live allocations between dead runs. Mix tables, strings, closures,
-- threads and large arrays. Exercise partial steps and full collections.
-- Run with and without -DLJ_OPT_FREE_BATCH=1, both -jon and -joff.
local new = require("table.new")
local function exercise()
  local keep = {}
  for pass = 1, 24 do
    local tmp = {}
    for i = 1, 2048 do
      local t = new(i % 47, i % 10)
      t[1], t.key, t.self = i, pass, t
      if i % 41 == 0 then
        local function read() return t end
        keep[#keep + 1] = {read, i, pass}
      elseif i % 83 == 0 then
        tmp[i] = coroutine.create(function() return t end)
      else
        tmp[i] = t
      end
    end
    tmp[0] = new(65536, 16)
    tmp[0][65536] = "large"
    tmp = nil
    for i = 1, 12 do collectgarbage("step", 0) end
    if pass % 3 == 0 then collectgarbage() end
    for _, v in ipairs(keep) do
      local t = v[1]()
      assert(t.self == t and t[1] == v[2] and t.key == v[3])
    end
  end
end
exercise()
collectgarbage()
collectgarbage()
