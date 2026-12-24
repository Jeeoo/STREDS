#include "kbdraw.h"
#include <citro2d.h>
#include <math.h>

#define CORNER_SEGS 5

static void corner(float cx, float cy, float r, float a0, u32 c)
{
    /* quarter-circle fan, no overlap with the rectangles (so see-through panels stay even) */
    for (int i = 0; i < CORNER_SEGS; i++) {
        float t0 = a0 + (float)M_PI * 0.5f * i / CORNER_SEGS;
        float t1 = a0 + (float)M_PI * 0.5f * (i + 1) / CORNER_SEGS;
        C2D_DrawTriangle(cx, cy, c,
                         cx + cosf(t0) * r, cy + sinf(t0) * r, c,
                         cx + cosf(t1) * r, cy + sinf(t1) * r, c, 0.5f);
    }
}

void draw_rrect(float x, float y, float w, float h, float r, u32 c)
{
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    C2D_DrawRectSolid(x + r, y, 0.5f, w - 2 * r, h, c);
    C2D_DrawRectSolid(x, y + r, 0.5f, r, h - 2 * r, c);
    C2D_DrawRectSolid(x + w - r, y + r, 0.5f, r, h - 2 * r, c);
    corner(x + r,     y + r,     r, (float)M_PI,        c);
    corner(x + w - r, y + r,     r, (float)M_PI * 1.5f, c);
    corner(x + w - r, y + h - r, r, 0.0f,               c);
    corner(x + r,     y + h - r, r, (float)M_PI * 0.5f, c);
}

void draw_glow(float x, float y, float radius, u8 r, u8 g, u8 b, u8 alpha)
{
    /* rings that fade outward: bright centre, soft edge */
    for (int i = 5; i >= 1; i--) {
        float k = i / 5.0f;
        C2D_DrawCircleSolid(x, y, 0.5f, radius * k, C2D_Color32(r, g, b, (u8)(alpha * (1.0f - k) * 0.6f + alpha * 0.08f)));
    }
}

float ease_to(float cur, float target, float speed, float dt)
{
    float k = 1.0f - expf(-speed * dt);
    return cur + (target - cur) * k;
}
