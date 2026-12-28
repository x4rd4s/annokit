/* SPDX-License-Identifier: MIT */
/*
** annokit: work that Lua's C code does inside one instruction, told to the host so that its limit on
** instructions holds for it too. The host keeps a function of this type in the main thread's extra
** space (lua_getextraspace; new threads get a copy); it may raise an error. NULL: nobody counts.
*/

#ifndef annokit_charge_h
#define annokit_charge_h

#include <stddef.h>
#include <string.h>

#include "lua.h"

typedef void (*annokit_Charge) (lua_State *L, size_t work);

static inline void annokit_charge (lua_State *L, size_t work) {
  annokit_Charge charge;
  memcpy(&charge, lua_getextraspace(L), sizeof(charge));
  if (charge != NULL)
    charge(L, work);
}

/* bytes copied or compared in one go that count as one instruction */
#define ANNOKIT_BYTES_PER_WORK	16

#endif
