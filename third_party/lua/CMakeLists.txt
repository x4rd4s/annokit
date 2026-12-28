# SPDX-License-Identifier: MIT
#
# Lua 5.4.8 (https://www.lua.org, sources from https://github.com/lua/lua tag v5.4.8): the
# language of mod scripts (engine/script, docs/modding/scripts.md). Only the core and the libraries
# a sandboxed script may use: no io, os, package and debug libraries and no stand-alone interpreter.
# Some files are built through one of ours that includes them, so that scripts give the same results on
# every computer: lstate_fixed_seed.c (string hashes), ltablib_fixed_pivot.c (table.sort) and
# *_own_math.c (own_math.c in place of the C library's sin, exp, log and pow).
# lstring.c, lstrlib.c and lvm.c are changed where a comment says "annokit": the work of patterns and
# long strings counts towards the limit on instructions (charge.h).

enable_language(C)

add_library(annokit_lua STATIC
    lapi.c
    lauxlib.c
    lbaselib.c
    lcode.c
    lcorolib.c
    lctype.c
    ldebug.c
    ldo.c
    ldump.c
    lfunc.c
    lgc.c
    llex.c
    lmathlib_own_math.c
    lmem.c
    lobject_own_math.c
    lopcodes.c
    lparser.c
    lstate_fixed_seed.c
    lstring.c
    lstrlib.c
    ltable.c
    ltablib_fixed_pivot.c
    ltm.c
    lundump.c
    lutf8lib.c
    lvm_own_math.c
    lzio.c
    own_math.c
)
target_include_directories(annokit_lua SYSTEM PUBLIC .)
set_target_properties(annokit_lua PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    target_compile_definitions(annokit_lua PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(annokit_lua PRIVATE /fp:precise)
else()
    target_compile_options(annokit_lua PRIVATE -ffp-contract=off)  # no fused operations: they round otherwise
endif()
if(NOT WIN32)
    target_link_libraries(annokit_lua PUBLIC m)
endif()
