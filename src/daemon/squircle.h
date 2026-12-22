#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CF_CORNER_TOP_LEFT = 0,
    CF_CORNER_TOP_RIGHT = 1,
    CF_CORNER_BOTTOM_LEFT = 2,
    CF_CORNER_BOTTOM_RIGHT = 3,
} CfCornerPos;

/*
 * Renders one anti-aliased Cutefish corner mask into a premultiplied
 * ARGB8888 pixel buffer of size (px_size x px_size) representing a square
 * surface of logical size (logical_size x logical_size).
 *
 * Matches cutefish-compositor's shaders/rounded_clip.glsl and
 * render/rounded_shape.h verbatim:
 *   - continuous=true: cubic superellipse (|q.x|^3 + |q.y|^3 = 1)
 *     with corner extent r = clamp(radius * 1.5, 0, logical_size - 1)
 *   - continuous=false: circular arc (|q.x|^2 + |q.y|^2 = 1)
 *     with corner extent r = clamp(radius, 0, logical_size - 1)
 *   - tangentCoverage() analytic box-filter edge anti-aliasing.
 */
void cf_render_corner_mask(uint32_t *pixels,
                           int px_size,
                           int stride_px,
                           double logical_size,
                           double radius,
                           bool continuous,
                           CfCornerPos corner);
