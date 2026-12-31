-- Verify the x64 GC64 stitch frame store with short and long displacements.
jit.off(true, true)
local util = require("jit.util")
local bit = require("bit")

local function check(locals)
  jit.flush()
  local loop = assert(loadstring([[
    local diff = os.difftime
    return function(n)
      local sum = 0
      ]] .. locals .. [[
      for i = 1, n do
        sum = sum + diff(i + 1024.25, 1024.25)
      end
      return sum
    end
  ]]))()
  assert(loop(512) == 131328)
  local root = assert(util.traceinfo(1))
  assert(root.linktype == "stitch" and root.link > 1)
  local snap = util.tracesnap(1, root.nexit - 1)
  local ofs
  for i = 2, #snap - 1 do
    if bit.band(snap[i], 0x10000) ~= 0 then  -- SNAP_FRAME
      ofs = (bit.rshift(snap[i], 24) - 2) * 8
    end
  end
  -- mov qword [rdx+ofs], delta | FRAME_CONT (delta from the caller's PC).
  local disp = ofs < 128 and string.char(0x42, ofs)
                          or string.char(0x82, ofs, 0, 0, 0)
  local store = string.char(0x48, 0xc7) .. disp .. string.char(ofs + 8 + 2, 0, 0, 0)
  local mc = util.tracemc(1)
  assert(mc:find(store, 1, true), "missing immediate continuation frame store")
  collectgarbage()
  assert(loop(256) == 32896)
end

check("")
check("local a, b, c, d, e, f, g, h, i, j")
