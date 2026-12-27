/* SPDX-License-Identifier: MIT AND SunPro */
/*
** annokit: sin, exp, log and their like, calculated with nothing but IEEE 754 additions,
** multiplications, divisions and square roots (which every system rounds alike) and compiled without
** fused operations. So they give the same bits on every computer; the C libraries' differ in the
** last ones. Correct to about one unit in the last place, pow() to a few, and sin(), cos() and
** tan() to 1e-10 or so beyond a million.
**
** The approximations are fdlibm's (https://www.netlib.org/fdlibm):
**
** Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
** Developed at SunPro, a Sun Microsystems, Inc. business. Permission to use, copy, modify, and
** distribute this software is freely granted, provided that this notice is preserved.
*/
#define ANNOKIT_LUA_OWN_MATH_C
#include "own_math.h"

static const double kLn2 = 6.93147180559945286227e-01;
static const double kLn2Hi = 6.93147180369123816490e-01; /* its first bits: k * kLn2Hi is exact */
static const double kLn2Lo = 1.90821492927058770002e-10;
static const double kLn10 = 2.30258509299404590109e+00;
static const double kPi = 3.14159265358979311600e+00;
static const double kPiLo = 1.22464679914735317636e-16;
static const double kHalfPiHi = 1.57079632673412561417e+00;
static const double kHalfPiLo = 6.07710050650619224932e-11;

double annokit_exp(double x) {
    double k, hi, lo, t, c;
    if (isnan(x)) {
        return x;
    }
    if (x > 710.0) {
        return HUGE_VAL;
    }
    if (x < -746.0) {
        return 0.0;
    }
    k = floor(x / kLn2 + 0.5);
    hi = x - k * kLn2Hi;
    lo = k * kLn2Lo;
    x = hi - lo;
    t = x * x;
    c = x - t * (1.66666666666666019037e-01 +
                 t * (-2.77777777770155933842e-03 +
                      t * (6.61375632143793436117e-05 +
                           t * (-1.65339022054652515390e-06 + t * 4.13813679705723846039e-08))));
    return ldexp(1.0 - ((lo - (x * c) / (2.0 - c)) - hi), (int)k);
}

/* The logarithm of x = m * 2^k with m from sqrt(1/2) to sqrt(2), as f + rest with f = m - 1. */
static double split_log(double x, double *k, double *f) {
    int e;
    double m = frexp(x, &e);
    double s, z, w, r, half;
    if (m < 7.07106781186547524401e-01) {
        m *= 2.0;
        --e;
    }
    *k = e;
    *f = m - 1.0;
    s = *f / (2.0 + *f);
    z = s * s;
    w = z * z;
    r = w * (3.999999999940941908e-01 + w * (2.222219843214978396e-01 + w * 1.531383769920937332e-01)) +
        z * (6.666666666666735130e-01 +
             w * (2.857142874366239149e-01 + w * (1.818357216161805012e-01 + w * 1.479819860511658591e-01)));
    half = 0.5 * *f * *f;
    /* log(m) = f - (half - s * (half + r)) */
    return half - s * (half + r);
}

/* Whether log(x) is no ordinary number: *out is it then. */
static int special_log(double x, double *out) {
    if (isnan(x) || x < 0.0) {
        *out = (double)NAN;
        return 1;
    }
    if (x == 0.0 || isinf(x)) {
        *out = x == 0.0 ? -HUGE_VAL : HUGE_VAL;
        return 1;
    }
    return 0;
}

double annokit_log(double x) {
    double k, f, rest;
    if (special_log(x, &rest)) {
        return rest;
    }
    rest = split_log(x, &k, &f);
    return k * kLn2Hi - ((rest - k * kLn2Lo) - f);
}

double annokit_log2(double x) {
    double k, f, rest;
    if (special_log(x, &rest)) {
        return rest;
    }
    rest = split_log(x, &k, &f);
    return k + (f - rest) / kLn2; /* exact for the powers of two */
}

double annokit_log10(double x) {
    double r, n;
    if (special_log(x, &r)) {
        return r;
    }
    r = annokit_log(x) / kLn10;
    n = floor(r + 0.5);
    return fabs(r - n) <= 5e-16 * fabs(n) ? n : r; /* so that the powers of ten give whole numbers */
}

/* x to the n for a whole n: exact where the result can be. */
static double whole_power(double x, double n) {
    double result = 1.0;
    int left = (int)fabs(n);
    for (; left > 0; left /= 2) {
        if (left % 2 != 0) {
            result *= x;
        }
        x *= x;
    }
    return n < 0.0 ? 1.0 / result : result;
}

double annokit_pow(double x, double y) {
    double whole;
    if (y == 0.0 || x == 1.0) {
        return 1.0;
    }
    if (isnan(x) || isnan(y)) {
        return (double)NAN;
    }
    whole = floor(y);
    if (x < 0.0 && !isinf(y) && !isinf(x) && whole != y) {
        return (double)NAN;
    }
    if (fabs(y) <= 1024.0) {
        if (whole == y) {
            return whole_power(x, y);
        }
        if (fabs(y) == 0.5 && !isinf(x)) {
            return y > 0.0 ? sqrt(x) : 1.0 / sqrt(x);
        }
        if (y - whole > 0.5) {
            whole += 1.0;
        }
        x = fabs(x);
        if (x > 0.0 && !isinf(x)) {
            const double power = whole_power(x, whole);
            if (power > 0.0 && !isinf(power)) {
                return power * annokit_exp((y - whole) * annokit_log(x));
            }
        }
        return annokit_exp(y * annokit_log(x));
    }
    if (fabs(x) == 1.0) {
        return isinf(y) || fmod(y, 2.0) == 0.0 ? 1.0 : x;
    }
    whole = annokit_exp(y * annokit_log(fabs(x)));
    return x < 0.0 && !isinf(y) && fmod(y, 2.0) != 0.0 ? -whole : whole;
}

