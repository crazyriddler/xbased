/*
 * xbased HLE GPU — the shape, width over height, of the picture a draw's
 * projection is made for (pb/pbdraw.c shape_look).
 */
#ifndef HW_XBOX_HLE_PB_SHAPE_H
#define HW_XBOX_HLE_PB_SHAPE_H

#include <math.h>
#include <stdbool.h>

/* g: how a vertex's place on the target changes with the position the title
 * gives it: x * w, y * w (x and y in the target's pixels) and w, each over
 * that position's x, y and z. (cx, cy): where the view looks at on the target,
 * w x h: its size. 0: this draw doesn't tell.
 *
 * w's gradient is the view's forward. x * w's is its right, as many times as
 * long as the projection widens it, and cx times the forward; y * w's is its
 * up and cy times the forward. The three are at right angles, so what is left
 * of the first two without the forward gives the shape by their lengths, for
 * a mesh in one scale.
 *
 * Some titles keep a mesh's positions in a range of its own along each axis
 * (Mercenaries), which stretches the three. Then those same right angles give
 * the scale of each axis first, as d, one over its square: the forward is as
 * long as 1 and has no right nor up in it, three equations; that right and up
 * have none of each other is the proof. Not from a level camera, or one along
 * an axis, whose forward says nothing of some axis: *scaled, which tells that
 * a title has such meshes, keeps those from being taken for meshes in one
 * scale. */
static inline float hle_shape_of(const float g[3][3], double cx, double cy, double w, double h, bool *scaled)
{
#define HLE_SHAPE_DOT(a, b) (d[0] * g[a][0] * g[b][0] + d[1] * g[a][1] * g[b][1] + d[2] * g[a][2] * g[b][2])
    const double ww = (double)g[2][0] * g[2][0] + (double)g[2][1] * g[2][1] + (double)g[2][2] * g[2][2];
    if (!(ww > 0.0) || !isfinite(ww) || !(cx > 0.0) || !(cy > 0.0)) {
        return 0.0f;
    }
    double d[3] = { 1.0 / ww, 1.0 / ww, 1.0 / ww };
    for (int solved = 0; solved < 2; solved++) {
        const double xw = HLE_SHAPE_DOT(0, 2) - cx, yw = HLE_SHAPE_DOT(1, 2) - cy;
        const double x = HLE_SHAPE_DOT(0, 0) - cx * cx - 2.0 * cx * xw;     /* the right's length, squared */
        const double y = HLE_SHAPE_DOT(1, 1) - cy * cy - 2.0 * cy * yw;
        const double xy = HLE_SHAPE_DOT(0, 1) - cx * cy - cx * yw - cy * xw;
        const double most = 0.01;                                           /* of a right angle */
        if (x > 0.0 && y > 0.0 && isfinite(x) && isfinite(y) && fabs(xy) < most * sqrt(x * y) &&
            fabs(xw) < most * sqrt(x) && fabs(yw) < most * sqrt(y)) {
            const double lo = fmin(d[0], fmin(d[1], d[2])), hi = fmax(d[0], fmax(d[1], d[2]));
            *scaled |= hi > 1.2 * lo;       /* (less is a centre a few pixels off) */
            return solved || !*scaled ? (float)(sqrt(y / x) * w / h) : 0.0f;
        }
        if (solved) {
            break;
        }
        double m[3][4];
        for (int k = 0; k < 3; k++) {
            m[0][k] = (double)g[2][k] * g[2][k] / ww;
            m[1][k] = (double)g[0][k] * g[2][k] / (cx * ww);
            m[2][k] = (double)g[1][k] * g[2][k] / (cy * ww);
            m[k][3] = 1.0 / ww;
        }
        for (int c = 0; c < 3; c++) {
            int b = c;
            for (int r = c + 1; r < 3; r++) {
                b = fabs(m[r][c]) > fabs(m[b][c]) ? r : b;
            }
            if (!(fabs(m[b][c]) > 1e-3)) {
                return 0.0f;
            }
            for (int k = 0; k < 4; k++) {
                const double t = m[c][k];
                m[c][k] = m[b][k];
                m[b][k] = t;
            }
            for (int r = 0; r < 3; r++) {
                const double f = r == c ? 0.0 : m[r][c] / m[c][c];
                for (int k = c; k < 4; k++) {
                    m[r][k] -= f * m[c][k];
                }
            }
        }
        for (int k = 0; k < 3; k++) {
            d[k] = m[k][3] / m[k][k];
            if (!(d[k] > 0.0)) {
                return 0.0f;
            }
        }
    }
#undef HLE_SHAPE_DOT
    return 0.0f;
}

#endif
