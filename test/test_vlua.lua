-- test_vlua.lua
-- 构造 a.b.c 风格的大量 table get-by-string，验证 vlua 能定位到热点行。
-- CI 断言：hot_a / hot_b 必须排在已缓存的 cold_a 前面。
package.cpath = "../bin/?.so;" .. package.cpath

local v = require "libvlua"

local player = {
    role = {
        pos = { x = 0, y = 0, z = 0 },
        battle = {
            stat = { kill = 0, death = 0, assist = 0 },
        },
    },
    bag = {
        items = {},
    },
}
for i = 1, 100 do
    player.bag.items[i] = { id = i, count = 1, expire = 0 }
end

-- hot_a: 深嵌套链式访问，每轮 12 次 getshortstr
local function hot_a()
    for i = 1, 2000 do
        player.role.pos.x = player.role.pos.x + 1
        player.role.pos.y = player.role.pos.y + 1
        player.role.pos.z = player.role.pos.z + 1
    end
end

-- hot_b: 循环里每轮 3 次 getshortstr
local function hot_b()
    for i = 1, 2000 do
        player.role.battle.stat.kill = player.role.battle.stat.kill + 1
    end
end

-- cold_a: 已缓存的局部变量（应该不会出现在热点前列）
local function cold_a()
    local pos = player.role.pos
    for i = 1, 2000 do
        pos.x = pos.x + 1
        pos.y = pos.y + 1
        pos.z = pos.z + 1
    end
end

local function work()
    for _ = 1, 2000 do
        hot_a()
        hot_b()
        cold_a()
    end
end

local function hotspot_ranks(report)
    local ranks = {}
    local n = 0
    for loc in report:gmatch("%d+%.%d+%%%s+(%S+)") do
        n = n + 1
        if not ranks[loc] then
            ranks[loc] = n
        end
    end
    return ranks, n
end

local function min_rank(ranks, lineno)
    local needle = "test_vlua.lua:" .. tostring(lineno)
    local best
    for loc, rank in pairs(ranks) do
        if loc:find(needle, 1, true) then
            if not best or rank < best then
                best = rank
            end
        end
    end
    return best
end

print("start sampling luaH_get...")
local ok, err = v.start("luaH_get", "call.pro", 1)
if ok ~= 0 then
    error("v.start failed: " .. tostring(err))
end

work()

local text, stop_err = v.stop()
if not text then
    error("v.stop failed: " .. tostring(stop_err))
end
print("--- stop() returned text report ---")
print(text)

local ranks, n = hotspot_ranks(text)
if n == 0 then
    error("no analysable hotspots for luaH_get")
end

local function source_line(snippet)
    local src = arg[0]
    local i = 0
    for line in io.lines(src) do
        i = i + 1
        if line:find(snippet, 1, true) then
            return i
        end
    end
    error("snippet not found in " .. tostring(src) .. ": " .. snippet)
end

local r_hot_a = min_rank(ranks, source_line("player.role.pos.x = player.role.pos.x + 1"))
               or min_rank(ranks, source_line("player.role.pos.y = player.role.pos.y + 1"))
               or min_rank(ranks, source_line("player.role.pos.z = player.role.pos.z + 1"))
local r_hot_b = min_rank(ranks, source_line("player.role.battle.stat.kill = player.role.battle.stat.kill + 1"))
local r_cold = min_rank(ranks, source_line("pos.x = pos.x + 1"))
            or min_rank(ranks, source_line("pos.y = pos.y + 1"))
            or min_rank(ranks, source_line("pos.z = pos.z + 1"))

if not r_hot_a then
    error("hot_a location missing from report")
end
if not r_hot_b then
    error("hot_b location missing from report")
end
print(string.format("ranks: hot_a=%d  hot_b=%d  cold_a=%s", r_hot_a, r_hot_b, tostring(r_cold)))
if r_cold then
    if r_hot_a >= r_cold then
        error("hot_a should rank ahead of cached cold_a")
    end
    if r_hot_b >= r_cold then
        error("hot_b should rank ahead of cached cold_a")
    end
end
print("luaH_get attribution OK")

-- luaV_execute has a large symbol range, so it must produce samples.
-- Keep this short: it only checks that the sampler attributes *something*.
print("start sampling luaV_execute (mechanism check)...")
ok, err = v.start("luaV_execute", "call_vexec.pro", 1)
if ok ~= 0 then
    error("v.start luaV_execute failed: " .. tostring(err))
end
work()
text, stop_err = v.stop()
if not text then
    error("v.stop luaV_execute failed: " .. tostring(stop_err))
end
if not text:find("hits in target function") then
    error("luaV_execute report missing hit summary")
end
local hits = tonumber(text:match("hits in target function%s*:%s*(%d+)"))
if not hits or hits < 1 then
    error("luaV_execute produced no hits")
end
print("luaV_execute mechanism OK, hits=" .. hits)
