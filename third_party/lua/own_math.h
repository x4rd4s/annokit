/* SPDX-License-Identifier: MIT */
/*
** annokit: the functions of the C library whose last digits differ between systems, for scripts that
** have to give the same results on every computer (own_math.c). Included before one of Lua's files,
** it puts them in place of the library's; Lua's files themselves stay unchanged.
*/
#ifndef ANNOKIT_LUA_OWN_MATH_H
#define ANNOKIT_LUA_OWN_MATH_H

#include <math.h>

double annokit_sin(double x);
double annokit_cos(double x);
double annokit_tan(double x);
double annokit_asin(double x);
double annokit_acos(double x);
double annokit_atan2(double y, double x);
double annokit_exp(double x);
double annokit_log(double x);
double annokit_log2(double x);
double annokit_log10(double x);
double annokit_pow(double x, double y);

#if !defined(ANNOKIT_LUA_OWN_MATH_C)
#define sin annokit_sin
#define cos annokit_cos
#define tan annokit_tan
#define asin annokit_asin
#define acos annokit_acos
#define atan2 annokit_atan2
#define exp annokit_exp
#define log annokit_log
#define log2 annokit_log2
#define log10 annokit_log10
#define pow annokit_pow
#endif

#endif
