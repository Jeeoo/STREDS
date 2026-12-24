#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <3ds.h>
/* Drawing helpers (rounded panels, soft glows, easing), for the keyboard. */
void draw_rrect(float x, float y, float w, float h, float r, u32 color);
void draw_glow(float x, float y, float radius, u8 r, u8 g, u8 b, u8 alpha);
float ease_to(float cur, float target, float speed, float dt);

#ifdef __cplusplus
}
#endif
