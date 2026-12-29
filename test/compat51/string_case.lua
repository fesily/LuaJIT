local t={"abcABC","ALREADY","lower",string.rep("XYz",27),"A" .. string.char(0,255) .. "b"}
for i=1,2000 do
  local s=t[i%#t+1]
  assert(string.lower(s)==(s:gsub("%u",function(c)return string.char(c:byte()+32) end)))
  assert(string.upper(s)==(s:gsub("%l",function(c)return string.char(c:byte()-32) end)))
end

-- All byte values in every lane, including the scalar tail and stack limit.
local function check(s, lower, upper)
  assert(s:lower() == lower and s:upper() == upper)
  assert("pre/"..s:lower()..":"..s:upper().."/"..s:lower() ==
         "pre/"..lower..":"..upper.."/"..lower)
  assert((s:lower()..s:upper()):reverse() == (lower..upper):reverse())
end
check("", "", "")
for _,len in ipairs{1,7,8,9,15,16,17,31,32,63,64,127,128,129,130,255,256,257,1024} do
  for j = 0, 255 do
    local lo = string.char(j >= 65 and j <= 90 and j+32 or j)
    local up = string.char(j >= 97 and j <= 122 and j-32 or j)
    for k = 1, math.min(len,9) do
      local pos = k == 9 and len or k
      local a, b = ("\0"):rep(pos-1), ("\255"):rep(len-pos)
      check(a..string.char(j)..b, a..lo..b, a..up..b)
    end
  end
end
for i = 1, 10000 do
  local s = "aZ\0"..i..("Bc"):rep(i%128)
  check(s, "az\0"..i..("bc"):rep(i%128), "AZ\0"..i..("BC"):rep(i%128))
end

-- Keep both the independent value and a loop-carried value live.
local prev, expected = "", ""
for i = 1, 3000 do
  local s = ("aB"):rep(i%100)..i
  local lower = s:lower()
  local joined = "["..prev.."]"..lower..s:upper()
  local lo, up = ("ab"):rep(i%100)..i, ("AB"):rep(i%100)..i
  assert(lower == lo and joined == "["..expected.."]"..lo..up)
  prev, expected = lower, lo
  if i%500 == 0 then collectgarbage() end
end

-- Numeric arguments, constant folding and repeated use in a buffer write.
assert(string.lower(123) == "123" and string.upper(-42) == "-42")
assert(not pcall(string.lower, {}))
local ok, buffer = pcall(require, "string.buffer")
if ok then
  local buf = buffer.new()
  for i = 1, 2048 do
    local s = "aZ"..i
    buf:reset():put("x", s:lower(), ":", s:upper(), ("CoNsT"):lower())
    assert(tostring(buf) == "xaz"..i..":AZ"..i.."const")
  end
end

-- Shared tmpbuf barrier: >128-byte lower/upper between two concats must not
-- clobber the first concat's bytes even when LUAJIT_DISABLE_BUFFER is set.
do
  -- Vary the input so the conversion stays inside the loop.
  local big = {("AbCdEfGh"):rep(20), ("XyZ"):rep(55)}
  local big_lo = {("abcdefgh"):rep(20), ("xyz"):rep(55)}
  for i = 1, 2000 do
    local k = i%2+1
    local a = "prefix-"..i.."-mid"
    local b = string.lower(big[k])
    local c = a.."-tail"
    assert(b == big_lo[k] and c == "prefix-"..i.."-mid-tail")
  end
end
