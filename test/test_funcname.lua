-- test_funcname.lua
-- 验证 try_get_funcname_from_caller 的所有 case。
-- 不依赖宿主 luac 或本地 ./pprof；用 tools/vlua -flame 检查帧名。
package.cpath = "../bin/?.so;" .. package.cpath
local v = require "libvlua"

------------------------------------------------------------------------
-- Case 1: GETTABUP (全局函数)
------------------------------------------------------------------------
function global_func()
    local s = 0
    for i = 1, 3000 do
        s = s + i
    end
    return s
end

------------------------------------------------------------------------
-- Case 2: GETTABLE (table 字段调用)
------------------------------------------------------------------------
local module = {}
function module.table_func()
    local s = 0
    for i = 1, 3000 do
        s = s + i
    end
    return s
end

------------------------------------------------------------------------
-- Case 3: SELF (方法调用 obj:method())
------------------------------------------------------------------------
local obj = {}
function obj:method_func()
    local s = 0
    for i = 1, 3000 do
        s = s + i
    end
    return s
end

------------------------------------------------------------------------
-- Case 4: GETUPVAL (upvalue，闭包捕获的外层 local)
------------------------------------------------------------------------
local function upval_func()
    local s = 0
    for i = 1, 3000 do
        s = s + i
    end
    return s
end

------------------------------------------------------------------------
-- Case 5: MOVE (local 变量直接调用)
------------------------------------------------------------------------
local function make_caller()
    local local_func = function()
        local s = 0
        for i = 1, 3000 do
            s = s + i
        end
        return s
    end
    return function()
        local_func()  -- MOVE + CALL
    end
end
local call_local = make_caller()

------------------------------------------------------------------------
-- 调用入口
------------------------------------------------------------------------
local function run_all()
    for i = 1, 20000 do
        global_func()        -- case 1: GETTABUP
        module.table_func()  -- case 2: GETTABLE
        obj:method_func()    -- case 3: SELF
        upval_func()         -- case 4: GETUPVAL
        call_local()         -- case 5: MOVE (inside make_caller's closure)
    end
end

print("=== sampling ===")
local ok, err = v.start("luaV_execute", "funcname.pro", 1)
if ok ~= 0 then
    error("v.start failed: " .. tostring(err))
end
run_all()
local text, stop_err = v.stop()
if not text then
    error("v.stop failed: " .. tostring(stop_err))
end
print(text)

local hits = tonumber(text:match("hits in target function%s*:%s*(%d+)"))
if not hits or hits < 1 then
    error("funcname workload produced no luaV_execute hits")
end

local function find_tool()
    local candidates = {
        os.getenv("VLUA_TOOL"),
        "../bin/vlua",
        "../tools/vlua",
    }
    for _, p in ipairs(candidates) do
        if p and p ~= "" then
            local f = io.open(p, "r")
            if f then
                f:close()
                return p
            end
        end
    end
    return nil
end

local tool = find_tool()
if not tool then
    error("vlua converter not found (build tools/vlua); cannot validate function names")
end

local fl = "funcname.fl"
local cmd = string.format("%s -i funcname.pro -flame %s", tool, fl)
local rc = os.execute(cmd)
if rc ~= 0 and rc ~= true then
    error("vlua -flame failed: " .. cmd)
end
local f = io.open(fl, "r")
if not f then
    error("failed to read " .. fl)
end
local collapsed = f:read("*a")
f:close()
print("=== collapsed ===")
print(collapsed)

local expected = { "'global_func'", "'table_func'", "'method_func'", "'upval_func'", "'local_func'" }
for _, name in ipairs(expected) do
    if not collapsed:find(name, 1, true) then
        error("missing function name in collapsed stacks: " .. name)
    end
end
print("function names OK")
