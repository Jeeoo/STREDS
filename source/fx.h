// Small drawing helpers for the menus: rounded shapes, a glow, a spinner,
// shimmering placeholders and easing. All on top of citro2d.
#pragma once
#include <3ds.h>
#include <citro2d.h>

namespace fx {

// Colour with another alpha (citro2d colours are 0xAABBGGRR).
inline u32 alpha(u32 c, int a) { return (c & 0x00FFFFFF) | ((u32)(a < 0 ? 0 : a > 255 ? 255 : a) << 24); }
// Mix of two colours, t = 0 -> a, 1 -> b.
u32 mix(u32 a, u32 b, float t);

// Filled rectangle with round corners (radius r).
void roundRect(float x, float y, float z, float w, float h, float r, u32 color);
// Paints the four corners outside a radius-r rounding in `bg`, so a picture
// drawn at (x, y, w, h) gets round corners.
void roundCorners(float x, float y, float z, float w, float h, float r, u32 bg);
// Soft halo around a box (a few widening translucent round rects), strength 0..1.
void glow(float x, float y, float z, float w, float h, float r, u32 color, float strength);
// Rounded outline (no fill), thickness t; with glow > 0 a soft light spreads out from it (strength 0..1).
void outline(float x, float y, float z, float w, float h, float r, float t, u32 color, float glow = 0);
// Ring of dots turning (loading).
void spinner(float cx, float cy, float r, float z, u32 color);
// Placeholder colour that shimmers in a wave across the screen.
u32 shimmer(u32 base, float x);

// Moves `cur` towards `target` (per frame, k = 0..1); snaps when close.
inline float ease(float cur, float target, float k = 0.3f) {
    float d = target - cur;
    if (d > -0.01f && d < 0.01f) return target;
    return cur + d * k;
}
// 0..1 -> 0..1 with a small overshoot at the end.
float easeOutBack(float t);
float easeOutCubic(float t);

// Seconds since the app started (for animations).
float now();

}  // namespace fx
