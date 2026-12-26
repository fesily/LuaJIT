-- Literal substitutions and cases that must use the general matcher.
local function subst(s, pat, repl, limit, expected, count)
  local result, n = s:gsub(pat, repl, limit)
  assert(result == expected and n == count)
end
subst("a.b.c/last.txt", "%.", "_", 10, "a_b_c/last_txt", 3)
subst("a.b.c", "%.", "", 1, "ab.c", 1)
subst("a.b.c", "%.", "_", 0, "a.b.c", 0)
subst("abc", "b", 42, 2, "a42c", 1)
subst("123", 2, "x", 1, "1x3", 1)
subst("a\0.b", "%.", "x\0y", 1, "a\0x\0yb", 1)
subst("a%b", "%%", "_", 1, "a_b", 1)
subst("ab", "^b", "_", 1, "ab", 0)
subst("a.b", "%.", "[%0]", 1, "a[.]b", 1)
subst("a.b", "%.", {["."]="!"}, 1, "a!b", 1)
subst("a.b", "%.", function(c) return c..c end, 1, "a..b", 1)
subst("a.b", "x", error, 10, "a.b", 0)
assert(not pcall(string.gsub, "abc", "x", false))

-- Compare a hot call site with a literal byte scan, including result arity.
local function check(first, last, ...)
  assert(select("#", ...) == (first and 2 or 1))
  local a, b = ...
  assert(a == first and b == last)
end

local lua52 = ("x"):find("x*", 3) == nil
local function run(s, sep, q, init)
  local start = init < 0 and #s + init + 1 or init
  local pos = math.max(1, math.min(#s+1, start))
  for i = #s, pos, -1 do
    if s:sub(i,i) == sep then pos = i+1 break end
  end
  local p = "[^"..sep.."]"..q.."$"
  if (lua52 and start > #s+1) or (q == "+" and pos > #s) then
    check(nil, nil, s:find(p, init))
    assert(s:match(p, init) == nil)
  else
    check(pos, #s, s:find(p, init))
    assert(s:match(p, init) == s:sub(pos))
  end
end

local starts = {1, 0, 2, -1, -5, -100, 9, 100}
for _, sep in ipairs{"/", ".", "-", "^", "[", "\255"} do
  for _, q in ipairs{"*", "+"} do
    for i = 1, 2048 do
      local s = ("a"):rep(i%18)..sep.."b\0"..("x"):rep(i%17)
      if i%7 == 0 then s = s..sep end
      if i%11 == 0 then s = "" end
      run(s, sep, q, starts[i%#starts+1])
    end
  end
end

-- Plain search, captures, escaped classes and non-suffix patterns fall back.
check(2, 7, ("x[^/]*$"):find("[^/]*$", 1, true))
check(nil, nil, ("x/y"):find("[^/]+$", 1, true))
assert(("x/y"):match("([^/]+)$") == "y")
assert(("a4b"):match("[^%d]+$") == "b")
assert(("a/b"):match("[^/]+") == "a")
assert(("a/"):match("[^/]*$") == "")
assert(("a/"):match("[^/]+$") == nil)
assert(("a/b"):find("[^/]+$", -1) == 3)
assert(("a/b"):find("[^/]+$", 2.9) == 3)

-- Change the result arity, pattern and start after recording the same loop.
local cases = {
  {"abc/def", "[^/]+$", 1, 5, 7},
  {"abc/", "[^/]+$", 1, nil, nil},
  {"abc/", "[^/]*$", 1, 5, 4},
  {"abc/def", "[^/]+$", -2, 6, 7},
  {"a.b/c", "[^.]+$", 1, 3, 5},
  {"a.b/c", "[^/]+$", 1, 5, 5},
  {"abc/def", "[^/]+$", 6.9, 6, 7},
  {"x/y", "%a+$", 1, 3, 3},
}
for i = 1, 8192 do
  local t = cases[math.floor((i-1)/256)%#cases+1]
  check(t[4], t[5], t[1]:find(t[2], t[3]))
end
