-- Checks Lua on Kern (`lua /lib/lua/test.lua`; selftest runs it). Prints a
-- line per failure and exits with the number of failures.

local run, failed = 0, 0
local function check(name, ok, detail)
  run = run + 1
  if not ok then
    failed = failed + 1
    print("  lua: not ok: " .. name .. (detail and (" (" .. tostring(detail) .. ")") or ""))
  end
end

-- The language.
local function fib(n) if n < 2 then return n end return fib(n - 1) + fib(n - 2) end
check("recursion", fib(20) == 6765)
local t = {}
for i = 1, 1000 do t[i] = (i * 7919) % 1000 end
table.sort(t)
local sorted = true
for i = 2, #t do sorted = sorted and t[i - 1] <= t[i] end
check("table.sort", sorted)
local function counter() local n = 0 return function() n = n + 1 return n end end
local c = counter(); c(); c()
check("closures", c() == 3)
local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1) return b * 2 end)
check("coroutines", co(1) == 2 and co(10) == 20)
local ok, err = pcall(error, {code = 42})
check("pcall catches errors", not ok and err.code == 42)
ok, err = pcall(function() return nil + 1 end)
check("runtime errors have messages", not ok and err:find("arithmetic") ~= nil, err)
check("load", load("return 6 * 7")() == 42)
check("integers", math.maxinteger + 1 == math.mininteger and 7 // 2 == 3)
check("floats", math.abs(math.sqrt(2) ^ 2 - 2) < 1e-12 and 7 / 2 == 3.5)
check("math.floor/huge", math.floor(-2.5) == -3 and 1 / 0 == math.huge)
check("string.format", string.format("%5.2f|%d|%s|%x", math.pi, 42, "hi", 255) == " 3.14|42|hi|ff")
check("tostring of floats", tostring(0.1) == "0.1" and tostring(1e100) == "1e+100")
check("tonumber", tonumber("0x10") == 16 and tonumber("1e3") == 1000.0 and tonumber("z") == nil)
check("patterns", ("key = value"):match("^(%w+)%s*=%s*(%w+)$") == "key")
check("gsub", (("hello world"):gsub("o", "0")) == "hell0 w0rld")
check("utf8", utf8.len("ăîș") == 3)
local words = {}
for w in ("one two three"):gmatch("%a+") do words[#words + 1] = w end
check("gmatch", #words == 3 and words[3] == "three")
check("string.rep/byte/char", ("ab"):rep(3) == "ababab" and string.char(("A"):byte()) == "A")
check("string.pack", string.unpack("<i4", string.pack("<i4", -2)) == -2)

-- Memory: lots of garbage, then collected.
local big = {}
for i = 1, 100000 do big[i] = { i, tostring(i) } end
check("a big table", #big == 100000 and big[99999][2] == "99999")
big = nil
local before = collectgarbage("count")
collectgarbage()
check("garbage collection frees memory", collectgarbage("count") < before)
local s = string.rep("x", 1 << 20)
check("a 1 MiB string", #s == 1 << 20)

-- The operating system.
local name = "/tmp/lua-test.txt"
local f = assert(io.open(name, "w"))
f:write("first line\n", 42, "\n", 3.5, "\n")
f:close()
f = assert(io.open(name, "r"))
check("io read line", f:read("l") == "first line")
check("io read numbers", f:read("n") == 42 and f:read("n") == 3.5)
check("io read at the end", f:read("l") == "" and f:read("l") == nil)
f:close()
f = assert(io.open(name, "a"))
f:write("appended\n")
f:close()
local lines = 0
for _ in io.lines(name) do lines = lines + 1 end
check("io.lines after append", lines == 4, lines)
f = assert(io.open(name, "r"))
check("seek", f:seek("end") > 0 and f:seek("set", 6) == 6 and f:read(4) == "line")
f:close()
check("os.rename", os.rename(name, name .. ".2"))
check("io.open of a missing file fails", io.open(name) == nil)
check("os.remove", os.remove(name .. ".2") and not os.remove(name .. ".2"))

check("os.time", os.time() > 1577836800)
check("os.date", os.date("!%Y-%m-%d", 0) == "1970-01-01")
check("os.time of a table", os.time({year = 2000, month = 1, day = 1, hour = 0}) ~= nil)
check("os.clock", type(os.clock()) == "number")
check("os.getenv", os.getenv("KERN_NO_SUCH_VARIABLE") == nil)
check("os.tmpname", type(os.tmpname()) == "string")

-- Other programs, through /bin/sh.
local p = io.popen("echo from a pipe")
check("io.popen reads", p and p:read("a") == "from a pipe\n")
check("io.popen's close gives the status", p and p:close() == true)
local ok, how, code = os.execute("ls /no-such-dir")
check("os.execute reports failure", not ok and how == "exit" and code ~= 0, code)
ok, how, code = os.execute("echo quiet > /dev/null")
check("os.execute runs a command", ok == true and code == 0)
check("os.execute() says there is a shell", os.execute() == true)

print(string.format("  lua: %d checks, %d failed", run, failed))
os.exit(failed)
