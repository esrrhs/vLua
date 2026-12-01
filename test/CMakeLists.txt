# Tests use the vendored Lua 5.3.6 interpreter so VM internals match
# the headers used to compile libvlua.so.

set(VLUA_TEST_ENV
    "LUA_CPATH=${CMAKE_SOURCE_DIR}/bin/?.so\;${CMAKE_SOURCE_DIR}/bin/lib?.so"
    "VLUA_TOOL=${CMAKE_SOURCE_DIR}/bin/vlua"
)

function(vlua_lua_test name script)
    add_test(
        NAME ${name}
        COMMAND $<TARGET_FILE:lua53> ${CMAKE_CURRENT_SOURCE_DIR}/${script}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${VLUA_TEST_ENV}")
endfunction()

vlua_lua_test(test_getstr test_getstr.lua)
vlua_lua_test(test_funcname test_funcname.lua)
vlua_lua_test(test_hotreload test_hotreload.lua)
vlua_lua_test(test_vlua test_vlua.lua)
vlua_lua_test(test_api test_api.lua)
vlua_lua_test(test_hotreload_stress test_hotreload_stress.lua)

# Stress is crash-or-pass and can run longer than the smoke tests.
set_tests_properties(test_hotreload_stress PROPERTIES TIMEOUT 180)
set_tests_properties(test_getstr PROPERTIES TIMEOUT 120)
set_tests_properties(test_vlua PROPERTIES TIMEOUT 120)
set_tests_properties(test_funcname PROPERTIES TIMEOUT 120)
set_tests_properties(test_hotreload PROPERTIES TIMEOUT 120)

# Two lua_State sessions + error paths (cannot be expressed in one interpreter).
add_executable(unit_test unit_test.cpp)
target_include_directories(unit_test PRIVATE ${LUA_INCLUDE_DIR})
target_link_libraries(unit_test PRIVATE vlua lua_vendor)
set_target_properties(unit_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/test
    ENABLE_EXPORTS ON
    BUILD_RPATH "${CMAKE_SOURCE_DIR}/bin"
)
add_test(NAME unit_test COMMAND $<TARGET_FILE:unit_test>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(unit_test PROPERTIES
    ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_SOURCE_DIR}/bin"
    TIMEOUT 60
)

# Converter tests (legacy + v2 metadata, proto export). Optional bench is
# documented in the README and is not run here: overhead is statistical.
if(GO_EXECUTABLE)
    add_test(
        NAME test_converter
        COMMAND ${GO_EXECUTABLE} test
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/tools
    )
    set_tests_properties(test_converter PROPERTIES TIMEOUT 60)
endif()
