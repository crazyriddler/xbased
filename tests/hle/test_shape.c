/*
 * xbased HLE GPU — the shape of the picture a draw's projection is made for,
 * told from where its vertices land (hw/xbox/hle/pb/shape.h).
 */
#include "hle_test.h"

#include "hw/xbox/hle/pb/shape.h"

static uint32_t g_seed = 1;

static double rnd(double lo, double hi)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return lo + (hi - lo) * (g_seed >> 8) / 16777216.0;
}

/* m = a turn of each angle */
static void turn(double m[3][3], double a, double b, double c)
{
    const double ca = cos(a), sa = sin(a), cb = cos(b), sb = sin(b), cc = cos(c), sc = sin(c);
    const double r[3][3] = { { ca * cb, ca * sb * sc - sa * cc, ca * sb * cc + sa * sc },
                             { sa * cb, sa * sb * sc + ca * cc, sa * sb * cc - ca * sc },
                             { -sb, cb * sc, cb * cc } };
    memcpy(m, r, sizeof(r));
}

/* g for a view turned as m, its picture w x h pixels seen `half` (the tangent
 * of half its height) and `shape` wide, a mesh scaled s on each axis */
static void view(float g[3][3], double m[3][3], const double s[3], double half, double shape, double w, double h)
{
    for (int k = 0; k < 3; k++) {
        const double right = m[0][k] * s[k], up = m[1][k] * s[k], fwd = m[2][k] * s[k];
        g[0][k] = (float)(w / 2 * (right / (half * shape) + fwd));
        g[1][k] = (float)(h / 2 * (fwd - up / half));
        g[2][k] = (float)fwd;
    }
}

static void test_one_scale(void)
{
    for (int i = 0; i < 200; i++) {
        double m[3][3];
        float g[3][3];
        turn(m, rnd(0, 6.28), rnd(0, 6.28), rnd(0, 6.28));
        const double z = rnd(0.01, 100), s[3] = { z, z, z }, shape = i & 1 ? 16.0 / 9 : 4.0 / 3;
        bool scaled = false;
        view(g, m, s, rnd(0.2, 1.2), shape, 640, 480);
        HT_CHECK(fabs(hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled) - shape) < 0.01);
        HT_CHECK(!scaled);
    }
}

/* a mesh whose positions have a range of their own on each axis */
static void test_own_scales(void)
{
    unsigned told = 0;
    for (int i = 0; i < 400; i++) {
        double m[3][3];
        float g[3][3];
        turn(m, rnd(0, 6.28), rnd(0, 6.28), rnd(0, 6.28));
        const double s[3] = { rnd(0.5, 8), rnd(0.5, 8), rnd(0.5, 8) }, shape = i & 1 ? 16.0 / 9 : 4.0 / 3;
        bool scaled = false;
        view(g, m, s, rnd(0.2, 1.2), shape, 640, 480);
        const float a = hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled);
        HT_CHECK(a == 0.0f || fabs(a - shape) < 0.05);      /* never another shape */
        told += a != 0.0f;
    }
    HT_CHECK(told > 300);
}

static void test_says_nothing(void)
{
    double m[3][3];
    float g[3][3];
    bool scaled = false;
    /* flat on the screen: no depth in it */
    const float flat[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 0 } };
    HT_CHECK(hle_shape_of(flat, 320, 240, 640, 480, &scaled) == 0.0f);
    /* a level camera over a mesh stretched on one axis: no telling its scale */
    turn(m, 0, 0, 0);
    const double s[3] = { 3, 1, 1 }, one[3] = { 1, 1, 1 };
    view(g, m, s, 0.5, 4.0 / 3, 640, 480);
    scaled = true;
    HT_CHECK(hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled) == 0.0f);
    /* nor, in a title known to have such meshes, over one that isn't */
    view(g, m, one, 0.5, 4.0 / 3, 640, 480);
    HT_CHECK(hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled) == 0.0f);
    scaled = false;
    HT_CHECK(fabs(hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled) - 4.0 / 3) < 0.01);
    /* axes that lean on one another */
    turn(m, 0.4, 0.3, 0.2);
    view(g, m, one, 0.5, 4.0 / 3, 640, 480);
    for (int k = 0; k < 3; k++) {
        g[0][k] += 0.3f * (g[1][k] - 240 * g[2][k]);
    }
    HT_CHECK(hle_shape_of((const float (*)[3])g, 320, 240, 640, 480, &scaled) == 0.0f);
}

int main(void)
{
    HT_RUN(test_one_scale);
    HT_RUN(test_own_scales);
    HT_RUN(test_says_nothing);
    HT_DONE();
}
