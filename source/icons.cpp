#include "icons.h"

#include <3ds.h>
#include <citro2d.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "player.h"

namespace icons {

static const int kSize = 32;
static C3D_Tex s_tex[Count][2];
static bool s_ok[Count][2];
static u8 s_alpha[Count][2][kSize * kSize];  // the shapes (soft edges), kept to recolour (themes)

// ---- distance functions (pixels; negative inside) ----

static float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }

static float circle(float x, float y, float cx, float cy, float r) { return hypotf(x - cx, y - cy) - r; }

static float ring(float x, float y, float cx, float cy, float r, float t) { return fabsf(circle(x, y, cx, cy, r)) - t / 2; }

static float segment(float x, float y, float ax, float ay, float bx, float by, float t) {
    float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
    float h = clampf((pax * bax + pay * bay) / (bax * bax + bay * bay), 0, 1);
    return hypotf(pax - bax * h, pay - bay * h) - t / 2;
}

// Box centred at (cx, cy), half sizes hw, hh, corner radius r.
static float box(float x, float y, float cx, float cy, float hw, float hh, float r) {
    float qx = fabsf(x - cx) - hw + r, qy = fabsf(y - cy) - hh + r;
    return hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}

static float triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
    float e0x = bx - ax, e0y = by - ay, e1x = cx - bx, e1y = cy - by, e2x = ax - cx, e2y = ay - cy;
    float v0x = px - ax, v0y = py - ay, v1x = px - bx, v1y = py - by, v2x = px - cx, v2y = py - cy;
    float h0 = clampf((v0x * e0x + v0y * e0y) / (e0x * e0x + e0y * e0y), 0, 1);
    float h1 = clampf((v1x * e1x + v1y * e1y) / (e1x * e1x + e1y * e1y), 0, 1);
    float h2 = clampf((v2x * e2x + v2y * e2y) / (e2x * e2x + e2y * e2y), 0, 1);
    float q0x = v0x - e0x * h0, q0y = v0y - e0y * h0;
    float q1x = v1x - e1x * h1, q1y = v1y - e1y * h1;
    float q2x = v2x - e2x * h2, q2y = v2y - e2y * h2;
    float s = (e0x * e2y - e0y * e2x) > 0 ? 1.0f : -1.0f;
    float d0 = q0x * q0x + q0y * q0y, s0 = s * (v0x * e0y - v0y * e0x);
    float d1 = q1x * q1x + q1y * q1y, s1 = s * (v1x * e1y - v1y * e1x);
    float d2 = q2x * q2x + q2y * q2y, s2 = s * (v2x * e2y - v2y * e2x);
    float d = std::min(d0, std::min(d1, d2));
    float sg = std::min(s0, std::min(s1, s2));
    return -sqrtf(d) * (sg > 0 ? 1.0f : -1.0f);
}

// ---- the icons, on a 32 x 32 grid, centre (16, 16) ----

static const float T = 2.4f;  // line width

static float shape(int icon, bool on, float x, float y) {
    switch (icon) {
        case Board:
            if (on) {  // filled house with a door
                float d = std::min(triangle(x, y, 3.5f, 17, 16, 4.5f, 28.5f, 17), box(x, y, 16, 21, 7.5f, 6.5f, 1.5f));
                return std::max(d, -box(x, y, 16, 24.5f, 2.8f, 4.5f, 1.2f));
            } else {
                float d = segment(x, y, 4.5f, 16.5f, 16, 5.5f, T);
                d = std::min(d, segment(x, y, 16, 5.5f, 27.5f, 16.5f, T));
                d = std::min(d, segment(x, y, 8.5f, 14, 8.5f, 26.5f, T));
                d = std::min(d, segment(x, y, 23.5f, 14, 23.5f, 26.5f, T));
                return std::min(d, segment(x, y, 8.5f, 26.5f, 23.5f, 26.5f, T));
            }
        case Discover: {  // compass: ring and a diamond needle
            float d = ring(x, y, 16, 16, 12, T);
            float n = std::min(triangle(x, y, 22.6f, 9.4f, 18.1f, 18.1f, 13.9f, 13.9f),
                               triangle(x, y, 9.4f, 22.6f, 13.9f, 13.9f, 18.1f, 18.1f));
            return std::min(d, n);
        }
        case Library:  // stacked cards: a card and the edge of one behind it
            return std::min(fabsf(box(x, y, 16, 19.5f, 11, 7.5f, 3)) - T / 2, segment(x, y, 8.5f, 8, 23.5f, 8, T));
        case Offline: {  // download: an arrow down into a tray
            float d = segment(x, y, 16, 5, 16, 19, T);
            d = std::min(d, segment(x, y, 10, 13.5f, 16, 19.5f, T));
            d = std::min(d, segment(x, y, 22, 13.5f, 16, 19.5f, T));
            d = std::min(d, segment(x, y, 6, 21, 6, 26.5f, T));
            d = std::min(d, segment(x, y, 26, 21, 26, 26.5f, T));
            return std::min(d, segment(x, y, 6, 26.5f, 26, 26.5f, T));
        }
        case Search:  // magnifier: ring, handle to the bottom right
            return std::min(ring(x, y, 14, 14, 8.5f, T), segment(x, y, 20.5f, 20.5f, 26.5f, 26.5f, 3.2f));
        case YouTube: {  // a video player: a rounded screen with a play triangle in it (filled when lit)
            float play = triangle(x, y, 13, 11, 13, 21, 21.5f, 16);
            if (on) return std::max(box(x, y, 16, 16, 13, 9.5f, 4), -play);
            return std::min(fabsf(box(x, y, 16, 16, 13, 9.5f, 4)) - T / 2, play);
        }
        case Party: {  // two people side by side: heads and shoulders (filled when lit)
            float a = circle(x, y, 11, 11, 4.2f), b = circle(x, y, 21.5f, 10, 4.6f);
            float sa = box(x, y, 11, 23, 7, 5, 4.5f), sb = box(x, y, 21.5f, 22.5f, 7.5f, 5.5f, 5);
            float body = std::min(std::min(a, b), std::min(sa, sb));
            if (on) return body;
            return std::min(std::min(fabsf(a), fabsf(b)), std::min(fabsf(sa), fabsf(sb))) - T / 2;
        }
        case Settings: {  // gear: six wide teeth, a big hole
            float d = circle(x, y, 16, 16, 9.5f);
            for (int k = 0; k < 6; ++k) {
                float a = -1.5707963f + k * 1.0471976f;
                float dx = x - 16, dy = y - 16;
                float u = dx * cosf(a) + dy * sinf(a), v = -dx * sinf(a) + dy * cosf(a);
                d = std::min(d, box(u, v, 11, 0, 2.8f, 3.1f, 1.2f));
            }
            return std::max(d, -circle(x, y, 16, 16, 4.6f));
        }
        default:
            return 1e9f;
    }
}

