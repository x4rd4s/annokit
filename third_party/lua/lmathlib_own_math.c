/* SPDX-License-Identifier: MIT */
/* annokit: lmathlib.c with the functions of own_math.h. */
#include "lprefix.h"

#include "own_math.h"

/* On Windows luaconf.h asks for C89, and lmathlib.c then calculates log(x, 2) in another way. */
#define LUA_LIB
#include "luaconf.h"
#undef LUA_USE_C89

#include "lmathlib.c"
