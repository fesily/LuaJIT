-- Use the generated vmdef for this VM, even if another LuaJIT is installed.
local ok, err = pcall(jit.attach, function() end)
if not ok and err:find("vmevent API disabled", 1, true) then os.exit(77) end
assert(ok, err)
package.loaded["jit.vmdef"] = dofile(arg[1])
local dump = dofile(arg[2])
local rows, sum = {}, 0
dump.on("iT", arg[3])
for i = 1, 200 do
  rows[i] = {x = 1}  -- TDUP needs the address of the template table.
  sum = sum + 0x1p-1030
end
dump.off()
assert(#rows == 200 and sum > 0)

-- An error inside a VM event handler does not set the process exit code.
local file = assert(io.open(arg[3]))
local ir = file:read("*a")
file:close()
os.remove(arg[3])
assert(ir:match("TDUP%s+{0x%x+}"), ir)
local tiny = package.preload["string.buffer"] and "+0x1p-1030" or
             string.format("%+.17g", 0x1p-1030)
assert(ir:find(tiny, 1, true), ir)
assert(ir:match("TRACE %d+ stop"), ir)
