local f = assert(io.open("/work/lua_out.txt", "w"))
for i = 1, 50 do f:write(i, "\t", i * i, "\n") end
f:close()
local n, sum = 0, 0
for line in io.lines("/work/lua_out.txt") do
  local a, b = line:match("(%d+)\t(%d+)")
  n = n + 1; sum = sum + tonumber(b)
end
print(n, sum)
f = assert(io.open("/work/lua_out.txt", "rb"))
print(f:seek("end"), f:seek("set", 10), f:read(5))
f:close()
print(io.open("/work/does/not/exist.txt"))
print(os.rename("/work/lua_out.txt", "/work/lua_moved.txt"))
print(os.remove("/work/nothing-here"))
error("exit through an uncaught error")
