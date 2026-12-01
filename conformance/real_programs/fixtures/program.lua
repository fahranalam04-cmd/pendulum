-- Strings, patterns, tables, closures, metatables, integer and float
-- arithmetic, protected calls (which use WebAssembly exceptions here).
local function fib(n) if n < 2 then return n end return fib(n - 1) + fib(n - 2) end
print(_VERSION, fib(24))
print(string.format("%5.2f %d %s %q %x %g", 3.14159, 42, "str", "a\nb", 255, 1e20))
print(("hello world from lua"):gsub("(%w+)", function(w) return w:sub(1, 1):upper() .. w:sub(2) end))
print(string.rep("ab", 5, "-"), ("x"):byte(), string.char(76, 117, 97), #("\u{4e16}\u{754c}"))
local t = {}
for i = 1, 20 do t[i] = (i * 7919) % 101 end
table.sort(t)
print(table.concat(t, ","))
table.sort(t, function(a, b) return a > b end)
print(t[1], t[#t], select("#", table.unpack(t)))
local V = {}
V.__index = V
V.__add = function(a, b) return setmetatable({x = a.x + b.x, y = a.y + b.y}, V) end
V.__tostring = function(v) return "(" .. v.x .. "," .. v.y .. ")" end
print(tostring(setmetatable({x = 1, y = 2}, V) + setmetatable({x = 10, y = 20.5}, V)))
print(7 // 2, 7 % 3, -7 // 2, -7 % 3, 7 / 2, 2 ^ 10, 1 << 62, math.maxinteger + 1 == math.mininteger, 3 | 5, ~0)
print(math.floor(-3.5), math.ceil(-3.5), math.huge, -math.huge, math.pi, math.sqrt(2), math.type(1), math.type(1.0))
print(pcall(function() error("boom") end))
print(pcall(function() error({code = 7}) end))
print(select(2, pcall(function() local x = nil; return x.field end)))
print(pcall(function() return pcall(error, "inner") end))
local ok, err = xpcall(function() return nil + 1 end, function(m) return "handled: " .. m end)
print(ok, err)
local depth = 0
local function recurse() depth = depth + 1; return 1 + recurse() end
print(pcall(recurse) == false, depth > 1000)
local acc = 0
for i = 1, 300000 do acc = (acc * 31 + i) % 1000000007 end
print(acc)
