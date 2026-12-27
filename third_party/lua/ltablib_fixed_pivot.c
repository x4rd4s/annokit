/* SPDX-License-Identifier: MIT */
/*
** annokit: ltablib.c without the clock. For large, badly balanced arrays table.sort takes its pivot
** from the clock, and with it the order of elements that compare equal; here it is always the same.
*/

#define l_randomizePivot() 0u

#include "ltablib.c"