static inline int tiledIndex(int x, int y, int texW) {  // as in poster.cpp: 8x8 tiles, top row first
    int tile = (y >> 3) * (texW >> 3) + (x >> 3);
    int m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    return tile * 64 + m;
}

bool init() {
    const u8 dim[3] = {0x9A, 0x96, 0xB8}, lit[3] = {0xA0, 0x84, 0xFF};  // kDim, kGlow in main.cpp
    bool all = true;
    for (int i = 0; i < Count; ++i) {
        for (int on = 0; on < 2; ++on) {
            C3D_Tex& t = s_tex[i][on];
            s_ok[i][on] = C3D_TexInit(&t, kSize, kSize, GPU_RGBA8);
            if (!s_ok[i][on]) {
                all = false;
                continue;
            }
            C3D_TexSetFilter(&t, GPU_LINEAR, GPU_LINEAR);
            C3D_TexSetWrap(&t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            u32* px = (u32*)t.data;
            const u8* c = on ? lit : dim;
            for (int y = 0; y < kSize; ++y)
                for (int x = 0; x < kSize; ++x) {
                    float d = shape(i, on, x + 0.5f, y + 0.5f);
                    int a = (int)(255 * clampf(0.5f - d, 0, 1));  // one pixel of soft edge
                    s_alpha[i][on][tiledIndex(x, y, kSize)] = (u8)a;
                    px[tiledIndex(x, y, kSize)] = ((u32)c[0] << 24) | ((u32)c[1] << 16) | ((u32)c[2] << 8) | (u32)a;
                }
            GSPGPU_FlushDataCache(t.data, kSize * kSize * 4);
        }
    }
    return all;
}

void setColors(unsigned int dim, unsigned int lit) {
    for (int i = 0; i < Count; ++i)
        for (int on = 0; on < 2; ++on) {
            if (!s_ok[i][on]) continue;
            u32 c = on ? lit : dim;  // (C2D_Color32: r low byte .. a high)
            u32 rgb = (c & 0xFF) << 24 | ((c >> 8) & 0xFF) << 16 | ((c >> 16) & 0xFF) << 8;
            u32* px = (u32*)s_tex[i][on].data;
            for (int k = 0; k < kSize * kSize; ++k) px[k] = rgb | s_alpha[i][on][k];
            GSPGPU_FlushDataCache(px, kSize * kSize * 4);
        }
}

void exit() {
    for (int i = 0; i < Count; ++i)
        for (int on = 0; on < 2; ++on)
            if (s_ok[i][on]) C3D_TexDelete(&s_tex[i][on]), s_ok[i][on] = false;
}

void draw(int icon, bool on, float x, float y, float depth) {
    if (icon < 0 || icon >= Count || !s_ok[icon][on ? 1 : 0]) return;
    Player::drawTexture(&s_tex[icon][on ? 1 : 0], kSize, kSize, 0, x, y, kSize, kSize, false, depth);
}

}  // namespace icons
