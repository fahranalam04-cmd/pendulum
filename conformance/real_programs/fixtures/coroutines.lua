local function gen(n)
  return coroutine.wrap(function() for i = 1, n do coroutine.yield(i * i) end end)
end
local s = 0
for v in gen(100) do s = s + v end
print(s)
local co = coroutine.create(function(a, b)
  local c = coroutine.yield(a + b)
  local d, e = coroutine.yield(c * 2)
  error("ends with an error: " .. (d + e))
end)
print(coroutine.resume(co, 1, 2))
print(coroutine.resume(co, 10))
print(coroutine.resume(co, 3, 4))
print(coroutine.status(co), coroutine.resume(co))
local producers = {}
for i = 1, 5 do producers[i] = gen(i) end
local out = {}
for round = 1, 5 do for i = 1, 5 do local v = producers[i](); if v then out[#out + 1] = v end end end
print(table.concat(out, " "))
