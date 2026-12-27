-- Hexadecimal expectations exercise a different conversion path.
local cases = {
  {"1.2300", 0x1.3ae147ae147aep0},
  {".0000012300e+6", 0x1.3ae147ae147aep0},
  {"000001.2500e2", 125},
  {"-98765.43210000000e-15", -0x1.b25ffda51cb60p-34},
  {"-0.000e+22", -0.0},
  {"0e-22", 0},
  -- Rounding 1/10^22 before multiplying by 5 changes the last bit.
  {"5e-22", 0x1.2e3b40a0e9b4fp-71},
  {"7e22", 0x1.da56a4b0835c0p75},
  {"9007199254740991e-22", 0x1.e392010175ee5p-21},
  {"9007199254740992e22", 0x1.0f0cf064dd592p126},
  -- Outside the exact range, including a wrapped 64-bit accumulator.
  {"9007199254740993e1", 0x1.4000000000001p56},
  {"9007199254740993e-2", 0x1.47ae147ae147cp46},
  {"18446744073709551617e0", 0x1p64},
  {"1e-23", 0x1.82db34012b251p-77},
  {"3e23", 0x1.fc3842bd1f072p77},
  {"3e-324", 0x1p-1074},
  {"-1e-400", -0.0},
  {"2147483647", 0x7fffffff},
  {"-2147483648", -0x80000000},
  {"2147483649", 0x80000001},
  {"0x1.8p-2", 0.375},
  {"0b101", 5},
}

local function check(i, n)
  local expected = cases[i][2]
  assert(n == expected and (n ~= 0 or 1/n == 1/expected), cases[i][1])
end

local input, output = {}, {}
for i, case in ipairs(cases) do
  local s = case[1]
  input[i] = s
  check(i, assert(loadstring("return "..s))())
  check(i, tonumber(" \t"..s.." "))
end

-- Keep the strings dynamic so a hot loop can use STRTO.
local function convert()
  for i = 1, #input do output[i] = tonumber(input[i]) end
end
for rep = 1, 100 do
  convert()
  for i = 1, #input do check(i, output[i]) end
end

for _, s in ipairs({"1.25x", "1e+", "1e1048576", "1.0e-22\0000", "1.2.3"}) do
  assert(tonumber(s) == nil, s)
end