/* sin(x) and cos(x). */
static void sin_cos(double x, double *sine, double *cosine) {
    double n, hi, lo, rest, z, s, c;
    int quarter;
    if (isnan(x) || isinf(x)) {
        *sine = *cosine = (double)NAN;
        return;
    }
    if (fabs(x) > 1e6) {
        x = fmod(x, 2.0 * kPi);
    }
    n = floor(x / (0.5 * kPi) + 0.5);
    rest = n * kHalfPiLo;
    hi = x - n * kHalfPiHi;
    lo = hi;
    hi = lo - rest;
    lo = (lo - hi) - rest; /* hi + lo: x less n quarter turns */
    z = hi * hi;
    s = 8.33333333332248946124e-03 +
        z * (-1.98412698298579493134e-04 +
             z * (2.75573137070700676789e-06 +
                  z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)));
    s = hi - ((z * (0.5 * lo - z * hi * s) - lo) - z * hi * -1.66666666666666324348e-01);
    c = z * (4.16666666666666019037e-02 +
             z * (-1.38888888888741095749e-03 +
                  z * (2.48015872894767294178e-05 +
                       z * (-2.75573143513906633035e-07 +
                            z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11)))));
    rest = 0.5 * z;
    hi = hi * lo;
    lo = 1.0 - rest;
    c = lo + (((1.0 - lo) - rest) + (z * c - hi));
    quarter = (int)(n - 4.0 * floor(n / 4.0));
    *sine = quarter == 0 ? s : quarter == 1 ? c : quarter == 2 ? -s : -c;
    *cosine = quarter == 0 ? c : quarter == 1 ? -s : quarter == 2 ? -c : s;
}

double annokit_sin(double x) {
    double s, c;
    if (x == 0.0) {
        return x; /* -0 stays */
    }
    sin_cos(x, &s, &c);
    return s;
}

double annokit_cos(double x) {
    double s, c;
    sin_cos(x, &s, &c);
    return c;
}

double annokit_tan(double x) {
    double s, c;
    if (x == 0.0) {
        return x;
    }
    sin_cos(x, &s, &c);
    return s / c;
}

/* The angle whose tangent is x, for x >= 0. */
static double positive_atan(double x) {
    static const double kHi[] = {4.63647609000806093515e-01, 7.85398163397448278999e-01,
                                 9.82793723247329054082e-01, 1.57079632679489655800e+00};
    static const double kLo[] = {2.26987774529616870924e-17, 3.06161699786838301793e-17,
                                 1.39033110312309984516e-17, 6.12323399573676603587e-17};
    int part = -1;
    double z, w, sum;
    if (x >= 7.3786976294838206464e19) { /* 2^66 */
        return kHi[3];
    }
    if (x >= 2.4375) {
        part = 3;
        x = -1.0 / x;
    } else if (x >= 1.1875) {
        part = 2;
        x = (x - 1.5) / (1.0 + 1.5 * x);
    } else if (x >= 0.6875) {
        part = 1;
        x = (x - 1.0) / (x + 1.0);
    } else if (x >= 0.4375) {
        part = 0;
        x = (2.0 * x - 1.0) / (2.0 + x);
    }
    z = x * x;
    w = z * z;
    sum = z * (3.33333333333329318027e-01 +
               w * (1.42857142725034663711e-01 +
                    w * (9.09088713343650656196e-02 +
                         w * (6.66107313738753120669e-02 +
                              w * (4.97687799461593236017e-02 + w * 1.62858201153657823623e-02))))) +
          w * (-1.99999999998764832476e-01 +
               w * (-1.11111104054623557880e-01 +
                    w * (-7.69187620504482999495e-02 +
                         w * (-5.83357013379057348645e-02 + w * -3.65315727442169155270e-02))));
    return part < 0 ? x - x * sum : kHi[part] - ((x * sum - kLo[part]) - x);
}

double annokit_atan2(double y, double x) {
    double angle;
    if (isnan(x) || isnan(y)) {
        return (double)NAN;
    }
    if (y == 0.0) {
        angle = 0.0;
    } else if (isinf(x) && isinf(y)) {
        angle = 0.25 * kPi;
    } else if (x == 0.0 || isinf(y)) {
        angle = 0.5 * kPi;
    } else {
        angle = positive_atan(fabs(y / x));
    }
    if (signbit(x)) {
        angle = kPi - (angle - kPiLo);
    }
    return copysign(angle, y);
}

double annokit_asin(double x) {
    return fabs(x) <= 1.0 ? annokit_atan2(x, sqrt((1.0 - x) * (1.0 + x))) : (double)NAN;
}

double annokit_acos(double x) {
    return fabs(x) <= 1.0 ? annokit_atan2(sqrt((1.0 - x) * (1.0 + x)), x) : (double)NAN;
}
