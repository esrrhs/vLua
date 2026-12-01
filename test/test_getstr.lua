-- test_getstr.lua
-- 模拟实际业务的多层调用，各分支调用量不同。
-- CI 断言：calc_damage / update_kill 必须排在更冷路径前面。
-- 目标函数用 luaH_get：在 -O2/-O3 下 luaH_getshortstr 会被内联进 luaH_get，
-- 独立符号几乎采不到样本。
package.cpath = "../bin/?.so;" .. package.cpath
local v = require "libvlua"

local player = {
    role = {
        pos = { x = 0, y = 0, z = 0 },
        battle = {
            stat = { kill = 0, death = 0, assist = 0 },
            weapon = { ammo = 100, damage = 50 },
        },
        bag = {
            items = {},
            capacity = 100,
        },
    },
}

-- 叶子函数们，各自做不同量的 table get-by-string

local function calc_damage()
    for i = 1, 3000 do
        player.role.battle.weapon.damage = player.role.battle.weapon.damage + 1
    end
end

local function calc_ammo()
    for i = 1, 1000 do
        player.role.battle.weapon.ammo = player.role.battle.weapon.ammo - 1
    end
end

local function update_kill()
    for i = 1, 4000 do
        player.role.battle.stat.kill = player.role.battle.stat.kill + 1
    end
end

local function update_death()
    for i = 1, 500 do
        player.role.battle.stat.death = player.role.battle.stat.death + 1
    end
end

local function update_pos()
    for i = 1, 2000 do
        player.role.pos.x = player.role.pos.x + 1
        player.role.pos.y = player.role.pos.y + 1
    end
end

local function check_bag()
    for i = 1, 800 do
        local _ = player.role.bag.capacity
    end
end

-- 中间层函数

local function process_battle()
    calc_damage()
    calc_ammo()
    update_kill()
    update_death()
end

local function process_move()
    update_pos()
end

local function process_bag()
    check_bag()
end

-- 顶层

local function on_tick()
    process_battle()
    process_move()
    process_bag()
end

local function main()
    for i = 1, 3000 do
        on_tick()
    end
end

-- 1ms interval: denser samples so ranking assertions stay stable in CI.
local ok, err = v.start("luaH_get", "getstr.pro", 1)
if ok ~= 0 then
    error("v.start failed: " .. tostring(err))
end
main()
local text, stop_err = v.stop()
if not text then
    error("v.stop failed: " .. tostring(stop_err))
end
print(text)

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

local ranks, n = hotspot_ranks(text)
if n == 0 then
    error("no analysable hotspots in report")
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

local function find_rank(lineno)
    local suffix = "test_getstr.lua:" .. tostring(lineno)
    for loc, rank in pairs(ranks) do
        if loc:find(suffix, 1, true) then
            return rank, loc
        end
    end
    return nil, suffix
end

local r_damage, loc_damage = find_rank(source_line("weapon.damage = player.role.battle.weapon.damage"))
local r_kill, loc_kill = find_rank(source_line("stat.kill = player.role.battle.stat.kill"))
local r_death = find_rank(source_line("stat.death = player.role.battle.stat.death"))
local r_bag = find_rank(source_line("player.role.bag.capacity"))

if not r_damage then
    error("calc_damage hotspot not found in report")
end
if not r_kill then
    error("update_kill hotspot not found in report")
end
print(string.format("ranks: %s=%d  %s=%d  death=%s  bag=%s",
      loc_damage, r_damage, loc_kill, r_kill,
      tostring(r_death), tostring(r_bag)))

if r_death and r_damage >= r_death then
    error("calc_damage should rank ahead of colder update_death")
end
if r_death and r_kill >= r_death then
    error("update_kill should rank ahead of colder update_death")
end
if r_bag and r_damage >= r_bag then
    error("calc_damage should rank ahead of colder check_bag")
end
if r_bag and r_kill >= r_bag then
    error("update_kill should rank ahead of colder check_bag")
end
print("attribution ranking OK")
