#include <iostream>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <iterator>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
int luaopen_libvlua(lua_State *L);
}

#define ASSERT_TRUE(cond) \
    do { \
        if (!(cond)) { \
            std::cerr << "Assertion failed: " #cond " at " << __FILE__ << ":" << __LINE__ << std::endl; \
            std::exit(1); \
        } \
    } while (0)

static void register_vlua(lua_State *L) {
    luaL_requiref(L, "libvlua", luaopen_libvlua, 1);
    lua_pop(L, 1);
}

static bool file_exists_and_non_empty(const std::string &path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    return f.tellg() > 0;
}

static void busy_work(lua_State *L) {
    int r = luaL_dostring(L,
        "local t = { a = { b = { c = 0 } } }\n"
        "for _ = 1, 80 do\n"
        "  for i = 1, 200000 do\n"
        "    t.a.b.c = t.a.b.c + 1\n"
        "  end\n"
        "end\n"
    );
    if (r != 0) {
        std::cerr << lua_tostring(L, -1) << std::endl;
    }
    ASSERT_TRUE(r == 0);
}

static int run_multistate_tests() {
    std::cout << "[C++ MultiState] two independent lua_State sessions..." << std::endl;
    lua_State *L1 = luaL_newstate();
    lua_State *L2 = luaL_newstate();
    ASSERT_TRUE(L1 && L2);
    luaL_openlibs(L1);
    luaL_openlibs(L2);
    register_vlua(L1);
    register_vlua(L2);

    const char *f1 = "unit_state1.pro";
    const char *f2 = "unit_state2.pro";
    std::remove(f1);
    std::remove(f2);

    int r = luaL_dostring(L1,
        "local v = require('libvlua')\n"
        "assert(v.start('luaH_get', 'unit_state1.pro', 1) == 0)\n"
        "local st = v.status()\n"
        "assert(st.running == true)\n"
        "assert(st.output == 'unit_state1.pro')\n"
        "assert(st.interval_ms == 1)\n"
    );
    if (r != 0) std::cerr << lua_tostring(L1, -1) << std::endl;
    ASSERT_TRUE(r == 0);

    r = luaL_dostring(L2,
        "local v = require('libvlua')\n"
        "assert(v.start('luaH_get', 'unit_state2.pro', 1) == 0)\n"
        "assert(v.status().running == true)\n"
    );
    if (r != 0) std::cerr << lua_tostring(L2, -1) << std::endl;
    ASSERT_TRUE(r == 0);

    busy_work(L1);
    busy_work(L2);

    r = luaL_dostring(L1,
        "local v = require('libvlua')\n"
        "local text, err = v.stop()\n"
        "assert(text, err)\n"
        "assert(v.status().running == false)\n"
        "local hits = tonumber(text:match('hits in target function%s*:%s*(%d+)'))\n"
        "assert(hits and hits > 0, 'expected hits in L1 profile')\n"
    );
    if (r != 0) std::cerr << lua_tostring(L1, -1) << std::endl;
    ASSERT_TRUE(r == 0);
    ASSERT_TRUE(file_exists_and_non_empty(f1));

    // Stopping L1 must not stop L2.
    r = luaL_dostring(L2,
        "local v = require('libvlua')\n"
        "assert(v.status().running == true, 'L2 should still be running after L1 stop')\n"
    );
    if (r != 0) std::cerr << lua_tostring(L2, -1) << std::endl;
    ASSERT_TRUE(r == 0);

    busy_work(L2);

    r = luaL_dostring(L2,
        "local v = require('libvlua')\n"
        "local text, err = v.stop()\n"
        "assert(text, err)\n"
        "local hits = tonumber(text:match('hits in target function%s*:%s*(%d+)'))\n"
        "assert(hits and hits > 0, 'expected hits in L2 profile')\n"
        "assert(v.close() == 0)\n"
        "assert(v.status().running == false)\n"
    );
    if (r != 0) std::cerr << lua_tostring(L2, -1) << std::endl;
    ASSERT_TRUE(r == 0);
    ASSERT_TRUE(file_exists_and_non_empty(f2));

    r = luaL_dostring(L1, "assert(require('libvlua').close() == 0)\n");
    ASSERT_TRUE(r == 0);

    lua_close(L1);
    lua_close(L2);
    std::remove(f1);
    std::remove(f2);
    std::cout << "  -> two-state independence OK" << std::endl;
    return 0;
}

static int run_error_tests() {
    std::cout << "[C++ Test] function-not-found error..." << std::endl;
    lua_State *L = luaL_newstate();
    ASSERT_TRUE(L);
    luaL_openlibs(L);
    register_vlua(L);
    int r = luaL_dostring(L,
        "local v = require('libvlua')\n"
        "local ok, err = v.start('definitely_missing_c_function', 'unit_missing.pro')\n"
        "assert(ok == nil)\n"
        "assert(type(err) == 'string' and err:find('not found', 1, true))\n"
        "assert(v.status().running == false)\n"
    );
    if (r != 0) std::cerr << lua_tostring(L, -1) << std::endl;
    ASSERT_TRUE(r == 0);
    lua_close(L);
    std::cout << "  -> function-not-found OK" << std::endl;
    return 0;
}

int main() {
    run_error_tests();
    run_multistate_tests();
    std::cout << "[C++ Test] All unit tests passed." << std::endl;
    return 0;
}
