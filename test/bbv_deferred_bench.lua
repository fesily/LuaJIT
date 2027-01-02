-- Process a batch of invoices. Queue callbacks for discounted orders.
-- Default recorder settings. The side path ends in FNEW, which the
-- recorder cannot handle. Check all sums and all captured values.
-- Usage: src/luajit test/bbv_deferred_bench.lua [mode] [rows] [trials]
local b, u = require("jit.bbv"), require("jit.util")
jit.off(true)
local mode = arg[1] or "tiered"
local n, trials = tonumber(arg[2]) or 160000, tonumber(arg[3]) or 7
assert(n>=4000 and n%4==0 and trials>0 and trials%2==1)
local rows = {}
for i=1,256 do
  rows[i] = {units=i%12+1, price=25+i*0.25, discount=i%4==0,
             refund=i%3+0.25, tax=0.0625, fee=0.5, zone=1+i%6}
end

local function invoices(limit, data)
  local queue, k = {}, 0
  local gross, taxable, tax, rebate, fees = 0, 0, 0, 0, 0
  for i=1,limit do
    local r = data[(i-1)%256+1]
    local subtotal = r.units*r.price
    gross = gross+subtotal
    if r.discount then
      local refund = r.refund*r.units
      local base = subtotal-refund
      local charge = base*r.tax
      local service = r.fee*r.zone
      local cost = base+charge+service
      taxable = taxable+base
      tax = tax+charge
      rebate = rebate+refund
      fees = fees+service
      k = k+1
      queue[k] = function() return cost end
    end
  end
  return gross, taxable, tax, rebate, fees, k, queue
end

local reference = assert(loadstring(string.dump(invoices)))
jit.off(reference, true)
local expected = {reference(n, rows)}
local function validate(r)
  assert(r[6]==n/4 and #r[7]==r[6])
  for i=1,6 do assert(r[i]==expected[i]) end
  for i=1,r[6] do assert(r[7][i]()==expected[7][i]()) end
end
jit.off(validate)
b.off()
jit.flush()
if mode=="tiered" then b.tiered()
elseif mode=="hybrid" then b.hybrid()
elseif mode=="bbv" then b.on()
elseif mode=="interp" then jit.off()
else assert(mode=="trace") jit.on() end

validate({invoices(n, rows)})
local before, times = b.stats(), {}
for j=1,trials do
  collectgarbage()
  local start = os.clock()
  local result = {invoices(n, rows)}
  times[j] = (os.clock()-start)*1e9/n
  validate(result)
end
table.sort(times)
local s = b.stats()
local terminals = 0
for i=1,100 do
  local t = u.traceinfo(i)
  if t and t.linktype=="interpreter" then terminals=terminals+1 end
end
assert(s.failures==0)
local probes = s.sideprobes-before.sideprobes
if mode=="tiered" then
  assert(terminals>0 and probes==n*trials/4)
else
  assert(probes==0)
end
print(("%s ns=%.3f terms=%d probes=%.0f blocks=%.0f promoted=%.0f " ..
       "fallbacks=%.0f exits=%.0f backoffs=%.0f"):format(
  mode, times[(trials+1)/2], terminals, probes, s.executed-before.executed,
  s.promotions, s.fallbacks-before.fallbacks, s.exits-before.exits,
  s.backoffs-before.backoffs))
