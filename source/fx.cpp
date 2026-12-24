#include "fx.h"

#include <algorithm>
#include <cmath>

namespace fx {

static const float kPi = 3.14159265f;

u32 mix(u32 a, u32 b, float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    u32 out = 0;
    for (int s = 0; s < 32; s += 8) {
        int ca = (a >> s) & 0xFF, cb = (b >> s) & 0xFF;
        out |= (u32)(ca + (cb - ca) * t + 0.5f) << s;
    }
    return out;
}

static int segments(float r) { return r <= 3 ? 2 : r <= 8 ? 4 : 6; }

// Quarter circle around (cx, cy) from angle a0 (radians, y down), as a fan from the centre.
static void quarterFan(float cx, float cy, float r, float a0, float z, u32 c) {
    int n = segments(r);
    float px = cx + r * cosf(a0), py = cy + r * sinf(a0);
    for (int i = 1; i <= n; ++i) {
        float a = a0 + (kPi / 2) * i / n;
        float qx = cx + r * cosf(a), qy = cy + r * sinf(a);
        C2D_DrawTriangle(cx, cy, c, px, py, c, qx, qy, c, z);
        px = qx;
        py = qy;
    }
}

void roundRect(float x, float y, float z, float w, float h, float r, u32 color) {
    if (w <= 0 || h <= 0) return;
    r = std::min(r, std::min(w, h) / 2);
    if (r < 0.5f) {
        C2D_DrawRectSolid(x, y, z, w, h, color);
        return;
    }
    // Middle column full height, side columns between the corners: no overlaps
    // (translucent colours stay even).
    C2D_DrawRectSolid(x + r, y, z, w - 2 * r, h, color);
    if (h > 2 * r) {
        C2D_DrawRectSolid(x, y + r, z, r, h - 2 * r, color);
        C2D_DrawRectSolid(x + w - r, y + r, z, r, h - 2 * r, color);
    }
    quarterFan(x + r, y + r, r, kPi, z, color);              // top left
    quarterFan(x + w - r, y + r, r, kPi * 1.5f, z, color);   // top right
    quarterFan(x + w - r, y + h - r, r, 0, z, color);        // bottom right
    quarterFan(x + r, y + h - r, r, kPi / 2, z, color);      // bottom left
}

// The bit of a corner outside the arc: fan from the corner point (px, py) to the arc.
static void cornerMask(float px, float py, float cx, float cy, float r, float a0, float z, u32 c) {
    int n = segments(r);
    float ax = cx + r * cosf(a0), ay = cy + r * sinf(a0);
    for (int i = 1; i <= n; ++i) {
        float a = a0 + (kPi / 2) * i / n;
        float bx = cx + r * cosf(a), by = cy + r * sinf(a);
        C2D_DrawTriangle(px, py, c, ax, ay, c, bx, by, c, z);
        ax = bx;
        ay = by;
    }
}

void roundCorners(float x, float y, float z, float w, float h, float r, u32 bg) {
    r = std::min(r, std::min(w, h) / 2);
    if (r < 0.5f) return;
    cornerMask(x, y, x + r, y + r, r, kPi, z, bg);
    cornerMask(x + w, y, x + w - r, y + r, r, kPi * 1.5f, z, bg);
    cornerMask(x + w, y + h, x + w - r, y + h - r, r, 0, z, bg);
    cornerMask(x, y + h, x + r, y + h - r, r, kPi / 2, z, bg);
}

void glow(float x, float y, float z, float w, float h, float r, u32 color, float strength) {
    const int layers = 5;
    const float step = 2.2f;
    for (int i = layers; i >= 1; --i) {
        float g = i * step;
        int a = (int)(34 * strength * (1.0f - 0.12f * i));
        roundRect(x - g, y - g, z, w + 2 * g, h + 2 * g, r + g, alpha(color, a));
    }
}

// One rounded outline: the 4 sides as lines and each corner as a few short lines along the arc
static void ring(float x, float y, float z, float w, float h, float r, float t, u32 c) {
    r = std::max(0.0f, std::min(r, std::min(w, h) / 2));
    C2D_DrawLine(x + r, y, c, x + w - r, y, c, t, z);
    C2D_DrawLine(x + r, y + h, c, x + w - r, y + h, c, t, z);
    C2D_DrawLine(x, y + r, c, x, y + h - r, c, t, z);
    C2D_DrawLine(x + w, y + r, c, x + w, y + h - r, c, t, z);
    if (r <= 0) return;
    const float cx[4] = {x + r, x + w - r, x + w - r, x + r}, cy[4] = {y + r, y + r, y + h - r, y + h - r};
    const float start[4] = {kPi, kPi * 1.5f, 0, kPi / 2};  // top left, top right, bottom right, bottom left (y down)
    const int seg = 5;
    for (int k = 0; k < 4; ++k)
        for (int i = 0; i < seg; ++i) {
            float a = start[k] + (kPi / 2) * i / seg, b = start[k] + (kPi / 2) * (i + 1) / seg;
            C2D_DrawLine(cx[k] + r * cosf(a), cy[k] + r * sinf(a), c, cx[k] + r * cosf(b), cy[k] + r * sinf(b), c, t, z);
        }
}

void outline(float x, float y, float z, float w, float h, float r, float t, u32 color, float glow) {
    if (glow > 0)
        for (int i = 3; i >= 1; --i) {  // wider and fainter outward
            float g = i * 1.6f;
            ring(x - g, y - g, z, w + 2 * g, h + 2 * g, r + g, t + 1.2f * i, alpha(color, (int)(((color >> 24) & 0xFF) * glow * (0.42f - 0.1f * i))));
        }
    ring(x, y, z, w, h, r, t, color);
}

void spinner(float cx, float cy, float r, float z, u32 color) {
    const int dots = 8;
    float head = now() * 10.0f;  // dots per second
    for (int i = 0; i < dots; ++i) {
        float behind = fmodf(head - i + dots * 100, (float)dots);  // 0 = the leading dot
        float k = 1.0f - behind / dots;
        float a = 2 * kPi * i / dots - kPi / 2;
        C2D_DrawCircleSolid(cx + r * cosf(a), cy + r * sinf(a), z, r * (0.12f + 0.12f * k), alpha(color, (int)(40 + 215 * k * k)));
    }
}

u32 shimmer(u32 base, float x) {
    float t = 0.5f + 0.5f * sinf(now() * 3.5f - x * 0.025f);
    return mix(base, mix(base, 0xFFFFFFFF, 0.12f), t);
}

float easeOutBack(float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    const float c1 = 1.70158f, c3 = c1 + 1;
    float u = t - 1;
    return 1 + c3 * u * u * u + c1 * u * u;
}

float easeOutCubic(float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    float u = 1 - t;
    return 1 - u * u * u;
}

float now() {
    static u64 start = osGetTime();
    return (osGetTime() - start) / 1000.0f;
}

}  // namespace fx
