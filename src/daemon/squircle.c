#include "squircle.h"

#include <math.h>
#include <stddef.h>

static inline double clamp_d(double v, double lo, double hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

/*
 * Exact port of tangentCoverage() from cutefish-compositor's rounded_clip.glsl.
 * signed_inside > 0 means inside the black corner mask; < 0 means inside the
 * visible rounded display area.
 */
static double tangent_coverage(double signed_inside, double nx, double ny, double pixel_size)
{
    double ex = fabs(nx) * (0.5 * pixel_size);
    double ey = fabs(ny) * (0.5 * pixel_size);
    double a = fmax(ex, ey);
    double b = fmin(ex, ey);

    if (a <= 0.0)
        return signed_inside > 0.0 ? 1.0 : 0.0;

    if (b < 0.001)
        return clamp_d(0.5 + signed_inside / (2.0 * a), 0.0, 1.0);

    double u = fabs(signed_inside);
    if (u >= a + b)
        return signed_inside > 0.0 ? 1.0 : 0.0;
    if (u <= a - b)
        return 0.5 + signed_inside / (2.0 * a);

    double w = a + b - u;
    double c = (w * w) / (8.0 * a * b);
    return signed_inside > 0.0 ? (1.0 - c) : c;
}

void cf_render_corner_mask(uint32_t *pixels,
                           int px_size,
                           int stride_px,
                           double logical_size,
                           double radius,
                           bool continuous,
                           CfCornerPos corner)
{
    if (!pixels || px_size <= 0 || logical_size <= 0.0)
        return;

    const double max_extent = fmax(logical_size - 1.0, 0.0);
    const double extent = continuous
        ? clamp_d(radius * 1.5, 0.0, max_extent)
        : clamp_d(radius, 0.0, max_extent);

    const double scale = (double)px_size / logical_size;
    const double inv_scale = 1.0 / scale; /* pixel size in logical units */

    const bool flip_x = (corner == CF_CORNER_TOP_RIGHT || corner == CF_CORNER_BOTTOM_RIGHT);
    const bool flip_y = (corner == CF_CORNER_BOTTOM_LEFT || corner == CF_CORNER_BOTTOM_RIGHT);

    for (int iy = 0; iy < px_size; ++iy) {
        uint32_t *row = pixels + (size_t)iy * (size_t)stride_px;
        const int py_idx = flip_y ? (px_size - 1 - iy) : iy;
        const double ly = ((double)py_idx + 0.5) * inv_scale;

        if (extent <= 0.0 || ly >= extent + inv_scale) {
            for (int ix = 0; ix < px_size; ++ix)
                row[ix] = 0u;
            continue;
        }

        const double dy = extent - ly;

        for (int ix = 0; ix < px_size; ++ix) {
            const int px_idx = flip_x ? (px_size - 1 - ix) : ix;
            const double lx = ((double)px_idx + 0.5) * inv_scale;

            if (lx >= extent + inv_scale) {
                row[ix] = 0u;
                continue;
            }

            const double dx = extent - lx;
            double cov;

            if (dx <= 0.0 || dy <= 0.0) {
                /* Along the straight edge meeting the superellipse / arc */
                const double edge_dist = fmax(-lx, -ly);
                if (edge_dist <= -inv_scale) {
                    cov = 0.0;
                } else {
                    const double nx = (-lx >= -ly) ? 1.0 : 0.0;
                    const double ny = (-lx >= -ly) ? 0.0 : 1.0;
                    cov = tangent_coverage(edge_dist, nx, ny, inv_scale);
                }
            } else {
                const double qx = dx / extent;
                const double qy = dy / extent;
                double dist;
                double nx;
                double ny;

                if (continuous) {
                    /* Cubic superellipse: |q.x|^3 + |q.y|^3 = 1 */
                    const double qx2 = qx * qx;
                    const double qy2 = qy * qy;
                    const double l = cbrt(qx2 * qx + qy2 * qy);
                    const double gx = qx2 / extent;
                    const double gy = qy2 / extent;
                    const double glen = hypot(gx, gy);
                    if (glen > 0.0) {
                        dist = (l - 1.0) * l * l / glen;
                        nx = gx / glen;
                        ny = gy / glen;
                    } else {
                        dist = 0.0;
                        nx = 0.7071067811865475;
                        ny = 0.7071067811865475;
                    }
                } else {
                    /* Circular arc: q.x^2 + q.y^2 = 1 */
                    const double l = hypot(qx, qy);
                    const double gx = qx / extent;
                    const double gy = qy / extent;
                    const double glen = hypot(gx, gy);
                    if (glen > 0.0) {
                        dist = (l - 1.0) * l / glen;
                        nx = gx / glen;
                        ny = gy / glen;
                    } else {
                        dist = 0.0;
                        nx = 0.7071067811865475;
                        ny = 0.7071067811865475;
                    }
                }

                cov = tangent_coverage(dist, nx, ny, inv_scale);
            }

            if (cov <= 0.0) {
                row[ix] = 0u;
            } else if (cov >= 1.0) {
                row[ix] = 0xFF000000u; /* Opaque black */
            } else {
                const uint32_t alpha = (uint32_t)llround(cov * 255.0);
                row[ix] = alpha << 24; /* Premultiplied black: R=G=B=0 */
            }
        }
    }
}
