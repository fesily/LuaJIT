-- Run through grayagain.c. Only a black table holds the rescued object.
local root = {}
local weak = setmetatable({}, {__mode = "v"})
local calls = 0
local function replace()
  local u = newproxy(true)
  getmetatable(u).__gc = function() calls = calls + 1 end
  weak[1] = u
  root.saved = u
end

local function run(interrupt)
  collectgarbage("collect")
  collectgarbage("stop")
  local before = calls
  local dirty, rescued = false, false
  for i = 1, 20000 do
    local done, marking, remarked, black = gcstep(root)
    if i == 1 then assert(marking and not remarked) end
    if marking and black then
      if not remarked and not dirty then
        root.child = {i}
        dirty = true
      elseif remarked and not rescued then
        -- The early pass has made root black again. Re-dirty it and
        -- require the ordinary atomic pass to retain its new reference.
        assert(dirty and root.child[1] < i)
        replace()
        rescued = true
        if interrupt then
          collectgarbage("collect")
          done = true
        end
      elseif remarked and rescued then
        error("unexpected second incremental remark of root")
      end
    end
    if done then
      assert(rescued and weak[1] and weak[1] == root.saved and calls == before)
      root.saved, root.child = nil, nil
      collectgarbage("collect")
      collectgarbage("collect")
      assert(not weak[1] and calls == before + 1)
      return
    end
  end
  error("requeued threads prevented completion")
end

run(false)
run(true)
run(false)
print("early remark, repeat barrier, forced GC and finalization passed")
