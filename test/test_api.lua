-- test_api.lua
-- status / close / set_config / interval / clear errors. Single lua_State.
package.cpath = "../bin/?.so;" .. package.cpath
local v = require "libvlua"

local function assert_true(cond, msg)
    if not cond then
        error(msg or "assertion failed", 2)
    end
end

-- Function not found must be a clear error, not a silent no-op.
local ok, err = v.start("this_function_does_not_exist_xyz", "missing.pro")
assert_true(ok == nil, "start(unknown) should return nil, err (got " .. tostring(ok) .. ")")
assert_true(type(err) == "string" and err:find("not found", 1, true),
            "start(unknown) error should mention 'not found': " .. tostring(err))
print("function-not-found error OK: " .. err)

local st = v.status()
assert_true(type(st) == "table")
assert_true(st.running == false)
assert_true(type(st.interval_ms) == "number")
assert_true(type(st.config) == "table")
assert_true(type(st.config.cpu_interval_ms) == "number")

local cfg = v.get_config()
assert_true(type(cfg.cpu_interval_ms) == "number" and cfg.cpu_interval_ms > 0)

v.set_config({ cpu_interval_ms = 7 })
cfg = v.get_config()
assert_true(cfg.cpu_interval_ms == 7, "set_config did not stick, got " .. tostring(cfg.cpu_interval_ms))

ok, err = v.start("luaV_execute", "api_interval.pro")
assert_true(ok == 0, "start after set_config failed: " .. tostring(err))
st = v.status()
assert_true(st.running == true)
assert_true(st.target == "luaV_execute")
assert_true(st.output == "api_interval.pro")
assert_true(st.interval_ms == 7, "session interval should be 7, got " .. tostring(st.interval_ms))
assert_true(st.backend == "sigprof")

local acc = 0
for i = 1, 200000 do acc = acc + i end

-- Already running on this state must fail clearly; other work stays running.
local ok2, err2 = v.start("luaV_execute", "api_again.pro")
assert_true(ok2 == nil, "second start should fail")
assert_true(type(err2) == "string" and err2:find("already running", 1, true),
            "already-running error unclear: " .. tostring(err2))
assert_true(v.status().running == true, "failed start must not stop the session")

local text, stop_err = v.stop()
assert_true(type(text) == "string", "stop failed: " .. tostring(stop_err))
st = v.status()
assert_true(st.running == false)
assert_true(st.output == "api_interval.pro")

-- Explicit interval argument overrides the default.
ok, err = v.start("luaV_execute", "api_arg.pro", 3)
assert_true(ok == 0, "start with interval arg failed: " .. tostring(err))
assert_true(v.status().interval_ms == 3)
for i = 1, 100000 do acc = acc + i end
text, stop_err = v.stop()
assert_true(type(text) == "string", "stop(arg) failed: " .. tostring(stop_err))

-- stop when idle is a clear error
local idle, idle_err = v.stop()
assert_true(idle == nil, "idle stop should return nil, err")
assert_true(type(idle_err) == "string" and idle_err:find("not running", 1, true),
            "idle stop error unclear: " .. tostring(idle_err))

assert_true(v.close() == 0)
st = v.status()
assert_true(st.running == false)
print("status/close/interval API OK")
