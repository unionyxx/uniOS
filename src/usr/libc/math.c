#include "math.h"

#include <errno.h>
#include <float.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Freestanding math for uniOS userspace. No libm is linked, so these are
// self-contained implementations: bit-level sqrt seeding plus Newton
// refinement, and range-reduced polynomial sin/cos. Accuracy targets UI and
// audio use, not numerical libraries.

double fabs(double x)
{
    return x < 0.0 ? -x : x;
}

float fabsf(float x)
{
    return x < 0.0f ? -x : x;
}

double fmod(double x, double y)
{
    if (x != x || y != y)
        return __builtin_nan("");
    if (y == 0.0 || !__builtin_isfinite(x)) {
        errno = EDOM;
        return __builtin_nan("");
    }
    if (!__builtin_isfinite(y))
        return x;
    double ax = x < 0.0 ? -x : x;
    double ay = y < 0.0 ? -y : y;
    // Reduce by subtracting the largest power-of-two multiple of |y| that fits,
    // which stays correct for arbitrarily large quotients (an int64 cast of the
    // quotient would be undefined once |x/y| >= 2^63).
    while (ax >= ay) {
        double m = ay;
        while (m * 2.0 <= ax)
            m *= 2.0;
        ax -= m;
    }
    return x < 0.0 ? -ax : ax;
}

float fmodf(float x, float y)
{
    return (float)fmod((double)x, (double)y);
}

double sqrt(double x)
{
    if (x != x)
        return x;
    if (x < 0.0) {
        errno = EDOM;
        return __builtin_nan("");
    }
    if (x == 0.0 || __builtin_isinf(x))
        return x;

    // Subnormals need a normal exponent for the bit-level seed. Scaling by
    // 2^54 and the answer by 2^-27 preserves the square-root relationship.
    const bool subnormal = x < DBL_MIN;
    const double scaled = subnormal ? x * 18014398509481984.0 : x;
    double guess;
    uint64_t bits;
    memcpy(&bits, &scaled, sizeof(bits));
    bits = (bits >> 1) + 0x1FF78265F0FD5D00ull;
    memcpy(&guess, &bits, sizeof(guess));
    if (!(guess > 0.0))
        guess = scaled;

    for (int i = 0; i < (subnormal ? 12 : 6); i++)
        guess = 0.5 * (guess + scaled / guess);
    return subnormal ? guess * 7.450580596923828125e-9 : guess;
}

float sqrtf(float x)
{
    if (x != x)
        return x;
    if (x < 0.0f) {
        errno = EDOM;
        return __builtin_nanf("");
    }
    if (x == 0.0f || __builtin_isinf(x))
        return x;
    const bool subnormal = x < FLT_MIN;
    const float scaled = subnormal ? x * 67108864.0f : x;
    float guess;
    uint32_t bits;
    memcpy(&bits, &scaled, sizeof(bits));
    bits = (bits >> 1) + 0x1FBC132Fu;
    memcpy(&guess, &bits, sizeof(guess));
    if (!(guess > 0.0f))
        guess = scaled;
    for (int i = 0; i < (subnormal ? 10 : 4); i++)
        guess = 0.5f * (guess + scaled / guess);
    return subnormal ? guess * 0.0001220703125f : guess;
}

static const double k_pi = 3.14159265358979323846;
static const double k_two_pi = 6.28318530717958647692;

// Reduce x into [-pi, pi] and evaluate the sine Taylor series.
static double sin_reduced(double x)
{
    double x2 = x * x;
    double term = x;
    double sum = x;
    for (int n = 1; n <= 12; n++) {
        term *= -x2 / ((double)(2 * n) * (double)(2 * n + 1));
        sum += term;
    }
    return sum;
}

double sin(double x)
{
    if (x != x)
        return x;
    x = fmod(x, k_two_pi);
    if (x > k_pi)
        x -= k_two_pi;
    else if (x < -k_pi)
        x += k_two_pi;
    return sin_reduced(x);
}

double cos(double x)
{
    return sin(x + k_pi * 0.5);
}

double tan(double x)
{
    double c = cos(x);
    if (c == 0.0)
        return 0.0;
    return sin(x) / c;
}

float sinf(float x)
{
    return (float)sin((double)x);
}

float cosf(float x)
{
    return (float)cos((double)x);
}

float tanf(float x)
{
    return (float)tan((double)x);
}
