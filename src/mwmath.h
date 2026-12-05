/* mwmath.h: the few math functions MicWatch needs, without libm.
 *
 * sin and cos use the fdlibm kernels (Sun Microsystems, freely
 * redistributable) after a Cody-Waite reduction, which is exact enough for
 * the arguments used here (|x| < 1e5). With MW_LIBC they map to libm.
 */
#ifndef MW_MATH_H
#define MW_MATH_H

#define MW_PI 3.14159265358979323846

#ifdef MW_LIBC
#include <math.h>
static double mw_sin(double x) { return sin(x); }
static double mw_cos(double x) { return cos(x); }
static double mw_sqrt(double x) { return sqrt(x); }
static double mw_floor(double x) { return floor(x); }
static double mw_log10(double x) { return log10(x); }
#else
static double mw_sqrt(double x)
{
    double r;
    if (!(x > 0)) return 0;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}
static double mw_floor(double x)
{
    if (x >= 9.2e18 || x <= -9.2e18 || x != x) return x;
    long i = (long)x;
    double d = (double)i;
    return d > x ? d - 1.0 : d;
}
static double mw_ksin(double x)
{
    const double S1 = -1.66666666666666324348e-01, S2 = 8.33333333332248946124e-03,
                 S3 = -1.98412698298579493134e-04, S4 = 2.75573137070700676789e-06,
                 S5 = -2.50507602534068634195e-08, S6 = 1.58969099521155010221e-10;
    double z = x * x, v = z * x, r = S2 + z * (S3 + z * (S4 + z * (S5 + z * S6)));
    return x + v * (S1 + z * r);
}
static double mw_kcos(double x)
{
    const double C1 = 4.16666666666666019037e-02, C2 = -1.38888888888741095749e-03,
                 C3 = 2.48015872894767294178e-05, C4 = -2.75573143513906633035e-07,
                 C5 = 2.08757232129817482790e-09, C6 = -1.13596475577881948265e-11;
    double z = x * x, r = z * (C1 + z * (C2 + z * (C3 + z * (C4 + z * (C5 + z * C6)))));
    double hz = 0.5 * z, w = 1.0 - hz;
    return w + (((1.0 - w) - hz) + z * r);
}
/* x = n * pi/2 + r with |r| <= pi/4 */
static double mw_reduce(double x, long *n)
{
    const double invpio2 = 6.36619772367581382433e-01, pio2_1 = 1.57079632673412561417e+00,
                 pio2_1t = 6.07710050650619224932e-11;
    double fn = x * invpio2;
    long k = (long)(fn + (fn >= 0 ? 0.5 : -0.5));
    *n = k;
    return (x - (double)k * pio2_1) - (double)k * pio2_1t;
}
static double mw_sin(double x)
{
    long n;
    double r = mw_reduce(x, &n);
    switch (n & 3) {
    case 0: return mw_ksin(r);
    case 1: return mw_kcos(r);
    case 2: return -mw_ksin(r);
    default: return -mw_kcos(r);
    }
}
static double mw_cos(double x)
{
    long n;
    double r = mw_reduce(x, &n);
    switch (n & 3) {
    case 0: return mw_kcos(r);
    case 1: return -mw_ksin(r);
    case 2: return -mw_kcos(r);
    default: return mw_ksin(r);
    }
}
/* log10 for x > 0: x = m * 2^e with m in [0.707, 1.414), ln m by the atanh series */
static double mw_log10(double x)
{
    if (!(x > 0)) return -1e300;
    union { double d; unsigned long u; } v = {x};
    long e = (long)((v.u >> 52) & 0x7ff) - 1023;
    if (e == -1023) return -308; /* denormal: far below anything shown */
    v.u = (v.u & 0x000fffffffffffffUL) | 0x3ff0000000000000UL;
    double m = v.d;
    if (m > 1.41421356237309504880) m *= 0.5, e++;
    double s = (m - 1) / (m + 1), s2 = s * s, t = s, sum = 0;
    for (int k = 1; k < 30; k += 2) {
        sum += t / k;
        t *= s2;
    }
    double ln = 2 * sum + (double)e * 0.69314718055994530942;
    return ln * 0.43429448190325182765;
}
#endif

static double mw_fabs(double x) { return x < 0 ? -x : x; }
static double mw_min(double a, double b) { return a < b ? a : b; }
static double mw_max(double a, double b) { return a > b ? a : b; }
static double mw_clamp(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }
/* Python's x % 1.0 for any sign */
static double mw_frac(double x) { return x - mw_floor(x); }

#endif
