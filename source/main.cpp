// STREDS: a 3DS app for movies, series and videos. Browses the catalogs of the addons you install and plays
// 360p-720p H.264 MP4/MKV, moflex and HLS sources (more through the optional PC helper).
#include <3ds.h>
#include "brand.h"
#include <citro2d.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <malloc.h>
#include <unistd.h>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "checker.h"
#include "fx.h"
#include "headtrack.h"
#include "icons.h"
#include "kb/kbsound.h"
#include "kb/keyboard.h"
#include "http.h"
#include "intro_t3x.h"  // brand/<build>/gfx/intro.t3s: the logo picture
#include "reactions_t3x.h"  // gfx/reactions.t3s: the watch party's reaction emoji
#include <dirent.h>
#include <sys/stat.h>
#include "player.h"
#include "pchelper.h"
#include "offline.h"
#include "party.h"
#include "hls.h"
#include "probe.h"
#include "youtube.h"
#include "ytapi.h"
#include "ytkeys.h"
#include "threads.h"
#include "poster.h"
#include "memwatch.h"
#include "applog.h"
#include "sound.h"
#include "storage.h"
#include "stremio.h"
#include "subtitles.h"

using namespace stremio;

// ---------------------------------------------------------------- rendering --

static C3D_RenderTarget* s_top;

// Screens are drawn at twice the size and shrunk 2x2 -> 1 when shown (smooth edges on every shape, line
// and letter). The 2D scene keeps screen-pixel coordinates.
static C3D_RenderTarget* makeScreen(gfxScreen_t screen, gfx3dSide_t side) {
    int w = 480, h = screen == GFX_TOP ? 800 : 640;
    C3D_RenderTarget* t = C3D_RenderTargetCreate(w, h, GPU_RB_RGB8, GPU_RB_DEPTH16);
    if (!t) return C2D_CreateScreenTarget(screen, side);  // out of VRAM: plain size
    C3D_RenderTargetSetOutput(t, screen, side,
                              GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                  GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                  GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_XY));
    return t;
}

// C2D_TargetClear's colour is laid out for RGBA8 buffers; an RGB8 buffer takes 0x00RRGGBB.
static void targetClear(C3D_RenderTarget* t, u32 c) {  // c: C2D_Color32
    if (t->frameBuf.colorFmt == GPU_RB_RGB8) {
        u32 r = c & 0xFF, g = (c >> 8) & 0xFF, b = (c >> 16) & 0xFF;
        C2D_Flush();
        C3D_RenderTargetClear(t, C3D_CLEAR_ALL, (r << 16) | (g << 8) | b, 0);
    } else {
        C2D_TargetClear(t, c);
    }
}

// 800px mode: the top screen's 800-across picture (the hardware's wide mode, 2D only) shown whole instead of shrunk
// to 400: the target is already drawn at twice the size, so only the final copy changes (halved down the screen's
// height only) and every drawing keeps its 400x240 coordinates. Not on an Old 2DS (one panel, no wide mode).
static bool wideSupported() {
    static int ok = -1;
    if (ok < 0) {
        u8 model = 0;
        ok = R_SUCCEEDED(cfguInit()) && R_SUCCEEDED(CFGU_GetSystemModel(&model)) ? model != CFG_MODEL_2DS : 0;
        cfguExit();
    }
    return ok == 1;
}
static void setWide(C3D_RenderTarget* top, bool on) {
    gfxSetWide(on);
    if (top->frameBuf.width != 480) return;  // a plain-size target (out of VRAM): drawn at 400, shown stretched
    C3D_RenderTargetSetOutput(top, GFX_TOP, GFX_LEFT,
                              GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                  GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
                                  GX_TRANSFER_SCALING(on ? GX_TRANSFER_SCALE_X : GX_TRANSFER_SCALE_XY));
}

// ---- the whole app turned (Settings > Screen orientation; the console held sideways, like a phone upright) ----
// s_rot: 0 as usual; 1 the console turned a quarter to the left (the top screen on the left: each screen's right
// edge is now its top); 3 turned to the right (the top screen on the right); 2 upside down (the hinge at the
// bottom: each screen turned half round, the layout as usual). Each screen then has a turned
// coordinate space, s_W x s_H (top 240 x 400, bottom 240 x 320), made with citro2d's view transform (no extra
// copy of the picture). The D-pad, the sticks and touches are turned to match (turnKeys, readStick,
// applog::setTouchTurn). The keyboard stays as it is (drawn and touched unturned).
static int s_rot = 0;
static float s_W = 400, s_H = 240;  // the screen being drawn, as seen
static bool portrait() { return s_rot == 1 || s_rot == 3; }
// The tab rail down the left of the top screen; turned, a tab bar along its bottom instead (as in phone apps).
static const float kRailW = 40, kTabBarH = 38;
static float railLeft() { return portrait() ? 0 : kRailW; }      // the top screen's room taken on the left
static float railBottom() { return portrait() ? kTabBarH : 0; }  // ... and at the bottom
// The page (the Board, the poster grids, YouTube's lists) goes on from the top screen to the bottom one, as if the
// bottom screen sat right under it: in landscape 240 down and 40 in (it is 80 narrower); turned, 400 down (the same
// width). Settings > "Bottom screen" can show the picked title's details there instead (turned only; YouTube both).
static bool s_bottomInfo = false;
static bool pageOnBottom() { return !portrait() || !s_bottomInfo; }
// Turned, the screens sit side by side: the page goes on sideways, its rows in line (the bottom screen's top edge
// is 40 below the top screen's, as the console is built). Turned left (1) the bottom screen is on the right;
// turned right (3) it is on the left, so the page starts there and the top screen shows its second half.
// Not turned: the bottom screen is 240 below and 40 in.
static float bottomPageY() { return portrait() ? 40.0f : 240.0f; }
static float bottomPageX() { return portrait() ? (s_rot == 3 ? 0.0f : 240.0f) : 40.0f; }
static float topPageX() { return portrait() && pageOnBottom() && s_rot == 3 ? 240.0f : 0.0f; }
static float pageSpanW() { return portrait() ? (pageOnBottom() ? 480.0f : 240.0f) : 400.0f; }  // the page's width in view
static bool s_bottomPass = false;  // drawing the page's part on the bottom screen
static float bottomScreenW() { return portrait() ? 240.0f : 320.0f; }

struct App;
// ---- what the cursor can click on the top screen (which takes no touches) ----
// Each part drawn there that can be picked says where it is (as the turned top screen is seen) and what a click on
// it does: act returns true when A should then be pressed as well (the row or chip picked first, A as usual).
// Taken afresh each frame; the last one added is on top.
struct TopHit {
    float x, y, w, h;
    std::function<bool(App&)> act;
    bool button = true;  // acts when A is let go over it; false: part of a page that a held A drags (YouTube's rows)
};
static std::vector<TopHit> s_topHits;
static C3D_RenderTarget* s_sceneTarget = nullptr;  // where sceneBegin draws now
static bool listRowClick(App& a, size_t idx);  // (a list's row on the top screen: picked, then A)
static void topHit(float x, float y, float w, float h, std::function<bool(App&)> act, bool button = true) {
    if (s_sceneTarget != s_top || w <= 0 || h <= 0) return;  // (only what's drawn on the top screen)
    s_topHits.push_back(TopHit{x, y, w, h, std::move(act), button});
}

static void sceneBegin(C3D_RenderTarget* t, bool unturned = false) {
    s_sceneTarget = t;
    C2D_SceneBegin(t);
    if (t->frameBuf.width == 480) C2D_SceneSize(240, t->frameBuf.height / 2, t->linked);
    const bool top = t->frameBuf.height >= 800 || t->frameBuf.height == 400;
    const float pw = top ? 400.0f : 320.0f;
    const int rot = unturned ? 0 : s_rot;
    C2D_ViewReset();
    if (rot == 1) {  // a point (x, y) as seen is at (pw - y, x) on the screen
        C2D_ViewTranslate(pw, 0);
        C2D_ViewRotate((float)M_PI_2);
    } else if (rot == 3) {  // ... at (y, 240 - x)
        C2D_ViewTranslate(0, 240);
        C2D_ViewRotate(-(float)M_PI_2);
    } else if (rot == 2) {  // ... at (pw - x, 240 - y)
        C2D_ViewTranslate(pw, 240);
        C2D_ViewRotate((float)M_PI);
    }
    const bool tall = rot == 1 || rot == 3;
    s_W = tall ? 240.0f : pw;
    s_H = tall ? pw : 240.0f;
    PosterCache::setScreenWidth(pw);  // (the face-tilted posters: unturned only)
}

// The D-pad's, Circle Pad's and C-stick's directions as seen on the turned screens.
static u32 turnKeys(u32 k) {
    if (!s_rot) return k;
    auto turn = [&k](u32 up, u32 down, u32 left, u32 right) {
        u32 u = k & up, d = k & down, l = k & left, r = k & right;
        k &= ~(up | down | left | right);
        if (s_rot == 1) {  // turned left: the right button points up
            if (r) k |= up;
            if (d) k |= right;
            if (l) k |= down;
            if (u) k |= left;
        } else if (s_rot == 2) {  // upside down: each button points the other way
            if (u) k |= down;
            if (d) k |= up;
            if (l) k |= right;
            if (r) k |= left;
        } else {  // turned right: the left button points up
            if (l) k |= up;
            if (u) k |= right;
            if (r) k |= down;
            if (d) k |= left;
        }
    };
    turn(KEY_DUP, KEY_DDOWN, KEY_DLEFT, KEY_DRIGHT);
    turn(KEY_CPAD_UP, KEY_CPAD_DOWN, KEY_CPAD_LEFT, KEY_CPAD_RIGHT);
    turn(KEY_CSTICK_UP, KEY_CSTICK_DOWN, KEY_CSTICK_LEFT, KEY_CSTICK_RIGHT);
    return k;
}

static void turnStick(circlePosition& c) {
    s16 x = c.dx, y = c.dy;  // (dy > 0: up)
    if (s_rot == 1) c.dx = -y, c.dy = x;
    else if (s_rot == 3) c.dx = y, c.dy = -x;
    else if (s_rot == 2) c.dx = -x, c.dy = -y;
}
// A stick set to the cursor or to nothing (Settings > Navigation) reads as centred everywhere else.
static bool s_circleScrolls = true, s_cstickScrolls = true;
// The sticks' calibration (Settings > Navigation > Calibrate the sticks): centre x, y, reach left, right, down, up
// as read; reach right <= left = none. Readings are put back on the full scale (+-156) from it.
static int s_cal[2][6] = {{0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0}};
static void calibrate(circlePosition& c, const int* k) {
    if (k[3] <= k[2] || k[5] <= k[4]) return;
    auto one = [](int v, int mid, int lo, int hi) {
        float d = (float)(v - mid);
        float r = d > 0 ? d * 156.0f / std::max(1, hi - mid) : d * 156.0f / std::max(1, mid - lo);
        if (fabsf(r) < 6) r = 0;  // (rest: nothing)
        return (s16)std::max(-156.0f, std::min(156.0f, r));
    };
    c.dx = one(c.dx, k[0], k[2], k[3]);
    c.dy = one(c.dy, k[1], k[4], k[5]);
}
static void stickRead(int which, circlePosition& c) {  // calibrated, not turned
    if (which == 0) hidCircleRead(&c);
    else hidCstickRead(&c);
    calibrate(c, s_cal[which]);
}
static void readCircle(circlePosition& c) {
    stickRead(0, c);
    turnStick(c);
    if (!s_circleScrolls) c.dx = c.dy = 0;
}
static void readCstick(circlePosition& c) {
    stickRead(1, c);
    turnStick(c);
    if (!s_cstickScrolls) c.dx = c.dy = 0;
}

// Text size (Settings): every text helper multiplies by it.
static float s_fontScale = 1;
static const float kFontScales[3] = {0.9f, 1.0f, 1.1f};
static const char* kFontNames[3] = {"Small", "Normal", "Large"};
static const char* const kPosterSizeNames[3] = {"Small", "Normal", "Large"};
static C3D_RenderTarget* s_topRight;  // right eye (stereo 3D menus)
// Stereo depth while drawing the top screen: -slider for the left eye, +slider for the right, 0 flat.
static float s_par = 0;
static bool s_stereoNow = false;  // this frame is drawn for both eyes (s_topRight too)
static bool s_want3d = false;     // the 2D-to-3D setting is on and the helper can do it
static bool s_shared3d = false;   // a party guest on the host's helper stream: it is in 3D (the host's setting)
// Watch party: the host's helper video as soon as it's ready (set on the job thread, so guests start with the host,
// not after it), a guest waiting for the host's pick, a guest's own source, the host's "only me".
static LightLock s_shareLock;
static bool s_shareLockInit = false;
static std::string s_shareReadyId, s_shareReadyFmt;
static void shareSet(const std::string& id, const std::string& fmt) {
    if (!s_shareLockInit) return;
    LightLock_Lock(&s_shareLock);
    s_shareReadyId = id, s_shareReadyFmt = fmt;
    LightLock_Unlock(&s_shareLock);
}
static void shareGet(std::string& id, std::string& fmt) {
    if (!s_shareLockInit) return;
    LightLock_Lock(&s_shareLock);
    id = s_shareReadyId, fmt = s_shareReadyFmt;
    LightLock_Unlock(&s_shareLock);
}
static bool s_partyAwaitHost = false;  // guest: the host is picking the source for everyone on this PC helper
static bool s_partyOwnSource = false;  // guest: picked its own source for this video (player options)
static int s_partySplitReq = 0;        // player options: 1 = pick my own source, 2 = back to the host's stream
static bool s_partyGuestNow = false;   // (for the options: a party guest is watching)
static std::string s_partySoloVideo;   // host: "Only me": not sent to the party
static bool s_to3dVertical = false;  // ... for vertical videos too (Settings; off: they stay 2D)
static volatile bool s_helperVertical = false;  // the video through the helper is taller than wide
// 3D asked of the helper for this video: vertical ones stay 2D unless the setting says (the helper's 3D fits each
// eye to 400x240: a vertical picture came out squashed, and picture size couldn't change it).
static bool use3d() { return s_want3d && (!s_helperVertical || s_to3dVertical); }
static const float kParIn = 2, kParOut = 5;  // pixels per eye at full slider: posters behind, the picked one out
static float par(bool picked) { return picked ? -s_par * kParOut : s_par * kParIn; }
static C3D_RenderTarget* s_bottom;
static C2D_TextBuf s_buf;
static PosterCache s_posters;
static Player s_player;
static SourceChecker s_checker;

// (the theme's colours: Settings > Themes changes them, see "themes")
static u32 kBg = C2D_Color32(0x16, 0x13, 0x2b, 0xFF);
static u32 kBar = C2D_Color32(0x7b, 0x5b, 0xf5, 0xFF);
static u32 kSel = C2D_Color32(0x3a, 0x30, 0x70, 0xFF);
static u32 kText = C2D_Color32(0xEE, 0xEE, 0xF5, 0xFF);
static u32 kDim = C2D_Color32(0x9A, 0x96, 0xB8, 0xFF);
static u32 kOff = C2D_Color32(0x5C, 0x59, 0x70, 0xFF);  // a row that can't be used now
static u32 kGood = C2D_Color32(0x8C, 0xE9, 0x9A, 0xFF);
static const u32 kShade = C2D_Color32(0x00, 0x00, 0x00, 0xB0);
static const u32 kBlack = C2D_Color32(0x00, 0x00, 0x00, 0xFF);

struct App;
static bool partyGateWaiting();              // host: a new video held until everyone has loaded it
static std::string partyGateText();
static bool partyAllReady();
static bool partySyncing();                  // guest: waiting ahead of the host's time to play with it
static bool partyStrip(float y);             // the loading / ready / syncing band on the bottom screen
static void partyDrawNotice();               // host: "new suggestion" over the video
static void partyVideoFinished(App& app);    // host: the next in the party's queue
static void s_pty_openGate();
static bool partySuggestRow(const App& app); // guest: the source list offers "Suggest this"
static void partySuggestCurrent(App& app);
static bool s_chatFull = false, s_chatBlack = false;  // (the party's chat: full / on the black screen; see PartyUi)
static bool s_kbDrawn = false;  // a page drew the keyboard this frame (else it goes over the bottom screen at the end)

static void text(const std::string& s, float x, float y, float scale, u32 color, float wrap = 0) {
    scale *= s_fontScale;
    C2D_Text t;
    C2D_TextParse(&t, s_buf, s.c_str());
    C2D_TextOptimize(&t);
    if (wrap > 0) C2D_DrawText(&t, C2D_WithColor | C2D_WordWrap, x, y, 0.5f, scale, scale, color, wrap);
    else C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, scale, scale, color);
}

static void textCentered(const std::string& s, float cx, float y, float scale, u32 color, float z = 0.5f) {
    scale *= s_fontScale;
    C2D_Text t;
    C2D_TextParse(&t, s_buf, s.c_str());
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | C2D_AlignCenter, cx, y, z, scale, scale, color);
}

// Text at a chosen depth (over boxes that sit above 0.5).
static void textZ(const std::string& s, float x, float y, float scale, u32 color, float z, float wrap = 0) {
    scale *= s_fontScale;
    C2D_Text t;
    C2D_TextParse(&t, s_buf, s.c_str());
    C2D_TextOptimize(&t);
    if (wrap > 0) C2D_DrawText(&t, C2D_WithColor | C2D_WordWrap, x, y, z, scale, scale, color, wrap);
    else C2D_DrawText(&t, C2D_WithColor, x, y, z, scale, scale, color);
}

// Button prompts: "[A]" "[B]" "[X]" "[Y]" "[L]" "[R]" in hint text become the system font's own button
// glyphs (the ones the 3DS menus use), tinted in soft New 3DS colours. Lines split at '\n'.
static const u32 kBtnA = C2D_Color32(0xE0, 0x5A, 0x5A, 0xFF), kBtnB = C2D_Color32(0xE3, 0xB4, 0x3C, 0xFF),
                 kBtnX = C2D_Color32(0x55, 0x92, 0xE0, 0xFF), kBtnY = C2D_Color32(0x4F, 0xB8, 0x6A, 0xFF);

static bool s_hintMeasure = false;  // hint() only measures

static float hint(const std::string& s, float x, float y, float scale, u32 color, float z = 0.5f) {
    scale *= s_fontScale;
    float cx = x;
    std::string run;
    auto draw = [&](const std::string& str, u32 col, float sc) {
        C2D_Text t;
        C2D_TextParse(&t, s_buf, str.c_str());
        C2D_TextOptimize(&t);
        float w, h;
        C2D_TextGetDimensions(&t, sc, sc, &w, &h);
        if (!s_hintMeasure) C2D_DrawText(&t, C2D_WithColor, cx, y + (scale - sc) * 15, z, sc, sc, col);
        cx += w;
    };
    auto flush = [&] {
        if (!run.empty()) draw(run, color, scale);
        run.clear();
    };
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '\n') {
            flush();
            cx = x;
            y += 30 * scale;
            ++i;
            continue;
        }
        char c = i + 2 < s.size() && s[i] == '[' && s[i + 2] == ']' ? s[i + 1] : 0;
        const char* glyph = c == 'A' ? "\xEE\x80\x80" : c == 'B' ? "\xEE\x80\x81" : c == 'X' ? "\xEE\x80\x82"
                          : c == 'Y' ? "\xEE\x80\x83" : c == 'L' ? "\xEE\x80\x84" : c == 'R' ? "\xEE\x80\x85" : nullptr;
        if (glyph) {
            flush();
            u32 col = c == 'A' ? kBtnA : c == 'B' ? kBtnB : c == 'X' ? kBtnX : c == 'Y' ? kBtnY : kText;
            if (c == 'L' || c == 'R') {
                draw(glyph, col, scale * 1.1f);
            } else {  // A B X Y as the real buttons: dark grey, a thick coloured ring, the letter in its colour
                const float sc = scale * 1.1f;
                C2D_Text t;
                C2D_TextParse(&t, s_buf, glyph);
                C2D_TextOptimize(&t);
                float w, h;
                C2D_TextGetDimensions(&t, sc, sc, &w, &h);
                if (!s_hintMeasure) {
                    const float big = 1.2f;  // a bit larger than the glyph was
                    const float r = w * 0.47f * big, ccx = cx + w * big / 2, ccy = y + (scale - sc) * 15 + h * 0.5f;
                    const float ring = std::max(1.4f, r * 0.2f);
                    C2D_DrawCircleSolid(ccx, ccy, z, r, col);
                    C2D_DrawCircleSolid(ccx, ccy, z + 0.0005f, r - ring, C2D_Color32(0x3A, 0x3A, 0x40, 0xFF));
                    const char letter[2] = {c, 0};
                    C2D_Text lt;
                    C2D_TextParse(&lt, s_buf, letter);
                    C2D_TextOptimize(&lt);
                    const float ls = sc * 0.62f * big;
                    float lw, lh;
                    C2D_TextGetDimensions(&lt, ls, ls, &lw, &lh);
                    // a little bolder: the letter twice, a quarter of a pixel either side
                    for (float ox : {-0.25f, 0.25f})
                        C2D_DrawText(&lt, C2D_WithColor, ccx - lw / 2 + ox, ccy - lh / 2, z + 0.001f, ls, ls, col);
                }
                cx += w * 1.2f;
            }
            cx += 2;
            i += 3;
            continue;
        }
        run += s[i++];
    }
    flush();
    return cx - x;
}

// hint() ending at x (right-aligned).
static void hintRight(const std::string& s, float right, float y, float scale, u32 color, float z = 0.5f) {
    s_hintMeasure = true;
    float w = hint(s, 0, y, scale, color, z);
    s_hintMeasure = false;
    hint(s, right - w, y, scale, color, z);
}

// hint() at the bottom of a screen, broken into lines (at double spaces) when it's wider than the screen (turned,
// narrow); the last line at y. Returns the first line's y.
static float hintFit(const std::string& s, float x, float y, float scale, u32 color, float z = 0.5f) {
    const float room = s_W - x - 4;
    s_hintMeasure = true;
    float w = hint(s, 0, 0, scale, color, z);
    s_hintMeasure = false;
    if (w <= room || s.find('\n') != std::string::npos) {
        int lines = 1 + (int)std::count(s.begin(), s.end(), '\n');
        float top = y - (lines - 1) * 30 * scale * s_fontScale;
        hint(s, x, top, scale, color, z);
        return top;
    }
    std::vector<std::string> parts;  // pieces between double spaces
    for (size_t i = 0; i <= s.size();) {
        size_t e = s.find("  ", i);
        if (e == std::string::npos) e = s.size();
        if (e > i) parts.push_back(s.substr(i, e - i));
        i = e + 2;
    }
    std::string out, line;
    for (const std::string& p : parts) {
        std::string next = line.empty() ? p : line + "  " + p;
        s_hintMeasure = true;
        float nw = hint(next, 0, 0, scale, color, z);
        s_hintMeasure = false;
        if (nw > room && !line.empty()) {
            out += (out.empty() ? "" : "\n") + line;
            line = p;
        } else {
            line = next;
        }
    }
    if (!line.empty()) out += (out.empty() ? "" : "\n") + line;
    int lines = 1 + (int)std::count(out.begin(), out.end(), '\n');
    float top = y - (lines - 1) * 30 * scale * s_fontScale;
    hint(out, x, top, scale, color, z);
    return top;
}

static std::string clip(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t cut = max - 3;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;  // keep UTF-8 intact
    return s.substr(0, cut) + "...";
}

static std::string clockText(double s) {
    if (s < 0 || std::isnan(s)) s = 0;
    int t = (int)s;
    char buf[32];
    if (t >= 3600) snprintf(buf, sizeof buf, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(buf, sizeof buf, "%d:%02d", t / 60, t % 60);
    return buf;
}

// Row reference values besides item/episode indices.
static const int kRowInfo = -1;
static const int kRowMore = -2;

struct Screen {
    std::string title;
    std::vector<std::string> rows;
    std::vector<std::string> details;  // bottom-screen text per row
    std::vector<std::string> posters;  // poster URL per row ("" = none)
    std::vector<int> refs;             // what each row stands for (index, kRowInfo, kRowMore)
    std::vector<bool> good;            // row confirmed playable (drawn green)
    std::vector<bool> off;             // row can't be used now (drawn gray), e.g. a source that needs the PC helper
    std::string footer;                // bottom-screen header line
    std::string hint;                  // controls line
    size_t cursor = 0;
    bool grid = false;                 // poster grid instead of a text list

    void add(const std::string& row, const std::string& detail, int ref, const std::string& poster = "", bool ok = false) {
        rows.push_back(row);
        details.push_back(detail);
        refs.push_back(ref);
        posters.push_back(poster);
        good.push_back(ok);
        off.push_back(false);
    }
    int ref() const { return cursor < refs.size() ? refs[cursor] : kRowInfo; }
};

static int kRowsVisible = 12;  // (relayout: more when turned)
// Poster grid on the top screen (like Stremio's): 5 x 2 posters with titles.
// Canvas coordinates of the page (see "the page"): 4 columns that fit both screens.
// Big posters (2:3): about three and a half fit across a screen.
static int kGridCols = 3, kGridRows = 3;  // (relayout: 2 columns when turned)
static float kGridX = 56;
static float kCellW = 96;  // (relayout: wider turned)
static const float kCellH = 146, kGridY = 28, kPosterW = 82, kPosterH = 123;

// ------------------------------------------------------------ background jobs --
// Network work runs on a thread; the UI keeps drawing and shows a spinner.
// `work` runs on the job thread and must not touch App; `finish` runs on the
// main thread afterwards (canceled = the user pressed B meanwhile).

struct Job {
    Thread thread = nullptr;
    volatile bool done = false;
    std::string label;
    u64 started = 0;
    std::function<void()> work;
    std::function<void(bool canceled)> finish;
    std::function<void()> onCancel;           // main thread, when B cancels
    std::function<std::string()> detail;      // extra line on the banner
    bool quiet = false;                       // just the spinner: no box, words or timer (B still cancels)
    bool seekJob = false;                     // a jump in a PC helper stream: more jumps may be pressed meanwhile
};

static Job* s_job = nullptr;     // the one the user waits for (B cancels)
static Job* s_bgJob = nullptr;   // quiet background work (next page, subtitles)
static Job* s_addonJob = nullptr; // addon list refresh (never canceled by browsing)
static Job* s_boardJob = nullptr; // Board rows (first page of each catalog)
static Job* s_boardJob2 = nullptr; // ... a second one at once (New 3DS)
static Job* s_libJob = nullptr;   // account library: loading, adding/removing, progress
static Job* s_subJob = nullptr;   // the addons' subtitles for the video just started
static Job* s_ytJob = nullptr;    // the YouTube tab: a page loading, a like, a subscribe
static Job* s_ytTitleJob = nullptr; // Shorts from the feed (which sends no titles): their titles, a few at a time
static Job* s_ytChatJob = nullptr;  // a YouTube live's chat: the next messages
static Job* s_ytPreJob = nullptr;   // Shorts: the next one's links asked for ahead
static Job* s_ytShortJob = nullptr; // Shorts: a like
static Job* s_ytPollJob = nullptr; // the YouTube tab: asking whether the sign-in code was entered
static Job* s_skipJob = nullptr;  // the video playing: its intro and credits times (skip intro, next episode)
static Job* s_nextJob = nullptr;  // YouTube: the next video, asked for near the end
static Job* s_nextSrcJob = nullptr;  // the next episode's sources (askNextSources)
static Job* s_panelJob = nullptr; // the player's sheets: the YouTube video's page and recommended videos
static std::vector<Job*> s_canceled;

static void jobThread(void* arg) {
    Job* j = static_cast<Job*>(arg);
    j->work();
    j->done = true;
}

static bool startJob(Job*& slot, const std::string& label, std::function<void()> work, std::function<void(bool)> finish) {
    if (slot) return false;
    Job* j = new Job();
    j->label = label;
    j->started = osGetTime();
    j->work = std::move(work);
    j->finish = std::move(finish);
    j->thread = threadCreate(jobThread, j, 256 * 1024, 0x31, 0, false);
    if (!j->thread) {  // no thread available: run it here
        j->work();
        j->done = true;
    }
    slot = j;
    return true;
}

static bool runJob(const std::string& label, std::function<void()> work, std::function<void(bool)> finish) {
    return startJob(s_job, label, std::move(work), std::move(finish));
}

static bool runBackground(const std::string& label, std::function<void()> work, std::function<void(bool)> finish) {
    return startJob(s_bgJob, label, std::move(work), std::move(finish));
}

// quitting: a job whose thread hasn't ended within its share of this is left behind (the app's end stops it), never
// waited on forever (START froze the app at "ending a job" behind a canceled video that never ended)
static u64 s_quitDeadline = 0;
static bool s_jobLeftBehind = false;  // then the network stays up to the end (the thread may be inside it)

static void endJob(Job* j, bool canceled) {
    applog::step("ending a job (waits for its thread)");
    if (j->thread) {
        if (s_quitDeadline) {
            u64 now = osGetTime();
            u64 wait = s_quitDeadline > now ? s_quitDeadline - now : 0;
            // (anything but 0: a timeout, 0x09401BFE, isn't a failure to R_FAILED.)
            if (threadJoin(j->thread, std::max<u64>(wait, 200) * 1000000ULL) != 0) {
                applog::log("quitting: \"%s\" never ended (%u s) - left behind", j->label.c_str(),
                            (unsigned)((now - j->started) / 1000));
                s_jobLeftBehind = true;
                return;  // (its thread may still use it: not freed, no finish)
            }
        } else {
            threadJoin(j->thread, U64_MAX);
        }
        threadFree(j->thread);
    }
    // which job's finish, for the freeze watchman (a 3DS once froze here, after the PC helper stopped mid-stream)
    static char finishing[96];
    snprintf(finishing, sizeof finishing, "a job's finish (%s%s)", j->label.c_str(), canceled ? ", canceled" : "");
    applog::step(finishing);
    if (j->finish) j->finish(canceled);
    delete j;
}

static void pollJobs() {
    if (s_job && s_job->done) {
        Job* j = s_job;
        s_job = nullptr;
        endJob(j, false);
    }
    for (Job** slot : {&s_bgJob, &s_addonJob, &s_boardJob, &s_boardJob2, &s_libJob, &s_subJob, &s_ytJob, &s_ytPollJob, &s_ytPreJob, &s_ytShortJob, &s_ytTitleJob, &s_ytChatJob, &s_skipJob, &s_nextJob, &s_nextSrcJob, &s_panelJob}) {
        if (*slot && (*slot)->done) {
            Job* j = *slot;
            *slot = nullptr;
            endJob(j, false);
        }
    }
    for (size_t i = 0; i < s_canceled.size();) {
        if (s_canceled[i]->done) {
            endJob(s_canceled[i], true);
            s_canceled.erase(s_canceled.begin() + i);
        } else {
            ++i;
        }
    }
}

static void cancelJob() {
    if (!s_job) return;
    if (s_job->onCancel) s_job->onCancel();
    s_canceled.push_back(s_job);
    s_job = nullptr;
}

static void waitAllJobs() {
    s_quitDeadline = osGetTime() + 4000;  // (only called when quitting)
    cancelJob();  // (told to stop, as B does; ended with the canceled ones below)
    for (Job** slot : {&s_job, &s_bgJob, &s_addonJob, &s_boardJob, &s_boardJob2, &s_libJob, &s_subJob, &s_ytJob, &s_ytPollJob, &s_ytPreJob, &s_ytShortJob, &s_ytTitleJob, &s_ytChatJob, &s_skipJob, &s_nextJob, &s_nextSrcJob, &s_panelJob}) {
        if (*slot) {
            endJob(*slot, true);
            *slot = nullptr;
        }
    }
    for (Job* j : s_canceled) endJob(j, true);
    s_canceled.clear();
}

// ------------------------------------------------------------------- drawing --

// ---- looks: round frames, glow, animation ----

static u32 kGlow = C2D_Color32(0xa0, 0x84, 0xff, 0xFF);

// ---- themes: the app's colours (Settings > Themes) ----
// The palette every screen draws with. Built-in themes, and the user's own (Settings > Themes > New theme, saved in
// themes.json on the SD card); the one in use is Settings' "theme" (by name). Editing a theme changes these at once
// (the whole app shows it as you pick). Later: pictures of one's own in a theme (see IDEAS).
static u32 kBannerOn = C2D_Color32(0x45, 0x38, 0x85, 0xFF);  // the banner card's colour
static u32 kChipOn = C2D_Color32(0x55, 0x44, 0xaa, 0xFF);    // a header chip that is on (Library's sort, YouTube's part)
static u32 kBannerText = C2D_Color32(0xEE, 0xEE, 0xF5, 0xFF);  // the banner card's words
static u32 kIconOff = C2D_Color32(0x9A, 0x96, 0xB8, 0xFF);     // the tab icons
static u32 kIconOn = C2D_Color32(0xA0, 0x84, 0xFF, 0xFF);      // the picked tab's icon
static const int kThemeSlots = 13;
static const char* const kThemeSlotNames[kThemeSlots] = {"Background", "Accent",   "Highlight",        "Text",   "Faint text",
                                                         "Glow",       "Playable", "Can't be used now", "Banner", "Chip (on)",
                                                         "Banner text", "Icons",   "Icon (picked)"};
static const char* const kThemeSlotAbout[kThemeSlots] = {
    "Behind everything.", "Bars, the chip in focus, buttons.", "The picked row and empty frames.", "Most writing.",
    "Hints and second lines.", "The light around the picked poster.", "Marks for what can play.",
    "Rows that can't be used now.", "The Board's big card.", "A header chip that is on (sorting, YouTube's part).",
    "The words on the Board's big card (its name, year, description).", "The tab icons.", "The picked tab's icon."};
static const char* const kThemeKeys[kThemeSlots] = {"background", "accent", "highlight", "text", "faint",
                                                    "glow",       "good",   "off",       "banner", "chip",
                                                    "bannerText", "icons",  "iconPicked"};
static u32* const kThemeVars[kThemeSlots] = {&kBg, &kBar, &kSel, &kText, &kDim, &kGlow, &kGood, &kOff, &kBannerOn, &kChipOn,
                                             &kBannerText, &kIconOff, &kIconOn};
static const char* const kDefaultTheme = APP_NAME;

struct Theme {
    std::string name;
    u32 c[kThemeSlots];
    bool builtin = false;
};
static u32 rgbColor(u32 hex) { return C2D_Color32((hex >> 16) & 255, (hex >> 8) & 255, hex & 255, 0xFF); }
static u32 hexOfColor(u32 c) { return (c & 0xFF) << 16 | ((c >> 8) & 0xFF) << 8 | ((c >> 16) & 0xFF); }

static const std::vector<Theme>& builtinThemes() {
    static std::vector<Theme> t;
    if (!t.empty()) return t;
    struct Def {
        const char* name;
        u32 c[kThemeSlots];
    };
    static const Def defs[] = {
        {kDefaultTheme, {0x16132b, 0x7b5bf5, 0x3a3070, 0xeeeef5, 0x9a96b8, 0xa084ff, 0x8ce99a, 0x5c5970, 0x453885, 0x5544aa, 0xeeeef5, 0x9a96b8, 0xa084ff}},
        {"Midnight Blue", {0x0e1626, 0x3d7bf5, 0x1f3a66, 0xeef2f8, 0x8fa3c0, 0x6aa8ff, 0x8ce99a, 0x56606f, 0x23406e, 0x2f5aa8, 0xeef2f8, 0x8fa3c0, 0x6aa8ff}},
        {"Forest", {0x101c14, 0x3fae63, 0x24452f, 0xeef5ef, 0x98b5a0, 0x7ee39a, 0xddf08c, 0x5a6b5e, 0x2c5a3a, 0x3a7a4c, 0xeef5ef, 0x98b5a0, 0x7ee39a}},
        {"Sunset", {0x1f1210, 0xf0703c, 0x5a2a1e, 0xf8eee8, 0xc9a79a, 0xffa070, 0x8ce99a, 0x6f5a55, 0x7a3522, 0xa0482c, 0xf8eee8, 0xc9a79a, 0xffa070}},
        {"Mono", {0x121212, 0x8a8a8a, 0x333333, 0xf0f0f0, 0xa0a0a0, 0xcfcfcf, 0x8ce99a, 0x5a5a5a, 0x444444, 0x666666, 0xf0f0f0, 0xa0a0a0, 0xcfcfcf}},
    };
    for (const Def& d : defs) {
        Theme th;
        th.name = d.name;
        th.builtin = true;
        for (int i = 0; i < kThemeSlots; ++i) th.c[i] = rgbColor(d.c[i]);
        t.push_back(th);
    }
    return t;
}

static std::vector<Theme> s_customThemes;
static bool s_themesRead = false;
static const char* kThemesFile = "/themes.json";

static void readThemes() {
    if (s_themesRead) return;
    s_themesRead = true;
    Json j;
    if (!Json::parse(storage::readFile(std::string(storage::kDir) + kThemesFile), j)) return;
    const Json& list = j["themes"];
    for (size_t k = 0; k < list.size(); ++k) {
        Theme th = builtinThemes()[0];  // (a colour missing: the default's)
        th.builtin = false;
        th.name = list[k]["name"].str();
        if (th.name.empty()) continue;
        for (int i = 0; i < kThemeSlots; ++i) {
            std::string h = list[k][kThemeKeys[i]].str();
            if (h.size() == 6) th.c[i] = rgbColor((u32)strtoul(h.c_str(), nullptr, 16));
            else if (i >= 10) th.c[i] = th.c[i == 10 ? 3 : i == 11 ? 4 : 5];  // (saved before these: its text, faint, glow)
        }
        s_customThemes.push_back(th);
    }
}

static void saveThemes() {
    std::string out = "{\"themes\":[";
    for (size_t k = 0; k < s_customThemes.size(); ++k) {
        const Theme& th = s_customThemes[k];
        out += std::string(k ? ",\n" : "\n") + "{\"name\":" + Json::quote(th.name);
        for (int i = 0; i < kThemeSlots; ++i) {
            char h[8];
            snprintf(h, sizeof h, "%06lx", (unsigned long)hexOfColor(th.c[i]));
            out += std::string(",\"") + kThemeKeys[i] + "\":\"" + h + "\"";
        }
        out += "}";
    }
    out += "\n]}\n";
    storage::writeFile(std::string(storage::kDir) + kThemesFile, out);
}

static Theme* customTheme(const std::string& name) {
    readThemes();
    for (Theme& t : s_customThemes)
        if (t.name == name) return &t;
    return nullptr;
}
static bool findTheme(const std::string& name, Theme& out) {
    for (const Theme& t : builtinThemes())
        if (t.name == name) return out = t, true;
    if (Theme* t = customTheme(name)) return out = *t, true;
    return false;
}
static void applyTheme(const Theme& t) {
    for (int i = 0; i < kThemeSlots; ++i) *kThemeVars[i] = t.c[i];
}
static std::string s_themeApplied;  // the theme the colours are from now
static void themeFollowSettings(const std::string& name) {
    if (name == s_themeApplied) return;
    Theme t;
    if (!findTheme(name, t)) findTheme(kDefaultTheme, t);
    applyTheme(t);
    s_themeApplied = name;
}

static const float kRound = 5;  // poster corner radius

struct Anim {
    std::string selKey;            // what the glow is on (snaps when this changes)
    float selX = 0, selY = 0;      // glow position, eased
    std::string gridKey;
    float gridScroll = 0;          // grid rows scrolled, eased
    float boardTop = 0;            // Board rows scrolled, eased
    float tabX = 0;                // tab bar's lit tab, eased
    std::string detailKey;         // bottom-screen details slide in when this changes
    float detailAt = 0;
};
static Anim s_anim;

// Glow behind the selected poster (no frame).

// Eases the glow towards (tx, ty); jumps there when `key` (the list) changes.
static void animSel(const std::string& key, float tx, float ty, float& x, float& y) {
    if (s_anim.selKey != key) {
        s_anim.selKey = key;
        s_anim.selX = tx;
        s_anim.selY = ty;
    }
    s_anim.selX = fx::ease(s_anim.selX, tx, 0.35f);
    s_anim.selY = fx::ease(s_anim.selY, ty, 0.35f);
    x = s_anim.selX;
    y = s_anim.selY;
}

// A poster in a round-cornered frame. Not loaded yet: a shimmering tile with the name.
// Face tracking: how far the picked poster is turned towards your face (radians), eased.
static float s_tiltYaw = 0, s_tiltPitch = 0;

// The picked poster's highlight: two lights going round its edge on opposite sides, each with a fading trail,
// behind the picture (half of each shows past the edge), above the rows' titles. q: corners TL TR BR BL.
static float s_glowQ[8];
static bool s_glowPending = false;
static void orbitGlow(const float* q) {  // kept for flushGlow(), at the end of the pass
    memcpy(s_glowQ, q, sizeof s_glowQ);
    s_glowPending = true;
}

// Draws the kept glow: last, and without writing depth. (Every draw writes depth even where it's see-through;
// the faint edges of the lights then hid the next poster, drawn later and lower, as a dark outline.)
static void flushGlow() {
    if (!s_glowPending) return;
    s_glowPending = false;
    const float* q = s_glowQ;
    float len[4], total = 0;
    for (int k = 0; k < 4; ++k) {
        float dx = q[(k + 1) % 4 * 2] - q[k * 2], dy = q[(k + 1) % 4 * 2 + 1] - q[k * 2 + 1];
        len[k] = sqrtf(dx * dx + dy * dy);
        total += len[k];
    }
    if (total < 1) return;
    auto at = [&](float t, float& px, float& py) {  // t: 0..1 round the edge, clockwise from the top left
        float d = (t - floorf(t)) * total;
        int k = 0;
        while (k < 3 && d > len[k]) d -= len[k++];
        float f = len[k] > 0 ? d / len[k] : 0;
        px = q[k * 2] + (q[(k + 1) % 4 * 2] - q[k * 2]) * f;
        py = q[k * 2 + 1] + (q[(k + 1) % 4 * 2 + 1] - q[k * 2 + 1]) * f;
    };
    const float lap = 9.0f;  // seconds a turn: slow, so each frame moves it only a pixel or two
    float head = fx::now() / lap;
    // Many faint, close dots (about 2 px apart) blend into one smooth streak.
    C2D_Flush();
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE);  // light adds
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_COLOR);  // still behind the picked poster, but hides nothing
    const float spacing = 1.5f / total;
    const int trail = 48;
    for (int light = 0; light < 2; ++light)
        for (int i = trail - 1; i >= 0; --i) {
            float px, py, k = 1.0f - (float)i / trail;  // 1 at the head
            at(head + light * 0.5f - i * spacing, px, py);
            float rad = 1.5f + 3.0f * k;
            C2D_DrawCircleSolid(px, py, 0.505f, rad * 1.8f, fx::alpha(kGlow, (int)(10 * k)));
            C2D_DrawCircleSolid(px, py, 0.506f, rad, fx::alpha(kGlow, (int)(26 * k * k)));
            C2D_DrawCircleSolid(px, py, 0.507f, rad * 0.45f, fx::alpha(0xFFFFFFFF, (int)(30 * k * k * k)));
        }
    C2D_Flush();
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA,
                   GPU_ONE_MINUS_SRC_ALPHA);  // citro2d's usual blending and depth
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
}

static void posterTile(const std::string& url, const std::string& name, float x, float y, float w, float h, bool item = true,
                       u32 bg = kBg, bool picked = false) {
    if (picked) {  // the picked one is a little bigger (grows sideways and down: the row's name above stays clear)
        const float g = 0.06f;
        x -= w * g / 2;
        w *= 1 + g;
        h *= 1 + g;
    }
    float r[4], q[8];
    if (item && picked && !s_rot && (fabsf(s_tiltYaw) > 0.01f || fabsf(s_tiltPitch) > 0.01f) &&
        s_posters.drawTilted(url, x, y, w, h, 0.52f, s_tiltYaw, s_tiltPitch, -s_par * 0.12f, r, q, kRound)) {
        orbitGlow(q);  // round the turned poster's own shape
        return;
    }
    if (item && picked && s_posters.drawRounded(url, x, y, w, h, 0.52f, kRound, r)) {
        float c[8] = {r[0], r[1], r[0] + r[2], r[1], r[0] + r[2], r[1] + r[3], r[0], r[1] + r[3]};
        orbitGlow(c);
        return;
    }
    if (item && s_posters.draw(url, x, y, w, h, 0.40f, r)) {
        fx::roundCorners(r[0], r[1], 0.42f, r[2], r[3], kRound, bg);
        return;
    }
    if (picked) {
        float c[8] = {x, y, x + w, y, x + w, y + h, x, y + h};
        orbitGlow(c);
    }
    fx::roundRect(x, y, picked ? 0.52f : 0.40f, w, h, kRound, item ? fx::shimmer(kSel, x + y) : kSel);
    if (!name.empty()) text(clip(name, 40), x + 4, y + 4, 0.36f, item ? kText : kDim, w - 8);
}

// ---- the page: both screens as one tall screen ----
// Board, Discover and Library are drawn on a canvas 400 wide. The top screen shows canvas
// y S..S+240; the bottom screen shows x 40..360, y S+240..S+480, as the two screens sit on
// the 3DS. S scrolls (eased, with momentum after a swipe), so posters pass from one screen
// to the other.
static float kPageVisible = 480 - 4;  // (relayout: turned, the page is on the top screen only, above the tab bar)

struct Page {
    std::string key;     // which page (snaps to the selection when it changes)
    float scroll = 0, target = 0, vel = 0, hi = 0;
    bool dragging = false;
    std::string lastSel; // the page follows the selection when it changes
};
static Page s_page;
// Circle Pad / C-stick up-down this frame (-1..1, up > 0), set by pageInput; 0 = not held.
static float s_stick = 0;
// The highlight is hidden: the page or a row was scrolled by a stick or a swipe. A tap on a title or the D-pad brings
// it back, on a title in view (the page doesn't jump back to where it was).
static bool s_selHidden = false;

// Canvas -> screen offset of the pass being drawn.
static float s_dx = 0, s_dy = 0;

static bool s_chipFocus = false;  // a header chip has the focus (this frame): the page goes all the way up

// rowTops: where the page's rows start (D-pad steps snap the page to them: a row's top at the top, none cut).
// selView: the height the picked row is kept in, from the page's top (0: all of it, both screens). The board keeps
// the d-pad's pick on the top screen, so the page also scrolls until its last row is wholly there.
static void pageUpdate(const std::string& key, std::string sel, float selTop, float selBottom, float contentH,
                       const std::vector<float>& rowTops = {}, float selView = 0) {
    Page& p = s_page;
    bool snap = key != p.key;
    if (snap) {
        p = Page();
        p.key = key;
        s_selHidden = false;
    }
    if (s_chipFocus) sel = "chips", selTop = selBottom = 0;  // (up to the chips: the top of the page)
    const float view = selView > 0 ? std::min(selView, kPageVisible) : kPageVisible;
    p.hi = std::max(0.0f, std::max(contentH - kPageVisible, contentH + 2 - view));
    if (sel != p.lastSel && !p.dragging) {
        float t = p.target;
        if (selTop - 8 < t) t = selTop - 8;
        if (selBottom + 8 > t + view) t = selBottom + 8 - view;
        if (!rowTops.empty() || s_chipFocus) {  // snapped: the top, or a row's top 8 below the view's top
            // the nearest such place that shows the whole selection (the top first when it does)
            const float need = selBottom + 8 - view, most = selTop - 8;
            float best = -1;
            if (need <= 0) best = 0;
            else
                for (float r : rowTops) {
                    float c = r - 8;
                    if (c >= need - 0.5f && c <= most + 0.5f && (best < 0 || fabsf(c - p.target) < fabsf(best - p.target))) best = c;
                }
            t = best >= 0 ? best : most;  // (a row taller than the view: its top)
        }
        p.target = std::max(0.0f, std::min(p.hi, t));
        p.vel = 0;
        p.lastSel = sel;
        if (snap) p.scroll = p.target;
    }
    if (!p.dragging && s_stick != 0) {  // the sticks scroll freely: faster the further they're pushed
        p.vel = 0;
        p.target = std::max(0.0f, std::min(p.hi, p.target - s_stick * fabsf(s_stick) * 14));
    }
    if (!p.dragging) {
        if (p.vel != 0) {  // momentum after a swipe
            p.target += p.vel;
            p.vel *= 0.93f;
            if (fabsf(p.vel) < 0.2f) p.vel = 0;
        }
        if (p.target < 0 || p.target > p.hi) {
            p.target = std::max(0.0f, std::min(p.hi, p.target));
            p.vel = 0;
        }
        p.scroll = fx::ease(p.scroll, p.target, 0.25f);
    }
}

// Soft edges where the page slides under the bars: the top screen's header (0..top)
// and the bottom screen's tab bar.
static void pageEdgeTop(float top, float z) {
    u32 clear = fx::alpha(kBg, 0);
    C2D_DrawRectSolid(0, 0, z, s_W, top, kBg);
    C2D_DrawRectangle(0, top, z, s_W, 8, kBg, kBg, clear, clear);
}
// Word wrap with the system font's widths (the last text is kept).
static const std::vector<std::string>& wrapLines(const std::string& s, float width, float scale) {
    scale *= s_fontScale;
    static std::string lastS;
    static float lastW = 0, lastScale = 0;
    static std::vector<std::string> lines;
    if (s == lastS && width == lastW && scale == lastScale) return lines;
    lastS = s;
    lastW = width;
    lastScale = scale;
    lines.clear();
    std::string line;
    float lineW = 0, spaceEnd = 0;
    size_t space = std::string::npos;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = '?';
        ssize_t n = decode_utf8(&cp, (const uint8_t*)s.c_str() + i);
        if (n <= 0) n = 1;
        std::string ch = s.substr(i, n);
        i += n;
        if (cp == '\n') {
            lines.push_back(line);
            line.clear();
            lineW = 0;
            space = std::string::npos;
            continue;
        }
        float w = fontGetCharWidthInfo(nullptr, fontGlyphIndexFromCodePoint(nullptr, cp))->charWidth * scale;
        if (lineW + w > width && !line.empty()) {
            if (space != std::string::npos) {
                lines.push_back(line.substr(0, space));
                line = line.substr(space + 1);
                lineW -= spaceEnd;
            } else {
                lines.push_back(line);
                line.clear();
                lineW = 0;
            }
            space = std::string::npos;
            if (cp == ' ') continue;
        }
        if (cp == ' ') {
            space = line.size();
            spaceEnd = lineW + w;
        }
        line += ch;
        lineW += w;
    }
    if (!line.empty()) lines.push_back(line);
    return lines;
}

// Text in a box (x, y, w, h). Too long: after a pause it scrolls slowly to the end, waits,
// and glides back; lines fade out at the box's edges.
static void scrollText(const std::string& s, float x, float y, float w, float h, float scale, u32 color) {
    const std::vector<std::string>& lines = wrapLines(s, w - 4, scale);
    float lh = 30 * scale * s_fontScale;
    static std::string key;
    static float since = 0;
    if (s != key) {
        key = s;
        since = fx::now();
    }
    float over = lines.size() * lh - h, off = 0;
    if (over > 0) {
        const float pause = 2.5f, speed = 14, back = 0.8f;
        float run = over / speed, cycle = pause + run + pause + back;
        float t = fmodf(fx::now() - since, cycle);
        if (t < pause) off = 0;
        else if (t < pause + run) off = (t - pause) * speed;
        else if (t < pause * 2 + run) off = over;
        else off = over * (1 - fx::easeOutCubic((t - pause * 2 - run) / back));
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        float ly = y + i * lh - off;
        float a = 1;
        if (ly < y) a = 1 - (y - ly) / (lh * 0.7f);
        if (ly + lh > y + h) a = std::min(a, 1 - (ly + lh - y - h) / (lh * 0.3f));  // (gone before it reaches what's below)
        if (a <= 0) continue;
        text(lines[i], x, ly, scale, fx::alpha(color, (int)(255 * a)));
    }
}

// A message box over the bottom of the bottom screen; fades away after a few seconds.
static void drawStatus(const std::string& msg, float bottom) {
    static std::string last;
    static float at = 0;
    if (msg != last) {
        last = msg;
        at = fx::now();
    }
    if (msg.empty()) return;
    bool bad = msg.find("ouldn") != std::string::npos || msg.find("fail") != std::string::npos ||
               msg.find("rror") != std::string::npos;
    float age = fx::now() - at, life = bad ? 10 : 5;
    if (age > life) return;
    float a = age < life - 0.5f ? 1 : (life - age) / 0.5f;
    float h = 30;
    size_t lines = wrapLines(msg, s_W - 28, 0.42f).size();
    if (lines > 2) h = std::min(80.0f, 6 + lines * 12.6f);  // (narrow, turned: more lines)
    fx::roundRect(6, bottom - h - 2, 0.65f, s_W - 12, h, 8, fx::alpha(kSel, (int)(255 * a)));
    textZ(msg, 12, bottom - h + 1, 0.42f, fx::alpha(kText, (int)(255 * a)), 0.66f, s_W - 24);
}

// Loading box in the middle of the top screen while the user waits. Over everything (the rail is at 0.68-0.70): the
// box's size comes from its lines, each wrapped to fit.
static float textWidthOf(const std::string& s, float scale);
static void drawJobBanner(bool quietElsewhere = false) {  // quietElsewhere: the page draws the plain spinner itself
    if (s_job && s_job->quiet) {
        if (quietElsewhere) return;
        C2D_DrawCircleSolid(s_W / 2, s_H / 2, 0.90f, 24, fx::alpha(kBlack, 0x70));  // soft backing: shows on any picture
        fx::spinner(s_W / 2, s_H / 2, 13, 0.92f, kText);
        return;
    }
    if (s_job) {
        const int secs = (int)((osGetTime() - s_job->started) / 1000);
        const std::string detail = s_job->detail ? s_job->detail() : "";
        const float maxW = std::min(320.0f, s_W - 24), pad = 16;
        const float sLabel = 0.52f, sDetail = 0.42f, sHint = 0.40f, lhLabel = 17, lhDetail = 14;
        std::vector<std::string> label = wrapLines(s_job->label + "...", maxW - 2 * pad, sLabel);
        std::vector<std::string> det;
        if (!detail.empty()) det = wrapLines(detail, maxW - 2 * pad, sDetail);
        if (label.size() > 2) label.resize(2);
        if (det.size() > 3) det.resize(3);
        const std::string hintS = std::to_string(secs) + " s   [B] cancel";
        s_hintMeasure = true;
        const float hintW = hint(hintS, 0, 0, sHint, kDim);
        s_hintMeasure = false;
        float w = hintW;
        for (const std::string& l : label) w = std::max(w, textWidthOf(l, sLabel));
        for (const std::string& l : det) w = std::max(w, textWidthOf(l, sDetail));
        const float bw = std::max(170.0f, std::min(maxW, w + 2 * pad));
        const float h = 12 + 26 + 8 + label.size() * lhLabel + det.size() * lhDetail + 4 + 14 + 10;
        const float cx = s_W / 2, bx = cx - bw / 2, by = (s_H - h) / 2;
        fx::glow(bx, by, 0.90f, bw, h, 12, kGlow, 0.35f);
        fx::roundRect(bx, by, 0.91f, bw, h, 12, fx::alpha(kSel, 0xC0));
        fx::spinner(cx, by + 12 + 13, 11, 0.93f, kText);
        float y = by + 12 + 26 + 8;
        for (const std::string& l : label) textCentered(l, cx, y, sLabel, kText, 0.94f), y += lhLabel;
        for (const std::string& l : det) textCentered(l, cx, y, sDetail, kText, 0.94f), y += lhDetail;
        hint(hintS, cx - hintW / 2, y + 4, sHint, kDim, 0.94f);
    }
}

// A list's name for the animations (without the "(12 playable)" count that changes).
static std::string listKey(const Screen& sc) { return sc.title.substr(0, sc.title.find("  (")); }

// The grid on the page (canvas coordinates; see "the page").
static void drawGridPass(const Screen& sc, float screenW, bool glow, float gx, float gy) {
    const float off = (kCellW - kPosterW) / 2;
    (void)glow, (void)gx, (void)gy;  // the picked poster draws its own glow (posterTile)
    int rFrom = std::max(0, (int)floorf((-s_dy - kGridY) / kCellH));
    for (int r = rFrom; r < rFrom + 5; ++r) {  // (turned: the top screen is 400 tall)
        float y = kGridY + r * kCellH + s_dy;
        if (y > s_H) break;
        for (int c = 0; c < kGridCols; ++c) {
            size_t idx = (size_t)r * kGridCols + c;
            if (idx >= sc.rows.size()) break;
            bool sel = idx == sc.cursor && !s_selHidden;
            float x = kGridX + c * kCellW + s_dx + par(sel), px = x + off;
            if (px > screenW || px + kPosterW < 0) continue;
            bool item = idx < sc.refs.size() && sc.refs[idx] >= 0;
            std::string url = idx < sc.posters.size() ? sc.posters[idx] : "";
            posterTile(url, item && s_posters.has(url) ? "" : sc.rows[idx], px, y, kPosterW, kPosterH, item, kBg, sel);
            if (item) {
                if (idx < sc.good.size() && sc.good[idx]) C2D_DrawCircleSolid(px + kPosterW - 6, y + 6, 0.6f, 3, kGood);
                textCentered(clip(sc.rows[idx], 17), x + kCellW / 2, y + kPosterH + 1 + (sel ? kPosterH * 0.06f : 0), 0.38f,
                             sel ? kText : kDim, 0.5f);  // under the glow (light passes over it)
            }
        }
    }
    flushGlow();
}

// Scroll, glow and posters wanted for a grid page; returns the glow's canvas position.
static bool gridFrame(const Screen& sc, float& gx, float& gy) {
    size_t rowsTotal = (sc.rows.size() + kGridCols - 1) / kGridCols;
    float selTop = kGridY + (sc.cursor / kGridCols) * kCellH;
    std::vector<float> tops;
    for (size_t r = 0; r < rowsTotal; ++r) tops.push_back(kGridY + r * kCellH);
    pageUpdate("grid:" + listKey(sc), std::to_string(sc.cursor), selTop, selTop + kPosterH + 14, kGridY + rowsTotal * kCellH, tops);
    if (rowsTotal) {  // the page was scrolled (stick, swipe): the selection moves to a row on screen
        float t = s_page.target;
        int first = (int)ceilf((t + 8 - kGridY) / kCellH), last = (int)floorf((t + kPageVisible - 8 - kPosterH - 14 - kGridY) / kCellH);
        int row = (int)(sc.cursor / kGridCols), want = last < first ? row : std::max(first, std::min(last, row));  // (none fits: stays)
        want = std::max(0, std::min((int)rowsTotal - 1, want));
        if (want != row) {
            Screen& m = const_cast<Screen&>(sc);
            m.cursor = std::min(sc.rows.size() - 1, (size_t)want * kGridCols + sc.cursor % kGridCols);
            s_page.lastSel = std::to_string(m.cursor);
            selTop = kGridY + (m.cursor / kGridCols) * kCellH;
        }
    }
    std::vector<std::string> want;
    if (sc.cursor < sc.posters.size()) want.push_back(sc.posters[sc.cursor]);
    int rFrom = std::max(0, (int)floorf((s_page.scroll - kGridY) / kCellH));
    for (size_t i = (size_t)rFrom * kGridCols; i < (size_t)(rFrom + 6) * kGridCols && i < sc.posters.size(); ++i)
        want.push_back(sc.posters[i]);
    s_posters.want(want);
    if (sc.cursor >= sc.rows.size()) return false;
    float tx = kGridX + (sc.cursor % kGridCols) * kCellW + (kCellW - kPosterW) / 2;
    animSel("grid:" + listKey(sc), tx, selTop, gx, gy);
    return true;
}

static bool s_listGlow = false;
static float s_listGx = 0, s_listGy = 0;

// Settings: its list on the bottom screen (tap a row to pick it, tap it again to change it, drag to scroll) and
// the picked row's explanation on the top screen. s_listBottom is set for the frame's drawing (drawList's caller).
static bool s_listBottom = false;
static size_t s_bottomListFirst = 0;
static int s_bottomListRows = 0;
static const float kBotRowH = 18, kBotRowTop = 4;

static u32 listRowColor(const Screen& sc, size_t idx) {
    bool info = idx < sc.refs.size() && sc.refs[idx] == kRowInfo;
    return info ? kDim : (idx < sc.off.size() && sc.off[idx]) ? kOff : (idx < sc.good.size() && sc.good[idx]) ? kGood : kText;
}

static void drawBottomRows(const Screen& sc, float bottom) {
    const int rows = std::max(1, (int)((bottom - kBotRowTop) / kBotRowH));
    const size_t n = sc.rows.size();
    size_t first = sc.cursor >= (size_t)rows / 2 ? sc.cursor - rows / 2 : 0;
    if (n > (size_t)rows && first + rows > n) first = n - rows;
    if (n <= (size_t)rows) first = 0;
    s_bottomListFirst = first, s_bottomListRows = rows;
    const size_t chars = (size_t)((s_W - 22) / 6.1f);
    for (int i = 0; i < rows && first + i < n; ++i) {
        size_t idx = first + i;
        float y = kBotRowTop + i * kBotRowH;
        if (idx == sc.cursor) fx::roundRect(3, y - 1, 0.4f, s_W - 12, 17, 6, kSel);
        text(clip(sc.rows[idx], chars), 8, y, 0.5f, listRowColor(sc, idx));
    }
    if (n > (size_t)rows) {
        float h = (bottom - kBotRowTop) * rows / n;
        float y = kBotRowTop + (bottom - kBotRowTop - h) * sc.cursor / std::max<size_t>(1, n - 1);
        fx::roundRect(s_W - 5, y, 0.45f, 4, h, 2, kDim);
    }
    if (!n && !s_job) text("(nothing here)", 8, kBotRowTop, 0.5f, kDim);
}

// The top screen's half of it: the picked row large, then what it does.
static void drawListDetails(const Screen& sc, float lx) {
    const float x = 8 + lx, w = s_W - x - 10, bottom = s_H - railBottom() - 6;
    float y = 28;
    if (sc.cursor < sc.rows.size()) {
        std::vector<std::string> name = wrapLines(sc.rows[sc.cursor], w, 0.62f);
        for (size_t i = 0; i < name.size() && i < 3; ++i, y += 20) text(name[i], x, y, 0.62f, listRowColor(sc, sc.cursor));
        y += 8;
    }
    if (!sc.footer.empty()) {
        size_t lines = wrapLines(sc.footer, w - 4, 0.45f).size();
        text(sc.footer, x, y, 0.45f, kDim, w);
        y += std::min<size_t>(lines, 4) * 13.5f + 8;
    }
    if (sc.cursor < sc.details.size() && !sc.details[sc.cursor].empty() && bottom > y)
        scrollText(sc.details[sc.cursor], x, y, w, bottom - y, 0.5f, kText);
}

// A list's top screen as last laid out by drawList() (drawn again for the right eye).
static void drawListTop(const Screen& sc, bool tabs) {
    bool glow = s_listGlow;
    float gx = s_listGx, gy = s_listGy;
    targetClear(s_top, kBg);
    sceneBegin(s_top);
    C2D_DrawRectSolid(0, 0, 0.52f, s_W, 20, kBar);  // over posters scrolling past
    const float lx = tabs ? railLeft() + (portrait() ? 0 : 6) : 0;  // right of the tab rail
    const size_t chars = (size_t)((s_W - lx - 14) / 6.1f);
    textZ(clip(sc.title, chars - 4), 6 + lx, 3, 0.5f, kText, 0.56f);

    if (sc.grid) {
        s_dx = -topPageX();
        s_dy = -s_page.scroll;
        drawGridPass(sc, s_W, glow, gx, gy);
    } else if (s_listBottom) {
        drawListDetails(sc, lx);
    } else {
        // Text list: fetch the selected poster and the next few.
        std::vector<std::string> want;
        for (size_t i = sc.cursor; i < sc.cursor + 4 && i < sc.posters.size(); ++i) want.push_back(sc.posters[i]);
        s_posters.want(want);
        size_t first = sc.cursor >= (size_t)kRowsVisible / 2 ? sc.cursor - kRowsVisible / 2 : 0;
        if (sc.rows.size() > (size_t)kRowsVisible && first + kRowsVisible > sc.rows.size()) first = sc.rows.size() - kRowsVisible;
        for (int i = 0; i < kRowsVisible && first + i < sc.rows.size(); ++i) {
            size_t idx = first + i;
            float y = 24 + i * 17.5f;
            if (idx == sc.cursor) fx::roundRect(3 + lx, y - 1, 0.4f, s_W - 12 - lx, 17, 6, kSel);
            topHit(3 + lx, y - 1, s_W - 12 - lx, 17.5f, [idx](App& a) { return listRowClick(a, idx); });
            bool info = idx < sc.refs.size() && sc.refs[idx] == kRowInfo;
            u32 color = info ? kDim : (idx < sc.off.size() && sc.off[idx]) ? kOff : (idx < sc.good.size() && sc.good[idx]) ? kGood : kText;
            text(clip(sc.rows[idx], chars), 8 + lx, y, 0.5f, color);
        }
        if (sc.rows.size() > (size_t)kRowsVisible) {
            float h = (s_H - 30) * kRowsVisible / sc.rows.size();
            float y = 24 + (s_H - 30 - h) * sc.cursor / std::max<size_t>(1, sc.rows.size() - 1);
            fx::roundRect(s_W - 5, y, 0.45f, 4, h, 2, kDim);
        }
    }
    if (sc.rows.empty() && !s_job && !s_listBottom) text("(nothing here)", 8 + lx, 30, 0.5f, kDim);
    drawJobBanner();
}

static void drawList(const Screen& sc, const std::string& status, bool tabs = false) {
    bool glow = false;
    float gx = 0, gy = 0;
    if (sc.grid) glow = gridFrame(sc, gx, gy);
    s_listGlow = glow, s_listGx = gx, s_listGy = gy;
    drawListTop(sc, tabs);
    float keep = s_par;
    s_par = 0;  // the bottom screen stays flat
    struct Restore {
        float v;
        ~Restore() { s_par = v; }
    } restore{keep};

    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    if (kb_active()) {  // the search keyboard covers the bottom screen (unturned)
        sceneBegin(s_bottom, true);
        kb_draw_bottom();
        s_kbDrawn = true;
        return;
    }
    if (s_listBottom) {  // Settings: the list itself down here
        float hintTop = hintFit((sc.hint.empty() ? std::string("[A] change  [B] back") : sc.hint) + "  Tap: pick, again: choose",
                                6, s_H - 18, 0.4f, kDim);
        drawBottomRows(sc, hintTop - 4);
        drawStatus(status, hintTop - 4);
        return;
    }
    if (sc.grid && pageOnBottom()) {  // (or the picked title instead: below)
        s_dx = -bottomPageX();
        s_dy = -s_page.scroll - bottomPageY();
        s_bottomPass = true;
        drawGridPass(sc, bottomScreenW(), glow, gx, gy);
        s_bottomPass = false;
        drawStatus(status, s_H - 2);
        return;
    }
    // A title's page: poster, then its text (long text scrolls by itself).
    float y = 6, x = 6, wrap = s_W - 12;
    std::string poster = sc.cursor < sc.posters.size() ? sc.posters[sc.cursor] : "";
    float r[4];
    if (!poster.empty() && s_posters.draw(poster, 6, 6, PosterCache::kMaxW, PosterCache::kMaxH, 0.40f, r)) {
        fx::roundCorners(r[0], r[1], 0.42f, r[2], r[3], 6, kBg);
        x = r[0] + r[2] + 6;
        wrap = s_W - x - 6;
    }
    if (sc.grid && sc.cursor < sc.rows.size()) {  // (turned: the grid's title, beside its poster)
        std::vector<std::string> name = wrapLines(sc.rows[sc.cursor], wrap - 4, 0.55f);
        for (size_t i = 0; i < name.size() && i < 3; ++i, y += 17) text(name[i], x, y, 0.55f, kText);
        y += 4;
    }
    if (!sc.footer.empty()) {
        size_t lines = wrapLines(sc.footer, wrap - 4, 0.45f).size();
        text(sc.footer, x, y, 0.45f, kDim, wrap);
        y += std::min<size_t>(lines, 4) * 13.5f + 8;
    }
    float hintTop = tabs ? s_H : hintFit(sc.hint.empty() ? "[A] open  [B] back  [L]/[R] page  START quit" : sc.hint, 6, s_H - 18, 0.4f, kDim);
    float bottom = hintTop - 4;
    if (sc.cursor < sc.details.size() && !sc.details[sc.cursor].empty()) {
        if (portrait() && x > 6) {  // turned (narrow): the text goes on under the poster
            x = 6, wrap = s_W - 12;
            y = std::max(y, 6.0f + PosterCache::kMaxH + 6);
        }
        scrollText(sc.details[sc.cursor], x, y, wrap, bottom - y, 0.45f, kText);
    }
    drawStatus(status, tabs ? s_H - 2 : hintTop - 4);
}

// main-loop CPU use, logged once a second while a video plays (it shares the Old 3DS's one core with decoding)
static u64 s_uiWaitTicks = 0, s_uiTopTicks = 0, s_uiBottomTicks = 0;
// Old 3DS playback: the bottom screen's panel (~3.5 ms of text a frame, a fifth of the one core the video decodes
// on) is redrawn 4 times a second while nothing is touched; the screen keeps showing the last one in between.
static u64 s_bottomNext = 0, s_bottomBusyUntil = 0;
static bool s_bottomDrawn = true;  // this frame drew the bottom screen (later passes may draw over it)
static void frameBegin() {
    u64 t0 = svcGetSystemTick();
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);  // a refresh, then the GPU done with the last frame
    // Then the last frame's swap on screen. citro3d asks for a screen's swap when the GPU finishes; the screen takes
    // it at its next refresh. A frame finished after the refresh waited for above was still waiting for its swap
    // here, and this frame was then copied into the buffer still on screen. Waiting for the swap to be taken
    // (gspIsPresentPending) costs a refresh only then. (Waiting GPU-then-refresh instead didn't do it: the swap is
    // asked from the GSP event thread, which can run late while videos decode.)
    for (int i = 0; i < 8 && (gspIsPresentPending(GSP_SCREEN_TOP) || gspIsPresentPending(GSP_SCREEN_BOTTOM)); ++i)
        gspWaitForAnyEvent();
    s_uiWaitTicks += svcGetSystemTick() - t0;
    C2D_TextBufClear(s_buf);
    s_posters.update();
}

// Text typed on the app's own keyboard (kb/: it covers the bottom screen, the top one goes on, a video too), not the
// system one, which stops the whole app. done runs once the text is sent (not when cancelled). Only a password still
// uses keyboard() below: it hides what's typed.
struct App;
static const int kAskKeyboard = 7;
static std::function<void(App&, const std::string&)> s_askDone;
static void askText(const char* hint, int maxLen, const std::string& initial, std::function<void(App&, const std::string&)> done) {
    if (kb_active()) kb_cancel();
    s_askDone = std::move(done);
    kb_open_for(hint, maxLen, kAskKeyboard);
    if (!initial.empty()) kb_set_text(initial.c_str());
}

static bool keyboard(const char* hint, bool password, std::string& out, const std::string& initial = "") {
    SwkbdState kb;
    // (1 KB: addon links with their settings inside run to hundreds of characters)
    static char buf[1024];
    memset(buf, 0, sizeof buf);
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, sizeof buf - 1);
    swkbdSetHintText(&kb, hint);
    if (!initial.empty()) swkbdSetInitialText(&kb, initial.c_str());
    if (password) swkbdSetPasswordMode(&kb, SWKBD_PASSWORD_HIDE_DELAY);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) != SWKBD_BUTTON_CONFIRM) return false;
    out = buf;
    return true;
}

// --------------------------------------------------------------------- app --

enum class View { SignIn, Home, Genres, Items, Episodes, Streams, Settings, Playing, YouTube };
enum class HomeRow { ContinueWatching, Library, Search, Catalog, Settings, Tests };

enum class ItemsSource { Catalog, Search, Library, History };

static const char* kSubLangs[] = {"", "eng", "spa", "spn", "fre", "ger", "ita", "por", "pob", "rus", "pol", "tur",
                                  "dut", "swe", "nor", "dan", "fin", "gre", "heb", "ara", "hin", "jpn", "kor", "chi",
                                  "zht", "vie", "tha", "ind", "may", "ces", "hun", "rum", "bul", "hrv", "srp", "ukr"};
static const char* kSubLangNames[] = {"", "English", "Spanish", "Spanish (Latin America)", "French", "German", "Italian",
                                      "Portuguese", "Portuguese (Brazil)", "Russian", "Polish", "Turkish", "Dutch", "Swedish",
                                      "Norwegian", "Danish", "Finnish", "Greek", "Hebrew", "Arabic", "Hindi", "Japanese",
                                      "Korean", "Chinese", "Chinese (traditional)", "Vietnamese", "Thai", "Indonesian", "Malay",
                                      "Czech", "Hungarian", "Romanian", "Bulgarian", "Croatian", "Serbian", "Ukrainian"};
static const int kSubLangCount = sizeof kSubLangs / sizeof kSubLangs[0];
static const char* kPictureNames[] = {"Fit (whole picture)", "Fill (edges cut off)", "Stretch", "Original size"};
static const char* kFlipNames[] = {"Off", "Upside down", "Mirrored", "Upside down + mirrored"};
static const char* kRotateNames[] = {"Off", "Quarter turn right", "Half turn", "Quarter turn left"};
static const char* kSubSizeNames[] = {"Small", "Medium", "Large"};
static const float kSubScales[] = {0.45f, 0.55f, 0.7f};

// Catalog pages are fetched while fewer than this many titles wait to be checked.
static const int kCheckAhead = 6;
// ... and until this many in a row had no playable source ("Keep looking..." goes on from there).
static const int kCheckBarren = 300;
static const int kMaxPages = 60;

struct CatalogList {
    std::vector<MetaItem> items;
    bool more = true;     // the addon may have further pages
    bool loaded = false;  // at least one page fetched
    int pages = 0;
};

// Tabs, as in the Stremio apps (tab bar at the bottom of the bottom screen).
enum class Tab { Board, Discover, Library, Offline, Search, YouTube, Party, Settings, Count };  // (icons.h has their icons in this order)

// A Board row: Continue watching, or the first page of a catalog.
struct BoardRow {
    std::string title;
    bool history = false;  // Continue watching
    size_t catalog = 0;
    std::vector<MetaItem> items;
    bool loading = false, loaded = false, failed = false;
    bool banner = false;   // the big card on top (recommendations, or the first catalog)
    size_t col = 0;        // selected poster
    float scroll = 0, target = 0, vel = 0;  // posters scrolled sideways (eased; momentum after a swipe)
    bool dragging = false;
    size_t lastCol = (size_t)-1;            // scroll follows col when it changes
};

// Library sort chips (Library tab).
static const char* kLibrarySorts[] = {"Recent", "A-Z", "Z-A", "Most", "Watched", "Unwatched"};
static const int kLibrarySortCount = 6;

struct App;
// A dropdown list over the top screen (Discover's Type / Catalog / Genre).
struct Dropdown {
    bool open = false;
    std::string title;
    std::vector<std::string> options;
    size_t cursor = 0;
    std::function<void(App&, size_t)> pick;
    // Several can be ticked (the Search filters): A ticks / unticks, the first row ("Any ...") clears them; closing
    // it (B, ZL/ZR) applies them with done().
    bool multi = false, changed = false;
    std::vector<bool> on;
    std::function<void(App&, const std::vector<bool>&)> done;
    int chip = -1;  // the header chip it was opened from (ZL/ZR open the chip beside it), -1 = none
    // Its own search bar: Y types, the list narrows to the rows with every word typed; X clears it.
    std::string filter;
};

static std::string lowerStr(std::string s) {
    for (char& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}
// Row i is shown with the dropdown's filter (a multi list's first row, "Any ...", always is).
static bool ddShows(const Dropdown& d, size_t i) {
    if (d.filter.empty() || (d.multi && i == 0)) return true;
    const std::string o = lowerStr(d.options[i]), f = lowerStr(d.filter);
    size_t at = 0;
    while (at < f.size()) {
        while (at < f.size() && f[at] == ' ') ++at;
        size_t end = f.find(' ', at);
        if (end == std::string::npos) end = f.size();
        if (end > at && o.find(f.substr(at, end - at)) == std::string::npos) return false;
        at = end;
    }
    return true;
}
static std::vector<size_t> ddShown(const Dropdown& d) {
    std::vector<size_t> out;
    for (size_t i = 0; i < d.options.size(); ++i)
        if (ddShows(d, i)) out.push_back(i);
    return out;
}
// A new filter: the cursor goes to the first row it shows (past "Any ..." when something's typed).
static void ddSetFilter(Dropdown& d, const std::string& f) {
    if (f == d.filter) return;
    d.filter = f;
    if (ddShows(d, d.cursor) && !(d.multi && d.cursor == 0 && !f.empty())) return;
    std::vector<size_t> s = ddShown(d);
    d.cursor = s.empty() ? 0 : s[d.multi && s.size() > 1 && !f.empty() ? 1 : 0];
}
static const int kDropKeyboard = 8;  // the keyboard's owner: a dropdown's search bar
static bool s_ddTyping = false;

struct App {
    View view = View::SignIn;
    Tab tab = Tab::Board;
    std::vector<BoardRow> board;
    size_t boardRow = 0, boardTop = 0;
    bool fromBoard = false;       // the title open came from the Board (B goes back there)
    std::vector<MetaItem> library;
    bool libraryLoaded = false;
    int librarySort = 0;
    std::string libraryType;      // "" = all
    int chip = -1;                // focused header chip (Discover / Library), -1 = the grid
    Dropdown dropdown;
    storage::Settings settings;
    std::string authKey;
    AddonList addons;
    std::vector<Catalog> catalogs;
    std::vector<std::pair<HomeRow, size_t>> homeRows;  // row -> kind (+ catalog index)
    bool searchAvailable = false;
    std::string searchQuery;               // the last search (Search tab), and what it found
    std::vector<MetaItem> searchItems;
    bool searchLoading = false;            // addons still answering (results so far are shown)
    std::vector<MetaItem> searchAll;       // every hit, best match first (searchItems: after the filters below)
    // Search filters (the chips after the search field): which catalogs are asked, then what's shown and in what order.
    // Search filters: several of each can be picked (empty = any); a title passes with any one of them.
    std::vector<std::string> searchTypes;  // types searched
    std::vector<int> searchCats;           // indexes in stremio::searchCatalogList (of the types picked)
    std::vector<std::string> searchGenres; // genres (sent to catalogs that take one: one request per genre)
    std::vector<int> searchYears;          // years it came out (series: any year it ran)
    int searchSort = 0;                    // 0 best match, 1 newest, 2 oldest, 3 A-Z, 4 Z-A
    std::string searchNote;                // "Checking genres 12 of 40" while genre lookups run

    // Items list and where it came from
    std::vector<MetaItem> items;
    ItemsSource itemsSource = ItemsSource::Catalog;
    size_t catalogIndex = 0;
    std::string genre, itemsTitle;
    bool moreAvailable = false;
    std::string listKey;                            // catalog list on screen
    std::map<std::string, CatalogList> catalogCache;  // every catalog list loaded this session
    std::vector<Addon> pendingAddons;               // refreshed list waiting for the home screen
    bool hasPendingAddons = false;
    bool helperMode = false;      // a PC helper was found: lists include sources it can convert
    std::string helperId;         // helper's id for the video playing ("" = played directly)
    double helperDuration = 0;
    bool episodesLoading = false;
    MetaDetails details;          // the title page's (backdrop, description, ...)
    bool titleOnButton = true;    // title page focus: the season picker / Play button (else an episode)
    bool seasonOpen = false;      // season dropdown
    int seasonCursor = 0;
    int titleTop = 0;             // first episode row shown
    float titleScroll = 0;        // eased towards titleTop
    float titleVel = 0;           // rows a frame: momentum after a swipe / the C-stick
    bool titleDragging = false;   // a finger is moving the episode list
    double titleResume = 0;       // movie: where it was left
    std::map<std::string, std::pair<double, double>> watched;  // this title's videos: position, duration
    bool trailerOn = false;       // the title page's trailer is open in the player
    bool trailerStarting = false; // ... being fetched by the PC helper
    bool trailerShown = false;    // its picture has shown: stays up (last frame) while it buffers
    bool trailerTried = false;    // once per title page opened
    bool trailerMuted = false;

    MetaItem current;
    std::vector<Episode> episodes;
    StreamResult streams;
    std::string videoId, videoLabel;  // what the source list is for

    Screen screen;
    size_t cursorHome = 0, cursorStreams = 0;
    unsigned probeSeen = 0;  // probe::version() the source list shows
    bool streamsHelper = false;  // the PC helper was there when the source list was drawn (its sources not grayed)
    int itemRef = 0, episodeRef = 0;  // selected item / episode index
    std::string status;
    unsigned checkerSeen = 0;
    // What the checker was last asked for in a list (wantItems, wantEpisodes): around which item / episode, and what
    // it knows of the list: playable titles from there on, titles nobody asked about yet, the run of titles without
    // sources at the end.
    int wantedFrom = 0, itemsReady = 0, itemsUnknown = 0, itemsBarren = 0;

    // Playback
    std::vector<SubtitleInfo> subs;
    int subIndex = -1;
    SubtitleTrack subTrack;
    u64 lastSave = 0;
    u64 osdUntil = 0;
    std::string toast;
    u64 toastUntil = 0;
    bool bottomOff = false;
    int embeddedSub = -1;       // subtitle track inside the file (Player::subtitleTracks), -1 = none
    double subDelay = 0;        // seconds; positive shows subtitles later
    std::vector<pchelper::AudioTrack> helperAudio;  // the source's audio tracks (PC helper videos)
    int helperAudioIndex = -1;  // track the helper converts, -1 = its default
    std::string playUrl;        // the source playing (to reopen it)
    bool optionsOpen = false;   // playback options page on the bottom screen
    size_t optionsCursor = 0;
    bool settingsDirty = false; // playback settings changed, not saved yet
    bool locked = false;        // buttons and touch ignored while playing (L+R+Down toggles)
    bool seekDrag = false;      // finger on the timeline: the seek happens when it lifts
    double seekTo = 0;
    float shownPos = 0;         // timeline knob (0..1), eased
    int lastSubChoice = -1;     // what Y turns back on
    int picker = 0;             // dropdown open in the options: 1 audio, 2 subtitles
    int pickerCursor = 0, pickerTop = 0;
    bool shoulderCombo = false, shoulderRepeated = false;  // L/R seek on release unless used in a combo
};

// ---- browsing while a video plays ---- The video keeps playing (and sounding) on the top screen while the app is
// used on the bottom one; hold START hides / shows it, START goes back to it. The app's pages use app.current /
// episodes / videoId for what they show, so what is playing is kept apart (s_np) while browsing and put in place for
// what concerns the video (progress, the watch party, its picture) with InPlayCtx.
struct PlayCtx {
    MetaItem current;
    std::vector<Episode> episodes;
    StreamResult streams;
    std::string videoId, videoLabel;
    int episodeRef = 0;
    std::map<std::string, std::pair<double, double>> watched;
    MetaDetails details;
};
static PlayCtx s_np;            // what is playing, while browsing
static bool s_bgPlay = false;   // browsing while the video plays
static bool s_bgShow = true;    // ... its picture on the top screen (else the app's top screen)
static bool s_bgMuted = false;  // ... hidden with its sound off (Settings: Hidden video's sound)
static bool s_ctxIn = false;    // s_np's fields are in app right now (InPlayCtx)
static bool s_playerTopOnly = false;  // drawPlayer: the top screen only (browsing)
static bool s_ytPlaylistRun = false;  // played from a playlist: the next one plays when one ends
static bool s_ytViaPc = false;
static bool s_optEpisodes = false;  // the player's options offer Episodes (a series, not a party guest)
static bool s_optBrowse = false;    // ... and Browse the app
static void skipTick(App& app);
static int skipPrompt(App& app);
static std::string skipPromptText(App& app, int prompt);
static void skipAct(App& app, int prompt);
static int nextEpisodeIndex(const App& app);
static void autoPlayVideo(App& app, const std::string& videoId, const std::string& label, const Stream& prev);
static void playEpisodeAt(App& app, int idx);
static bool partyQueueWaiting();
static void bgEnd(App& app, const std::string& msg);
static void drawSkipTop(App& app, bool subShown);
static void drawSkipBottom(App& app);
static bool partyLocked(const App& app);
static void ytPlay(App& app, const ytapi::Item& it, bool viaPc, bool shorts);
// The queue: what plays when the video playing ends. While hosting a watch party it's the party's queue (the guests
// follow); outside a party this console's own. A party's guest has none (the host decides).
struct QueueItem : party::Show {
    std::vector<Episode> episodes;  // its series' episodes, as its page had them (Episodes / Next episode then work)
    MetaDetails details;
    QueueItem() {}
    QueueItem(const party::Show& s) : party::Show(s) {}
};
static std::deque<QueueItem> s_queue;
static bool s_queuePlayNext = false;  // a video ended: the queue's first plays once nothing else is going on
static void queueAdd(App& app, const std::string& videoId, const std::string& label);
static void queuePlayAt(App& app, size_t i);
static void queuePlay(App& app, const QueueItem& q);
static void epListOpen(App& app);
static void ctxSwap(App& a) {
    std::swap(a.current, s_np.current);
    std::swap(a.episodes, s_np.episodes);
    std::swap(a.streams, s_np.streams);
    std::swap(a.videoId, s_np.videoId);
    std::swap(a.videoLabel, s_np.videoLabel);
    std::swap(a.episodeRef, s_np.episodeRef);
    std::swap(a.watched, s_np.watched);
    std::swap(a.details, s_np.details);
}
struct InPlayCtx {  // while it lives: app holds what is playing (browsing: put back after)
    App& a;
    bool on = false;
    explicit InPlayCtx(App& app) : a(app) {
        if (s_bgPlay && !s_ctxIn) ctxSwap(a), s_ctxIn = on = true;
    }
    ~InPlayCtx() {
        if (on && s_ctxIn) ctxSwap(a), s_ctxIn = false;
    }
};
// The video is open as in the player (on screen, or playing on while browsing).
static bool inPlayer(const App& app) { return app.view == View::Playing || s_bgPlay; }

static const int kYtHeights[6] = {0, 240, 360, 480, 720, 1080};
static int ytDirectMax() { return applog::oldConsole() || memwatch::shortGiven() ? 360 : 480; }
// Auto: the most this 3DS plays. It goes to 240p when 360p won't load, and asks on the bottom screen when 360p lags
// (stepDownIfSlow).
static int ytDirectHeight(const App& app) {
    return app.settings.ytHeight ? std::min(app.settings.ytHeight, ytDirectMax()) : ytDirectMax();
}
static std::string ytDirectSource(const App& app, const std::string& id) { return youtube::sourceUrl(id, -ytDirectHeight(app)); }
static int ytPcHeight(const App& app) { return app.settings.ytHeight ? app.settings.ytHeight : 480; }
// A YouTube version that won't load: the next one down, never up. Per video: the setting stays as it is. 0 = none
// left.
static int ytLowerHeight(int h) {
    for (int x : {1080, 720, 480, 360, 240, 144})
        if (x < h) return x;
    return 0;
}
static std::string s_ytFellBack;  // "720p failed: playing 480p", shown once the video plays
static std::string ytHeightText(const App& app) {
    if (!app.settings.ytHeight) return "Auto (" + std::to_string(ytDirectMax()) + "p, 480p through the PC)";
    std::string t = std::to_string(app.settings.ytHeight) + "p";
    if (app.settings.ytHeight > ytDirectMax()) t += " (through the PC; " + std::to_string(ytDirectMax()) + "p on the 3DS itself)";
    return t;
}
static void stepYtHeight(App& app, int dir) {
    int i = 0;
    while (i < 6 && kYtHeights[i] != app.settings.ytHeight) ++i;
    app.settings.ytHeight = kYtHeights[i >= 6 ? 0 : (i + (dir < 0 ? 5 : 1)) % 6];
}
static void ytRestartAtHeight(App& app);
static bool listRowClick(App& a, size_t idx) {  // (as a tap: picked, again: A)
    if (idx >= a.screen.rows.size()) return false;
    a.chip = -1;
    if (a.screen.cursor == idx) return true;
    a.screen.cursor = idx;
    return false;
}

// ---- screen brightness ----
// 1..5: the console's own levels. 6..10: level 1 and a black veil over everything, darker than the
// console goes. 0: the console's setting, untouched.
static u32 s_origBright[2];
static bool s_brightSaved = false;
static int s_brightApplied = -1;

static void applyBrightness(int level) {
    if (level == s_brightApplied) return;
    if (!s_brightSaved)
        s_brightSaved = R_SUCCEEDED(GSPLCD_GetBrightness(GSPLCD_SCREEN_TOP, &s_origBright[0])) &&
                        R_SUCCEEDED(GSPLCD_GetBrightness(GSPLCD_SCREEN_BOTTOM, &s_origBright[1]));
    if (level <= 0) {
        if (s_brightSaved && s_brightApplied > 0) {
            GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_TOP, s_origBright[0]);
            GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_BOTTOM, s_origBright[1]);
        }
    } else {
        GSPLCD_SetBrightness(GSPLCD_SCREEN_BOTH, level <= 5 ? level : 1);
    }
    s_brightApplied = level;
}

static int dimAlpha(int level) {
    static const int a[5] = {70, 110, 145, 178, 205};
    return level >= 6 && level <= 10 ? a[level - 6] : 0;
}

// Left/right steps from the darkest to the brightest: extra dim 5..1, the console's own setting (the default)
// in the middle, then levels 1..5. Stops at the ends.
static int stepBrightness(int level, int dir) {
    static const int order[11] = {10, 9, 8, 7, 6, 0, 1, 2, 3, 4, 5};
    int i = 0;
    while (i < 10 && order[i] != level) ++i;
    return order[std::max(0, std::min(10, i + dir))];
}

static const char* const kAmbientNames[4] = {"Off", "Subtle", "Medium", "Strong"};

static std::string brightnessText(int level) {
    if (level <= 0) return "Console's setting";
    if (level <= 5) return "Level " + std::to_string(level);
    return "Extra dim " + std::to_string(level - 5);
}

static void showToast(App& app, const std::string& msg) {
    app.toast = msg;
    app.toastUntil = osGetTime() + 2500;
}

// Types whose page lists videos to pick (a YouTube channel's videos too: the channel itself has no source).
static bool isSeries(const std::string& type) {
    return type == "series" || type == "anime" || type == "tv" || type == "channel";
}

static std::string episodeLabel(const Episode& e) {
    if (e.season == 0 && e.episode == 0 && !e.title.empty()) return e.title;  // not numbered (a channel's videos)
    char tag[32];
    snprintf(tag, sizeof tag, "S%02dE%02d", e.season, e.episode);
    return std::string(tag) + " " + e.title;
}

// Checker key for an item in the current list.
static std::string itemKey(const App& app, const MetaItem& m) {
    if (app.itemsSource == ItemsSource::History) return SourceChecker::videoKey(m.type, m.resumeVideoId);
    if (isSeries(m.type)) return SourceChecker::seriesKey(m.type, m.id);
    return SourceChecker::videoKey(m.type, m.id);
}

// Why the checked titles' sources were turned down, biggest reasons first:
// "Sources seen: 412. Turned down: 380 torrent/not direct, 20 not 360-720p".
static std::string rejectionText() {
    SourceChecker::Summary sum;
    s_checker.summary(sum);
    if (sum.titles == 0) return "";
    if (sum.sources == 0)
        return sum.titlesWithErrors ? "Your stream addons did not answer (network error?)."
                                    : "Your addons returned no sources for these titles.";
    static const char* shortName[(int)StreamVerdict::VerdictCount] = {
        "ok", "external link", "no resolution named", "not 360-720p", "other container",
        "HEVC/AV1/10-bit", "DTS/TrueHD/other audio", "audio not named", "torrent, 0 seeders"};
    std::vector<std::pair<int, int>> order;
    for (int v = 1; v < (int)StreamVerdict::VerdictCount; ++v)
        if (sum.rejected[v]) order.push_back({sum.rejected[v], v});
    std::sort(order.rbegin(), order.rend());
    std::string out = "Sources seen: " + std::to_string(sum.sources) + ", usable: " + std::to_string(sum.accepted);
    if (!order.empty()) out += ". Turned down:";
    for (size_t i = 0; i < order.size() && i < 3; ++i)
        out += std::string(i ? ", " : " ") + std::to_string(order[i].first) + " " + shortName[order[i].second];
    return out;
}

// ---- screens ----

static void showSignIn(App& app) {
    app.view = View::SignIn;
    Screen& s = app.screen;
    s = Screen();
    s.title = APP_NAME " - sign in";
    s.add("Sign in with your Stremio account", "Loads the addons installed on your account: catalogs, video sources and subtitles.", 0);
    s.add("Continue without an account (Cinemeta only)", "Browse Cinemeta catalogs. No video sources: Cinemeta has none.", 1);
    s.footer = "Plays direct 360p/480p/720p H.264 MP4/MKV (AAC/AC3/E-AC3/MP3/WAV audio) and moflex sources.";
}

static void applyAddons(App& app, std::vector<Addon> addons);
static void addonsChanged(App& app);  // what follows from the list (or from what it may show)

static std::string catalogKeyFor(const Catalog& c, const std::string& genre) {
    return std::to_string(c.addon) + "|" + c.type + "|" + c.id + "|" + genre;
}

static std::string typeLabel(const std::string& t) {
    if (t.empty()) return t;
    std::string out = t;
    out[0] = (char)toupper((unsigned char)out[0]);
    return out;
}
// Types that are the same name ("movie", "Movie", "movies", "TV" / "tv"): one key, to show them as one.
static std::string typeKey(const std::string& t) {
    std::string k;
    for (char ch : t)
        if (ch != ' ' && ch != '_' && ch != '-') k += (char)tolower((unsigned char)ch);
    if (k.size() > 3 && k.back() == 's' && k[k.size() - 2] != 's') k.pop_back();  // (plural)
    return k;
}

// Continue watching: what was played on this 3DS, then the account library's
// started titles (newest first, each title once).
static std::vector<MetaItem> continueItems(const App& app) {
    std::vector<MetaItem> list;
    auto have = [&](const std::string& id) {
        for (const MetaItem& m : list)
            if (m.id == id) return true;
        return false;
    };
    for (const storage::HistoryEntry& h : storage::loadHistory()) {
        if (have(h.metaId)) continue;
        {
            MetaItem probe;
            probe.id = h.metaId, probe.type = h.type;
            for (const MetaItem& l : app.library)
                if (l.id == h.metaId) probe.genres = l.genres;
            if (hiddenAdultTitle(app.addons, probe)) continue;  // (Show NSFW content off)
        }
        bool finished = h.duration > 0 && h.position > h.duration - 60;
        if (finished && !isSeries(h.type)) continue;
        MetaItem m;
        m.id = h.metaId;
        m.type = h.type;
        m.name = h.name;
        m.description = h.label == h.name ? "" : h.label;
        m.resumeVideoId = h.videoId;
        m.resumeSeconds = finished ? 0 : h.position;
        m.durationSeconds = h.duration;
        for (const MetaItem& l : app.library)
            if (l.id == m.id) m.poster = l.poster;
        if (m.poster.empty()) m.poster = metahubImage("poster", m.id);
        m.background = metahubImage("background", m.id);
        m.logo = metahubImage("logo", m.id);
        list.push_back(m);
    }
    for (const MetaItem& l : app.library) {
        if (have(l.id) || l.resumeVideoId.empty() || l.resumeSeconds <= 0 || hiddenAdultTitle(app.addons, l)) continue;
        MetaItem m = l;
        m.description = l.resumeVideoId == l.id ? "" : l.resumeVideoId;
        list.push_back(m);
    }
    return list;
}

// The Board: Continue watching, then the first page of every catalog that
// doesn't need a genre picked (loaded around the cursor, see boardLoad()).
static void buildBoard(App& app) {
    std::vector<BoardRow> rows;
    std::vector<MetaItem> cont = continueItems(app);
    if (!cont.empty()) {
        BoardRow r;
        r.title = "Continue watching";
        r.history = true;
        r.items = std::move(cont);
        r.loaded = true;
        rows.push_back(std::move(r));
    }
    for (size_t i = 0; i < app.catalogs.size(); ++i) {
        const Catalog& c = app.catalogs[i];
        if (c.genreRequired) continue;
        BoardRow r;
        r.title = c.name + " - " + typeLabel(c.type);
        r.catalog = i;
        auto it = app.catalogCache.find(catalogKeyFor(c, ""));
        if (it != app.catalogCache.end() && it->second.loaded) {
            r.items = it->second.items;
            r.loaded = true;
        }
        rows.push_back(std::move(r));
    }
    // The banner on top: an addon's recommendations if one offers them (Stremio itself has no
    // recommendation service; addons such as Watchly do), else the first catalog.
    {
        size_t pick = SIZE_MAX;
        bool recs = false;
        for (size_t i = 0; i < app.catalogs.size() && !recs; ++i) {
            const Catalog& c = app.catalogs[i];
            if (c.genreRequired) continue;
            std::string k = c.name + " " + c.id;
            std::transform(k.begin(), k.end(), k.begin(), ::tolower);
            if (k.find("recommend") != std::string::npos || k.find("for you") != std::string::npos ||
                k.find("suggest") != std::string::npos || k.find("because you") != std::string::npos) {
                pick = i;
                recs = true;
            } else if (pick == SIZE_MAX) {
                pick = i;
            }
        }
        if (pick != SIZE_MAX) {
            const Catalog& c = app.catalogs[pick];
            BoardRow b;
            b.banner = true;
            b.catalog = pick;
            b.title = recs ? "Recommended for you" : "Featured - " + c.name + " " + typeLabel(c.type);
            auto it = app.catalogCache.find(catalogKeyFor(c, ""));
            if (it != app.catalogCache.end() && it->second.loaded) {
                b.items = it->second.items;
                b.loaded = true;
            }
            rows.insert(rows.begin(), std::move(b));
        }
    }
    // Keep the selection on the same row and poster.
    for (BoardRow& r : rows)
        for (const BoardRow& o : app.board)
            if (o.title == r.title) {
                r.col = std::min(o.col, r.items.empty() ? 0 : r.items.size() - 1);
                r.scroll = o.scroll;
                r.target = o.target;
                r.lastCol = o.lastCol;
                if (!r.loaded && o.loading) r.loading = true;
                if (!r.loaded && o.failed) r.failed = true;
            }
    // The top row stays selected (Continue watching turns up once the library loads).
    std::string sel = app.boardRow > 0 && app.boardRow < app.board.size() ? app.board[app.boardRow].title : "";
    app.board = std::move(rows);
    app.boardRow = 0;
    for (size_t i = 0; i < app.board.size(); ++i)
        if (app.board[i].title == sel) app.boardRow = i;
}

static void showHome(App& app) {
    if (app.hasPendingAddons) {
        app.hasPendingAddons = false;
        applyAddons(app, std::move(app.pendingAddons));
        app.pendingAddons.clear();
        app.board.clear();
        app.boardRow = 0;
    }
    app.view = View::Home;
    app.tab = Tab::Board;
    app.chip = -1;
    app.dropdown.open = false;
    buildBoard(app);
    Screen& s = app.screen;
    s = Screen();
    s.title = "Board";
    s.hint = "[A] open  [Y] see all  [X] library  [L]/[R] tabs";
    s_checker.setWanted({});
}

static const MetaItem* boardItem(const App& app) {
    if (app.boardRow >= app.board.size()) return nullptr;
    const BoardRow& r = app.board[app.boardRow];
    return r.col < r.items.size() ? &r.items[r.col] : nullptr;
}

// The user's own lists show every title, whatever "Only show titles with playable sources" says.
static bool ownList(const App& app) { return app.itemsSource == ItemsSource::Library || app.itemsSource == ItemsSource::History; }

// About three screens of titles past the picked one are kept checked.
static int checkAhead() { return memwatch::tight() ? 15 : 30; }

// Which titles of the list the checker looks at: those from the picked one (from) on, a few screens ahead; the rest
// as it gets there. (Every title of every page was asked for, and pages were loaded until 60 were in, however little
// was scrolled: hundreds of titles times every addon, their source lists kept.)
static void wantItems(App& app, int from) {
    const bool filtered = app.settings.onlyPlayable && !ownList(app);
    const int ahead = checkAhead();
    std::vector<SourceChecker::Job> jobs;
    app.wantedFrom = from;
    app.itemsReady = app.itemsUnknown = app.itemsBarren = 0;
    int asked = 0;
    auto look = [&](int i) {
        const MetaItem& m = app.items[i];
        SourceChecker::Job j;
        j.key = itemKey(app, m);
        const SourceChecker::State st = s_checker.state(j.key);
        if (st == SourceChecker::Playable) {
            app.itemsBarren = 0;
            if (i >= from) ++app.itemsReady;
        } else if (st == SourceChecker::NotPlayable) {
            ++app.itemsBarren;
        } else {
            ++app.itemsUnknown;
            // Only playable ones shown: as many as the screens ahead take. All shown: the marks of the ones around.
            const bool now = filtered ? app.itemsReady + asked < ahead : i >= from - 9 && i < from + ahead;
            if (st != SourceChecker::Checking && !now) return;  // (one already being checked isn't stopped)
            ++asked;
        }
        j.type = m.type;
        j.id = app.itemsSource == ItemsSource::History ? m.resumeVideoId : m.id;
        j.series = app.itemsSource != ItemsSource::History && isSeries(m.type);
        jobs.push_back(std::move(j));
    };
    const int n = (int)app.items.size(), first = filtered ? 0 : std::max(0, std::min(from, n));
    for (int i = first; i < n; ++i) look(i);
    for (int i = 0; i < first; ++i) look(i);  // (the ones before the picked one last)
    s_checker.setWanted(jobs);
}

// A long run of titles without playable sources: no more pages by themselves.
static bool gaveUpLooking(const App& app) {
    return app.settings.onlyPlayable && app.itemsUnknown == 0 && app.itemsReady < checkAhead() && app.itemsBarren >= kCheckBarren;
}

// Before a list is made again with more in it: the picked title stays the picked one.
static void keepPicked(App& app) {
    if (app.view == View::Items && app.screen.ref() >= 0) app.itemRef = app.screen.ref();
}

// Builds the item list from the checker's answers; keeps the selection.
static void showItems(App& app) {
    app.view = View::Items;
    app.checkerSeen = s_checker.version();  // (before the answers are read: one that comes meanwhile is shown next)
    wantItems(app, std::max(0, app.itemRef));

    Screen& s = app.screen;
    int keepRef = app.itemRef;
    s = Screen();
    int playable = 0;
    for (size_t i = 0; i < app.items.size(); ++i) {
        const MetaItem& m = app.items[i];
        SourceChecker::State st = s_checker.state(itemKey(app, m));
        bool ok = st == SourceChecker::Playable;
        if (ok) ++playable;
        const bool own = ownList(app);
        if (app.settings.onlyPlayable && !ok && !own) continue;
        std::string row = m.year.empty() ? m.name : m.name + " (" + m.year + ")";
        if (m.resumeSeconds > 1) row = clockText(m.resumeSeconds) + "  " + row;
        if (!app.settings.onlyPlayable && !own) {
            const char* mark = ok ? "+ " : st == SourceChecker::NotPlayable ? "x " : ". ";
            row = mark + row;
        }
        std::string detail = m.name + (m.year.empty() ? "" : " (" + m.year + ")") + "\n" + m.type;
        detail += ok ? "\nPlayable sources available"
                : st == SourceChecker::NotPlayable ? "\nNo playable sources found"
                                                   : "\nChecking sources...";
        if (m.resumeSeconds > 1) detail += "\nWatched to " + clockText(m.resumeSeconds);
        if (!m.description.empty() && app.itemsSource != ItemsSource::History) detail += "\n\n" + m.description;
        s.add(row, detail, (int)i, m.poster, ok);
    }
    int total, done, found;
    s_checker.progress(total, done, found);
    bool checking = done < total;
    bool fetchingMore = s_bgJob != nullptr && app.itemsSource == ItemsSource::Catalog && s_bgJob->label.compare(0, 7, "Loading") == 0;
    if (s.rows.empty()) {
        if (app.itemsSource == ItemsSource::Search && app.searchLoading)
            s.add(app.searchQuery.empty() ? std::string("Loading the picked catalogs...")
                                          : "Searching for \"" + app.searchQuery + "\"...", "", kRowInfo);
        else if (fetchingMore && app.items.empty()) s.add("Loading " + app.itemsTitle + "...", "", kRowInfo);
        else if (checking || fetchingMore || s_job) s.add("Looking for titles with playable sources...", "", kRowInfo);
        else if (app.items.empty() && app.itemsSource == ItemsSource::Search && app.searchQuery.empty())
            s.add("Press A to type a name, or pick a type, catalog or genre above to list titles.", "", kRowInfo);
        else s.add(app.items.empty() ? "Nothing in this list." : "Nothing here has playable sources.", rejectionText(), kRowInfo);
    }
    if (app.itemsSource == ItemsSource::Search && app.searchLoading && !s.rows.empty() && s.refs[0] >= 0)
        s.add("Asking more addons...", "", kRowInfo);
    else if (fetchingMore && !app.items.empty()) s.add("Loading more titles...", "", kRowInfo);
    else if (app.moreAvailable && !app.settings.onlyPlayable) s.add("Load more...", "Fetch the next page of this catalog.", kRowMore);
    else if (app.moreAvailable && gaveUpLooking(app))
        s.add("Keep looking...", "The last " + std::to_string(app.itemsBarren) + " titles have no playable sources. A looks at the next page.",
              kRowMore);
    else if (app.settings.onlyPlayable && !ownList(app) && checking && !s.rows.empty() && s.refs[0] >= 0)
        s.add("Checking more titles...", "", kRowInfo);

    s.title = app.itemsTitle + "  (" + std::to_string(playable) + " playable)";
    s.hint = std::string("[A] open  [Y] ") + (app.settings.onlyPlayable ? "show all" : "playable only") +
             (app.itemsSource == ItemsSource::History ? "  [X] remove" : "") + "  [B] back  [L]/[R] page";
    s.grid = true;
    s.cursor = 0;
    for (size_t r = 0; r < s.refs.size(); ++r)
        if (s.refs[r] == keepRef) s.cursor = r;
}

// ---- the title page (any movie or series opened) ----

static std::vector<int> seasonsOf(const App& app) {
    std::vector<int> out;
    for (const Episode& e : app.episodes)
        if (out.empty() || out.back() != e.season) out.push_back(e.season);
    return out;
}

static int currentSeason(const App& app) {
    if (app.episodes.empty()) return 0;
    int i = std::max(0, std::min(app.episodeRef, (int)app.episodes.size() - 1));
    return app.episodes[i].season;
}

// Episodes of a season (the list is sorted by season, so they are together).
static void seasonRange(const App& app, int season, int& first, int& last) {
    first = 0, last = -1;
    for (int i = 0; i < (int)app.episodes.size(); ++i)
        if (app.episodes[i].season == season) {
            if (last < 0) first = i;
            last = i;
        }
}

static std::string seasonName(int season) { return season == 0 ? "Specials" : "Season " + std::to_string(season); }

// A season's heading on the current page: a channel's videos (all season 0) are just "Videos".
static std::string seasonHeading(const App& app, int season) {
    return season == 0 && app.current.type == "channel" ? "Videos" : seasonName(season);
}

// app.screen mirrors the page.
static void syncTitleScreen(App& app) {
    Screen& s = app.screen;
    s = Screen();
    s.title = app.current.name;
    if (app.episodes.empty()) {
        s.add(isSeries(app.current.type) ? (app.current.type == "channel" ? (app.episodesLoading ? "Loading videos..." : "No videos found")
                                                 : (app.episodesLoading ? "Loading episodes..." : "No episodes found")) : "Play", "", -1);
        return;
    }
    int first, last;
    seasonRange(app, currentSeason(app), first, last);
    s.add("[" + seasonHeading(app, currentSeason(app)) + "]", "", -1);
    for (int i = first; i <= last; ++i) s.add(episodeLabel(app.episodes[i]), "", i);
    s.cursor = app.titleOnButton ? 0 : (size_t)(app.episodeRef - first + 1);
}

// The episodes on screen, from the selected one on (a channel's page can have hundreds of videos: the rest as they're
// reached, see refreshLists).
static void wantEpisodes(App& app) {
    static const size_t kMost = 30;
    std::vector<SourceChecker::Job> jobs;
    auto job = [&](const std::string& id) {
        SourceChecker::Job j;
        j.key = SourceChecker::videoKey(app.current.type, id);
        j.type = app.current.type;
        j.id = id;
        jobs.push_back(j);
    };
    if (!app.episodes.empty()) {  // the season on screen, from the selected episode on
        app.episodeRef = std::max(0, std::min(app.episodeRef, (int)app.episodes.size() - 1));
        int first, last;
        seasonRange(app, currentSeason(app), first, last);
        for (int i = app.episodeRef; i <= last && jobs.size() < kMost; ++i) job(app.episodes[i].id);
        for (int i = app.episodeRef - 1; i >= first && jobs.size() < kMost; --i) job(app.episodes[i].id);
    } else if (!isSeries(app.current.type) && app.current.id != "test") {
        job(app.current.id);
    }
    app.wantedFrom = app.episodeRef;
    s_checker.setWanted(jobs);
}

static void showEpisodes(App& app) {
    app.view = View::Episodes;
    wantEpisodes(app);
    app.checkerSeen = s_checker.version();
    app.watched.clear();
    for (const storage::HistoryEntry& h : storage::loadHistory())
        if (h.metaId == app.current.id && !app.watched.count(h.videoId)) app.watched[h.videoId] = {h.position, h.duration};
    app.titleResume = 0;
    if (!isSeries(app.current.type)) {
        app.titleResume = storage::resumePosition(app.current.id);
        if (app.titleResume <= 0 && app.current.resumeSeconds > 15) app.titleResume = app.current.resumeSeconds;
    }
    syncTitleScreen(app);
}

// What the check of a link without a resolution label found: shown after its name; one the 3DS can't play goes
// through the PC helper when it's there.
static void applyCheck(App& app, Stream& st, const probe::Result& pr) {
    st.checked = probe::label(pr);
    if (!pr.ok) return;
    if (pr.height > 0) st.resolution = pr.height;  // (not found: the label's stays)
    const std::string res = st.resolution > 0 ? std::to_string(st.resolution) + "p " : "";
    // Only what the check actually found counts: a codec the 3DS can't decode, or H.264 too large for it. A file
    // whose codec or size couldn't be read stays as its labels say (it was "0p via PC" for every source).
    bool cant = !pr.playable && !pr.codec.empty() && (pr.codec != "h264" || pr.height > 0);
    if (cant) {  // (grayed out while the helper isn't there)
        st.needsHelper = true;
        st.format = res + "via PC";
    } else if (!pr.container.empty()) {
        st.format = res + pr.container;
    }
}

// ---- source list: sort and filters (settings src*; X on the sources page, or Settings) ----
static const int kRowFilter = -3;
static const int kRowSuggest = -4;  // (a party guest: suggest the video)
static const char* kSrcSortNames[] = {"Best first", "Name A-Z", "Name Z-A", "Most seeders", "Highest resolution",
                                      "Lowest resolution", "By addon"};
static const int kSrcResSteps[] = {0, 240, 360, 480, 720, 1080, 1440, 2160};
static const char* kSrcKindNames[] = {"MP4", "MKV", "HLS (.m3u8)", "YouTube", "AVI", "MOFLEX", "Other / unnamed"};
static const int kSrcKinds = 7;

// Which of kSrcKindNames a source is (from its address, format tag and labels).
static int sourceKind(const Stream& st) {
    if (youtube::isSource(st.url) || st.url.compare(0, 5, "ytdl:") == 0) return 3;
    std::string t = st.format + " " + st.label + " " + st.checked + " " + st.url;
    for (char& c : t) c = (char)toupper((unsigned char)c);
    if (t.find("HLS") != std::string::npos || t.find(".M3U8") != std::string::npos) return 2;
    if (t.find("MOFLEX") != std::string::npos) return 5;
    if (t.find("MP4") != std::string::npos) return 0;
    if (t.find("MKV") != std::string::npos) return 1;
    if (t.find("AVI") != std::string::npos) return 4;
    return 6;
}

// Seeders, also for sources from the checker's cache (only the format tag "P2P N seeds" was kept there).
static int sourceSeeders(const Stream& st) {
    if (st.seeders >= 0 || !st.torrent) return st.seeders;
    size_t p = st.format.find("P2P ");
    return p == std::string::npos ? -1 : atoi(st.format.c_str() + p + 4);
}

static std::string resText(int r) { return r ? std::to_string(r) + "p" : std::string("Any"); }

static std::string sourceFilterSummary(const storage::Settings& se) {
    std::string out = kSrcSortNames[se.srcSort];
    if (se.srcMinRes || se.srcMaxRes) out += ", " + resText(se.srcMinRes) + " to " + resText(se.srcMaxRes);
    if (se.srcFormats != 0x7F) {
        int n = 0;
        for (int k = 0; k < kSrcKinds; ++k) n += (se.srcFormats >> k) & 1;
        out += ", " + std::to_string(n) + " of " + std::to_string(kSrcKinds) + " formats";
    }
    if (se.srcNoHelper) out += ", no helper";
    else if (se.srcHideOff) out += ", hide unavailable";
    if (se.srcNoTorrents) out += ", no torrents";
    return out;
}

// The order the sources show in after the filters (indices into app.streams.accepted). hidden: how many filtered out.
static std::vector<int> sourceOrder(const App& app, bool helper, int& hidden) {
    const storage::Settings& se = app.settings;
    const std::vector<Stream>& all = app.streams.accepted;
    std::vector<int> idx;
    hidden = 0;
    for (size_t i = 0; i < all.size(); ++i) {
        const Stream& st = all[i];
        bool keep = true;
        if (st.needsHelper && (se.srcNoHelper || (se.srcHideOff && !helper))) keep = false;
        if (st.torrent && se.srcNoTorrents) keep = false;
        if (!((se.srcFormats >> sourceKind(st)) & 1)) keep = false;
        if (st.resolution > 0) {  // (none named: shown, the list can't tell)
            if (se.srcMinRes && st.resolution < se.srcMinRes) keep = false;
            if (se.srcMaxRes && st.resolution > se.srcMaxRes) keep = false;
        }
        if (keep) idx.push_back((int)i);
        else ++hidden;
    }
    auto lower = [](std::string s) {
        for (char& c : s) c = (char)tolower((unsigned char)c);
        return s;
    };
    switch (se.srcSort) {
        case 1: case 2: {
            bool az = se.srcSort == 1;
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
                std::string x = lower(all[a].label), y = lower(all[b].label);
                return az ? x < y : x > y;
            });
            break;
        }
        case 3:
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return sourceSeeders(all[a]) > sourceSeeders(all[b]); });
            break;
        case 4:
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return all[a].resolution > all[b].resolution; });
            break;
        case 5:  // unknown resolutions last
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
                int x = all[a].resolution ? all[a].resolution : 1 << 20, y = all[b].resolution ? all[b].resolution : 1 << 20;
                return x < y;
            });
            break;
        case 6:
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return lower(all[a].addonName) < lower(all[b].addonName); });
            break;
        default: break;  // the order fetchStreams gave: direct first, then torrents by seeders, then via PC
    }
    return idx;
}

static void showStreams(App& app) {
    app.view = View::Streams;
    Screen& s = app.screen;
    s = Screen();
    std::vector<std::string> toCheck;
    bool helper = app.settings.pcHelper && pchelper::available();
    app.streamsHelper = helper;
    for (size_t i = 0; i < app.streams.accepted.size(); ++i) {
        Stream& st = app.streams.accepted[i];
        if (st.check && st.checked.empty()) {  // no resolution in its labels: what the app found, after the name
            probe::Result pr;
            if (probe::result(st.url, pr)) applyCheck(app, st, pr);
            else toCheck.push_back(st.url);
        }
    }
    int hidden = 0;
    std::vector<int> order = sourceOrder(app, helper, hidden);
    s.title = app.videoLabel + " - " + std::to_string(order.size()) + " sources" +
              (hidden ? " (" + std::to_string(hidden) + " hidden)" : "");
    if (partySuggestRow(app))
        s.add("Suggest this to the party (the host decides)", "Sends it to " + party::hostName() +
              ", who can add it to the party's queue. Playing a source here instead leaves the party's video.", kRowSuggest);
    s.add("Sort & filter: " + sourceFilterSummary(app.settings),
          "Sort the sources (name, seeders, resolution, addon) and choose which show: a resolution range, formats, "
          "only what the 3DS plays without the PC helper, no torrents, or hiding the grayed-out ones while the helper "
          "isn't there. Saved for every title. A or X here; X anywhere in the list.",
          kRowFilter);
    for (int i : order) {
        Stream& st = app.streams.accepted[i];
        // what the file check found (nothing when it found nothing: the label's resolution stays in the format)
        std::string extra = !st.check || st.checked == "?" ? "" : " [" + (st.checked.empty() ? std::string("checking...") : st.checked) + "]";
        bool off = st.needsHelper && !helper;
        s.add(st.format + "  " + st.label + extra,
              st.addonName + "\n" + st.label + extra + (off ? "\n\nNeeds the PC helper, which isn't running (or is off in Settings)." : ""),
              i);
        s.off.back() = off;
    }
    probe::request(toCheck);
    app.probeSeen = probe::version();
    if (s.rows.size() == 1)
        s.add(hidden ? "All " + std::to_string(hidden) + " sources are hidden by the filters (X to change)."
                     : std::string("No playable sources for this one."),
              "", kRowInfo);
    s.footer = "Rejected " + std::to_string(app.streams.totalRejected) + ":";
    bool first = true;
    for (int v = 1; v < (int)StreamVerdict::VerdictCount; ++v) {
        if (!app.streams.rejected[v]) continue;
        s.footer += std::string(first ? " " : ", ") + std::to_string(app.streams.rejected[v]) + " " + verdictName((StreamVerdict)v);
        first = false;
    }
    if (!app.streams.errors.empty()) s.footer += "\nErrors: " + app.streams.errors.front();
    s.cursor = std::min(app.cursorStreams, s.rows.size() - 1);
    s.hint = "[A] play  [Y] download  [X] sort/filter  SELECT log  [B] back";
}

static void openDropdown(App& app, const std::string& title, std::vector<std::string> options, size_t cursor,
                         std::function<void(App&, size_t)> pick);
static void showSettings(App& app);
static void showCategoriesPage(App& app);
static std::string partyName(const App& app);
static std::string nameColorText(const App& app);

// The Sort & filter menu (a dropdown over the top screen), from the sources page or Settings; it stays open after
// each change, B closes it. The page under it is redrawn with the new choice.
static void openSourceFilters(App& app, size_t cursor = 0) {
    const storage::Settings& se = app.settings;
    auto onOff = [](bool v) { return std::string(v ? "On" : "Off"); };
    std::vector<std::string> opts = {
        std::string("Sort: ") + kSrcSortNames[se.srcSort],
        "Lowest resolution: " + resText(se.srcMinRes),
        "Highest resolution: " + resText(se.srcMaxRes),
        "Hide unavailable (grayed out) sources: " + onOff(se.srcHideOff),
        "No helper (only what the 3DS plays alone): " + onOff(se.srcNoHelper),
        "No torrents: " + onOff(se.srcNoTorrents),
    };
    for (int k = 0; k < kSrcKinds; ++k) opts.push_back(std::string("   ") + (((se.srcFormats >> k) & 1) ? "[x] " : "[ ] ") + kSrcKindNames[k]);
    opts.push_back("Reset all");
    auto refresh = [](App& a, size_t at) {
        storage::saveSettings(a.settings);
        if (a.view == View::Streams) {
            a.cursorStreams = 0;
            showStreams(a);
        } else if (a.view == View::Settings) {
            showSettings(a);
        }
        openSourceFilters(a, at);
    };
    openDropdown(app, "Sort & filter sources (B closes)", opts, cursor, [refresh](App& a, size_t i) {
        storage::Settings& s = a.settings;
        auto resMenu = [refresh](App& b, const std::string& title, int* value, size_t back) {
            std::vector<std::string> o;
            size_t at = 0;
            for (size_t k = 0; k < sizeof kSrcResSteps / sizeof *kSrcResSteps; ++k) {
                if (kSrcResSteps[k] == *value) at = k;
                o.push_back(k == 0 ? std::string("No limit") : resText(kSrcResSteps[k]));
            }
            openDropdown(b, title, o, at, [refresh, value, back](App& c, size_t k) {
                *value = kSrcResSteps[k];
                // (a range the wrong way round: the other end follows)
                if (c.settings.srcMinRes && c.settings.srcMaxRes && c.settings.srcMinRes > c.settings.srcMaxRes) {
                    if (value == &c.settings.srcMinRes) c.settings.srcMaxRes = *value;
                    else c.settings.srcMinRes = *value;
                }
                refresh(c, back);
            });
        };
        switch (i) {
            case 0: {
                std::vector<std::string> o(kSrcSortNames, kSrcSortNames + 7);
                openDropdown(a, "Sort sources", o, s.srcSort, [refresh](App& c, size_t k) {
                    c.settings.srcSort = (int)k;
                    refresh(c, 0);
                });
                return;
            }
            case 1: resMenu(a, "Lowest resolution", &s.srcMinRes, 1); return;
            case 2: resMenu(a, "Highest resolution", &s.srcMaxRes, 2); return;
            case 3: s.srcHideOff = !s.srcHideOff; break;
            case 4: s.srcNoHelper = !s.srcNoHelper; break;
            case 5: s.srcNoTorrents = !s.srcNoTorrents; break;
            default:
                if (i < 6 + (size_t)kSrcKinds) {
                    int bit = 1 << (int)(i - 6);
                    if ((s.srcFormats & ~bit) == 0 && (s.srcFormats & bit)) {
                        a.status = "At least one format must stay on.";
                        break;
                    }
                    s.srcFormats ^= bit;
                } else {  // reset
                    storage::Settings d;
                    s.srcSort = d.srcSort, s.srcMinRes = d.srcMinRes, s.srcMaxRes = d.srcMaxRes, s.srcFormats = d.srcFormats;
                    s.srcHideOff = d.srcHideOff, s.srcNoHelper = d.srcNoHelper, s.srcNoTorrents = d.srcNoTorrents;
                }
                break;
        }
        refresh(a, i);
    });
}

static void showGenres(App& app) {
    app.view = View::Genres;
    const Catalog& c = app.catalogs[app.catalogIndex];
    Screen& s = app.screen;
    s = Screen();
    s.title = c.name + " - genre";
    if (!c.genreRequired) s.add("All", "No filter", -100);
    for (size_t i = 0; i < c.genres.size(); ++i) s.add(c.genres[i], c.name + "\nGenre: " + c.genres[i], (int)i);
}

// Settings has pages: the main one, Addons, and a list of addons to add (official, community, internet).
enum class SettingsPage { Main, Addons, Browse, Categories, Offline, Themes, ThemeLoad, ThemeEdit, Party };  // (Offline: the Offline tab's page)
static bool s_playingOffline = false;  // the video playing is a downloaded one (offline.h)
static void showOfflinePage(App& app);
static SettingsPage s_settingsPage = SettingsPage::Main;
static size_t s_mainSettingsCursor = 0;  // the main page's row while on the Addons pages
static void showAddonsPage(App& app);
static void showBrowsePage(App& app);

static void showThemesPage(App& app);
static void showThemeLoadPage(App& app);
static void showThemeEditPage(App& app);
static void showPartyPage(App& app);
// Settings in groups that open and close. Each group lists its settings by their row number (the number
// settingsInput acts on); a row not listed goes to the last group. A (or Left/Right) on a group's name opens or
// closes it.
static const int kRowSection = -100;  // group k: kRowSection - k
struct SettingsGroup {
    const char* name;
    std::vector<int> rows;
};
static const std::vector<SettingsGroup>& settingsGroups() {
    static const std::vector<SettingsGroup> g = {
        {"Video and audio", {14, 59, 1, 11, 12, 35, 13, 18, 20, 21, 3, 70, 71, 74, 73, 72}},
        {"Subtitles and language", {2, 9, 10, 19}},
        {"3D", {24, 51, 25, 26, 23}},
        {"Screen and customization", {53, 37, 52, 31, 27, 22, 17}},
        {"Navigation", {55, 56, 58, 57}},
        {"Shorts", {38, 39}},
        {"Sources and addons", {34, 36, 0, 4}},
        {"PC helper", {8, 28, 29, 30, 15}},
        {"Account and more", {60, 61, 6, 54, 5, 16, 50, 7}},
    };
    return g;
}
static std::vector<bool> s_settingsOpen;

// The page as built (every row) put into its groups: a group's name, then its rows when open.
static void groupSettings(Screen& s) {
    const std::vector<SettingsGroup>& groups = settingsGroups();
    if (s_settingsOpen.size() != groups.size()) s_settingsOpen.assign(groups.size(), false);
    std::vector<int> groupOf(s.rows.size(), (int)groups.size() - 1);
    std::vector<int> order(s.rows.size(), 1000);
    for (size_t r = 0; r < s.rows.size(); ++r)
        for (size_t k = 0; k < groups.size(); ++k)
            for (size_t i = 0; i < groups[k].rows.size(); ++i)
                if (groups[k].rows[i] == s.refs[r]) groupOf[r] = (int)k, order[r] = (int)i;
    Screen n;
    n.title = s.title;
    n.hint = s.hint;
    for (size_t k = 0; k < groups.size(); ++k) {
        std::vector<size_t> mine;
        for (size_t r = 0; r < s.rows.size(); ++r)
            if (groupOf[r] == (int)k) mine.push_back(r);
        if (mine.empty()) continue;
        std::stable_sort(mine.begin(), mine.end(), [&](size_t a, size_t b) { return order[a] < order[b]; });
        std::string names;  // what's in it, for the bottom screen
        for (size_t r : mine) {
            std::string name = s.rows[r];
            size_t c = name.find(':');
            if (c != std::string::npos) name.resize(c);
            while (!name.empty() && name[0] == ' ') name.erase(0, 1);
            names += (names.empty() ? "" : ", ") + name;
        }
        const bool open = s_settingsOpen[k];
        n.add(std::string(open ? "[-] " : "[+] ") + groups[k].name, std::string(open ? "A: close. " : "A: open. ") + names + ".",
              kRowSection - (int)k);
        if (!open) continue;
        for (size_t r : mine) {
            n.add("     " + s.rows[r], s.details[r], s.refs[r], s.posters[r], s.good[r]);
            n.off.back() = s.off[r];
        }
    }
    s = std::move(n);
}

static void showSettings(App& app) {
    if (s_settingsPage == SettingsPage::Party) return showPartyPage(app);
    if (s_settingsPage == SettingsPage::Themes) return showThemesPage(app);
    if (s_settingsPage == SettingsPage::ThemeLoad) return showThemeLoadPage(app);
    if (s_settingsPage == SettingsPage::ThemeEdit) return showThemeEditPage(app);
    if (s_settingsPage == SettingsPage::Addons) return showAddonsPage(app);
    if (s_settingsPage == SettingsPage::Browse) return showBrowsePage(app);
    if (s_settingsPage == SettingsPage::Categories) return showCategoriesPage(app);
    if (s_settingsPage == SettingsPage::Offline) return showOfflinePage(app);
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title == "Settings" ? s.cursor : 0;
    s = Screen();
    s.title = "Settings";
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    auto onOff = [](bool v) { return std::string(v ? "On" : "Off"); };
    s.add("Only show titles with playable sources: " + onOff(app.settings.onlyPlayable),
          "Lists show only movies, series and episodes that have a source this 3DS can play. Off: everything, marked + (playable) or x (none).", 0);
    if (n3ds)  // an Old 3DS has no H.264 decoder chip: nothing to choose
        s.add("Hardware video decoding: " + onOff(app.settings.hardwareDecoding),
              "Uses the New 3DS H.264 decoder (needed for 720p). Turn off if video looks wrong. YouTube played by the 3DS itself never uses it.", 1);
    s.add("Subtitles: " + std::string(app.settings.subtitleLang.empty() ? "Off" : app.settings.subtitleLang),
          "Subtitle language picked automatically when a video starts (left/right or A to change). Y turns subtitles on/off while "
          "playing. Picked by hand while an episode plays, that series' next episodes keep it.", 2);
    s.add("Audio language: " + std::string(app.settings.audioLang.empty() ? "The video's default" : app.settings.audioLang),
          "Audio track picked when a video has several languages. SELECT while playing switches tracks; a series' next "
          "episodes keep what was picked in one.", 9);
    s.add(std::string("Subtitle size: ") + kSubSizeNames[app.settings.subSize], "Text size of subtitles.", 10);
    s.add(std::string("Picture: ") + kPictureNames[app.settings.pictureMode],
          "Fit shows the whole picture; Fill fills the screen and cuts the edges; Stretch fills it and distorts; "
          "Original shows one video pixel per screen pixel.", 11);
    s.add(std::string("Flip picture: ") + kFlipNames[app.settings.flip], "Use if videos show upside down or mirrored.", 12);
    s.add(std::string("Turn picture: ") + kRotateNames[app.settings.rotate],
          "Turns the video on the screen, for watching with the console held sideways, like a book: a vertical "
          "video (TikTok, Shorts, Reels) then fills the screen's height. Quarter turn right: hold the console with "
          "the hinge on the right (the bottom screen on the right); quarter turn left: the hinge on the left. Also in "
          "the playback options (SELECT).",
          35);
    s.add("Info on the video: " + onOff(app.settings.showInfo),
          "Title bar and messages over the video. Off: full screen picture (info still shows when paused).", 13);
    {
        static const char* skipNames[] = {"A button (R)", "Skipped by itself", "Off"};
        static const char* nextNames[] = {"At the credits, then by itself", "Only the button (R)", "Off"};
        s.add(std::string("Skip intros: ") + skipNames[app.settings.skipIntro],
              "Series' intros: a Skip intro button while one plays (R or a tap), or skipped by itself. The times come from "
              "TheIntroDB, IntroDB and AniSkip (anime); episodes they don't know have none.", 70);
        s.add(std::string("Next episode: ") + nextNames[app.settings.nextEpisode],
              "When the credits begin (the last 30 seconds if their time isn't known), a Next episode button (R or a tap). "
              "At the credits, then by itself: the next starts a little after the button shows (A: stay; then it starts when "
              "the episode ends), with a source like the last one.", 71);
        if (app.settings.nextEpisode == 0)
            s.add("    ... starts after: " + std::to_string(app.settings.nextWait) + " s",
                  "How long the Next episode button waits before the next episode starts by itself (A or a pause stops it).", 74);
    }
    s.add(std::string("Browsing while a video plays, hidden: ") + (app.settings.bgSound ? "Its sound plays on" : "Muted"),
          "Hold START while a video plays to use the app with the video playing on the top screen (START: back to it). "
          "Hold START again to hide the video: its sound plays on, or it is muted.", 72);
    s.add("YouTube autoplay: " + onOff(app.settings.ytAutoplay),
          "When a YouTube video ends, the next one (its first related video) plays; near the end an Up next button shows it (R or a tap).", 73);
    s.add("Volume: " + std::to_string((int)lround(app.settings.volume * 100)) + "%",
          "Starting volume. Above 100% amplifies quiet videos (up to 400%).", 14);
    s.add("Brightness: " + brightnessText(app.settings.brightness),
          "The whole app's brightness, darkest on the left: Extra dim 5-1 (darker than the console goes), the "
          "console's own setting in the middle, then Level 1-5 (the console's levels). Also in the playback options (SELECT).", 18);
    s.add("Subtitle background: " + onOff(app.settings.subBackground),
          "Dark box behind subtitles. Off: outlined text straight on the video.", 19);
    s.add("Trailers on title pages: " + onOff(app.settings.autoTrailers),
          "Plays the trailer behind a title's page (sound: X or the speaker). Straight from YouTube, or through the PC helper when it is running.",
          21);
    s.add(std::string("Ambient light: ") + kAmbientNames[app.settings.ambient],
          "When a video doesn't fill the screen, the black bars glow with the colours at the picture's edges, "
          "like the lights behind some TVs. Left/right: off, subtle, medium, strong.", 20);
    s.add("Your name: " + partyName(app),
          "What others see beside your chat messages and reactions in watch parties. Empty: the console's name.", 60);
    s.add("Your name's colour: " + nameColorText(app), "The colour of your name in watch party chats, as others see it.", 61);
    s.add("YouTube resolution: " + ytHeightText(app),
          "The version of YouTube videos to play. The 3DS plays up to 480p itself (the Old 3DS 360p, and it asks about 240p when a video lags); through the PC "
          "helper any: it shrinks it to the screen, so a larger version comes out sharper (more to download on the PC). "
          "Also in the player's options (SELECT).", 59);
    s.add("2D to 3D videos: " + onOff(app.settings.to3d),
          "Videos through the PC helper come in 3D (raise the 3D slider): the PC estimates each picture's depth "
          "on its graphics card. The first time, the PC downloads what it needs (about 70 MB). Now: " +
              pchelper::sbsText() + ".",
          24);
    if (app.settings.to3d) {
        s.add("   Vertical videos in 3D: " + onOff(app.settings.to3dVertical),
              "Off: videos taller than wide (Shorts, phone videos) play in 2D, as they are. On: they come in 3D too "
              "(each eye is fitted to the wide screen).", 51);
        pchelper::Depth dp = pchelper::depth();
        auto name = [](int t) { return t == 0 ? std::string("MiDaS") : t > 0 ? "Distill " + std::to_string(t) : std::string("?"); };
        std::string pick = dp.autoPick ? "Auto (" + (dp.best >= 0 ? name(dp.best) : std::string("not tested: Distill 392")) + ")"
                                       : name(dp.model);
        s.add("   Depth model: " + pick,
              "How the PC estimates depth. MiDaS: lightest, for slow PCs. Distill 322 / 392 / 448: finer depth, each "
              "needs more of the graphics card. Auto: the one the speed test picked. Left/right or A to change "
              "(a model not on the PC yet is downloaded, ~95 MB).",
              25);
        s.add(dp.testing.empty() ? "   Test this PC's speed" : "   Testing: " + dp.testing + "...",
              "Downloads every model (~330 MB the first time) and times each on the PC's graphics card; Auto then "
              "uses the finest one that keeps up with video. " +
                  (dp.results.empty() ? std::string("Not tested yet.") : "Last test: " + dp.results + "."),
              26);
    }
    if (head::available())
        s.add("Face tracking 3D tilt: " + onOff(app.settings.faceTilt),
              "On the home screens the picked poster turns to face you, using the inner camera's face tracking "
              "(the same as the 3D's super-stable mode).", 23);
    if (wideSupported())
        s.add("800px mode: " + onOff(app.settings.wide800),
              "The top screen shows 800 pixels across instead of 400: sharper writing, posters and video everywhere. "
              "It's a 2D mode: raising the 3D slider switches back to 3D while it's up.", 31);
    static const char* const kTurnNames[5] = {"Landscape", "Portrait (top screen left)", "Portrait (top screen right)",
                                              "Automatic", "Upside down"};
    s.add(std::string("Screen orientation: ") + kTurnNames[std::min(4, std::max(0, app.settings.uiTurn))],
          "Turns the whole app. Portrait: hold the console sideways like a book, as a phone is held upright (good for "
          "Shorts). Upside down: the hinge at the bottom. Automatic: turns by itself when you turn the console, like "
          "a phone (all four ways). 3D and the 800px mode pause while turned. Left/right or A to change.", 37);
    s.add("Themes: " + app.settings.theme,
          "The app's colours: pick a built-in theme or make your own (New theme), and load the ones you made.", 53);
    s.add(std::string("Bottom screen: ") + (app.settings.bottomInfo ? "the picked title's details" : "the page goes on"),
          "The page goes on: the Board, the poster pages and YouTube's lists carry on from the top screen to the bottom "
          "one. The picked title's details: the bottom screen shows the one picked instead (turned, and on YouTube).",
          52);
    {
        static const char* const kStick[3] = {"scroll", "cursor (A clicks)", "nothing"};
        const char* what = "Scroll: moves through lists as the D-pad does. Cursor: a pointer on the bottom screen; A "
                           "presses whatever it is on, as a tap would. It hides when the D-pad, the touch screen or "
                           "scrolling is used, and shows again when the stick moves it.";
        if (!applog::oldConsole()) {
            s.add(std::string("Circle Pad: ") + kStick[app.settings.circlePad % 3], what, 55);
            s.add(std::string("C-stick: ") + kStick[app.settings.cStick % 3], what, 56);
            s.add("Pointer speed: " + std::to_string(app.settings.cursorSpeed) + " / 10",
                  "How fast the cursor moves for a stick set to cursor (5: as it came). Left/Right change it.", 58);
        }
        const bool cal = !app.settings.calCircle.empty() || !app.settings.calCstick.empty();
        s.add(std::string("Calibrate the sticks") + (cal ? "  (calibrated)" : ""),
              "Centre, then how far each stick reaches: for a stick that drifts or doesn't reach the edges. On the "
              "page: X clears the calibration.", 57);
    }
    s.add("Shorts touch gestures: " + onOff(app.settings.gestures),
          "In YouTube Shorts: swipe up on the bottom screen for the next Short, down for the previous one, tap to "
          "pause, double tap to like. Help is shown until you have used each one.", 38);
    s.add("   Show the gesture help again", "Shows the Shorts gesture help the next time you watch Shorts.", 39);
    s.add(std::string("Poster size: ") + kPosterSizeNames[app.settings.posterSize],
          "Size of the posters in the home screen's rows. Large: under 3 across, with a peek at the next row.", 27);
    s.add(std::string("Text size: ") + kFontNames[app.settings.fontSize],
          "Size of the writing everywhere in the app (subtitles have their own size).", 22);
    s.add("Menu sounds: " + onOff(app.settings.uiSounds), "Clicks and chimes in the menus, and the intro tune.", 17);
    s.add("Resume where I left off: " + onOff(app.settings.autoResume), "Start videos where you stopped watching them.", 3);
    s.add("Hide sources with unnamed audio: " + onOff(app.settings.requireKnownAudio),
          "Only list sources whose labels name AAC, AC3, E-AC3, MP3 or WAV audio.", 4);
    s.add("Sources: " + sourceFilterSummary(app.settings),
          "How a title's sources are sorted and which show: resolution range, formats, no torrents, only what the 3DS "
          "plays without the PC helper, or hiding the grayed-out ones while it isn't there. A opens it (also X on a "
          "sources page).",
          36);
    s.add("Addons: " + std::to_string(app.addons.size()) +
              (app.authKey.empty() ? " on this 3DS" : app.settings.addonSync ? ", in sync with your account" : ", kept on this 3DS"),
          "See and remove your addons, add more (by link, from Stremio's official and community lists, or from 500+ "
          "on the internet), and choose whether changes go to your Stremio account or stay on this 3DS.",
          34);
    {
        std::string pc = !app.settings.pcHelper ? "Off" : pchelper::available() ? "On (found " + pchelper::name() + ")"
                         : pchelper::foundNoFFmpeg() ? "On (found, needs FFmpeg: type T in its window)"
                                                     : "On (not found)";
        s.add("PC helper: " + pc,
              "Run " APP_NAME " Helper on a PC on the same Wi-Fi: it downloads torrents and converts any video (up to 1080p, "
              "any format) for the 3DS. The 3DS finds it by itself. Off: only sources the 3DS plays alone.",
              8);
        if (app.settings.pcHelper) {
            std::string via = !app.settings.loadViaHelper ? "Off"
                              : !pchelper::available()    ? "On (PC helper not found)"
                              : !pchelper::canProxy()     ? "On (update the PC helper)"
                                                          : "On";
            s.add("   Load through the PC helper: " + via,
                  "Addon lists, titles and pictures are fetched by the PC and sent to the 3DS already shrunk to the size "
                  "it shows them, and kept on the PC for next time: pages fill in faster. Also lets the 3DS use "
                  "addons on that PC (Local Files). If the PC goes away, the 3DS loads them itself again.",
                  28);
            if (applog::oldConsole())
                s.add(std::string("   Old 3DS video format: ") + (app.settings.oldVideo == 1 ? "MPEG-2" : "MobiClip"),
                      "How the PC sends video to this Old 3DS (its processor is too slow for the usual H.264). "
                      "MobiClip: Nintendo's own 3DS video format, as Big Top sends it; sharp, light on Wi-Fi, but "
                      "no subtitle tracks from inside the video. MPEG-2: simpler, keeps subtitle tracks, needs "
                      "more Wi-Fi.",
                      29);
            s.add("   Video bitrate: " + (app.settings.videoKbps ? std::to_string(app.settings.videoKbps) + " kbit/s" : std::string("Auto")),
                  "How much data a second the PC's video gets (3D: 1.4 times this). Higher: sharper, needs a "
                  "stronger Wi-Fi signal. Lower: softer, but plays on weak Wi-Fi and is lighter for an Old 3DS to "
                  "decode. Auto: the PC's usual choice. MobiClip has no exact bitrate (it sets a quality): this is "
                  "its average. Takes effect the next time a video starts.",
                  30);
        }
    }
    s.add("Clear watch history", "Forget all positions in Continue watching.", 5);
    s.add("View the log", "What the app has written in its log since it started (on the 3DS only): why a source "
          "failed, what the PC helper said. Also SELECT on a title's sources list.", 50);
    s.add(app.authKey.empty() ? "Sign in" : "Sign out",
          app.authKey.empty() ? "Use your Stremio account's addons." : "Remove the saved sign-in from this 3DS.", 6);
    s.add("About",
          APP_NAME " " APP_VERSION " (GPL-3.0)\nPlays videos with FFmpeg (ffmpeg.org), under the LGPL v2.1. Contains data from IntroDB.\n"
          "Not affiliated with Stremio.\nA: the credits and licences.", 7);
    s.hint = "[A] change / open  Left/Right cycle  [B] back";
    groupSettings(s);
    s.cursor = std::min(cursor, s.rows.size() - 1);
}

// ---- loading (all as background jobs) ----

static const char* kAddonsFile = APP_DIR "/addons.json";

static void applyAddons(App& app, std::vector<Addon> addons) {
    app.addons = std::move(addons);
    addonsChanged(app);
}

static void addonsChanged(App& app) {
    app.catalogs = listCatalogs(app.addons);
    app.searchAvailable = hasSearch(app.addons);
    app.catalogCache.clear();
    s_checker.setAddons(app.addons.shared(), app.settings.requireKnownAudio, app.helperMode);
}

// Starts from the addon list saved last time (instant) and refreshes it from
// the account in the background; with nothing saved, waits for the account.
static bool localAddons(const App& app);
static const char* const kConsoleAddonsPath = APP_DIR "/console_addons.json";

static void loadAddons(App& app) {
    // Not synced with an account: the 3DS's own list (Settings > Addons), once there is one.
    const bool local = localAddons(app);
    if (local) {
        std::vector<Addon> mine;
        if (addonsFromJson(storage::readFile(kConsoleAddonsPath), mine)) {
            applyAddons(app, std::move(mine));
            app.cursorHome = 0;
            app.status.clear();
            showHome(app);
            return;
        }
    }
    std::string savedText = storage::readFile(kAddonsFile);
    std::string savedFor = savedText.empty() ? "" : savedText.substr(0, savedText.find('\n'));
    std::string account = "account:" + std::to_string(std::hash<std::string>()(app.authKey));
    std::vector<Addon> saved;
    bool haveSaved = savedFor == account && addonsFromJson(savedText.substr(savedFor.size()), saved);
    if (haveSaved) {
        applyAddons(app, std::move(saved));
        app.cursorHome = 0;
        app.status.clear();
        showHome(app);
    }

    struct R { std::vector<Addon> addons; bool ok = false; std::string err; };
    R* r = new R();
    std::string key = app.authKey;
    auto work = [r, key] { r->ok = key.empty() ? fetchDefaultAddons(r->addons, r->err) : fetchAccountAddons(key, r->addons, r->err); };
    auto finish = [r, &app, account, haveSaved, savedText](bool canceled) {
        bool sameAccount = account == "account:" + std::to_string(std::hash<std::string>()(app.authKey));
        if (!canceled && sameAccount) {
            if (!r->ok) {
                if (!haveSaved) {
                    app.status = "Could not load addons: " + r->err;
                    showSignIn(app);
                }
            } else {
                // the 3DS's own list starts as a copy of this one
                if (localAddons(app) && storage::readFile(kConsoleAddonsPath).empty())
                    storage::writeFile(kConsoleAddonsPath, addonsToJson(r->addons));
                std::string text = account + "\n" + addonsToJson(r->addons);
                if (text != savedText) {
                    storage::writeFile(kAddonsFile, text);
                    if (!haveSaved || app.view == View::Home || app.view == View::SignIn) {
                        applyAddons(app, std::move(r->addons));
                        app.cursorHome = 0;
                        app.status = haveSaved ? "Addons updated." : "";
                        showHome(app);
                    } else {
                        // Browsing a list: switch when back on the home screen.
                        app.pendingAddons = std::move(r->addons);
                        app.hasPendingAddons = true;
                    }
                }
            }
        }
        delete r;
    };
    bool started = haveSaved ? startJob(s_addonJob, "Updating your addons", work, finish) : runJob("Loading your addons", work, finish);
    if (!started) delete r;
}

static std::string catalogKey(const App& app) {
    const Catalog& c = app.catalogs[app.catalogIndex];
    return std::to_string(c.addon) + "|" + c.type + "|" + c.id + "|" + app.genre;
}

static void cancelBackground() {
    if (!s_bgJob) return;
    s_canceled.push_back(s_bgJob);
    s_bgJob = nullptr;
}

// The catalogs left keep their first page (the Board's rows come from it); what was scrolled through past it goes
// once it adds up (a list can be 60 pages; every one opened was kept). Opened again, the pages come back from the SD
// card's cache as they're scrolled to.
static void trimCatalogs(App& app, const std::string& keep) {
    static const size_t kFirst = 100, kMost = memwatch::tight() ? 600 : 2000, kLists = 80;
    size_t titles = 0;
    for (const auto& kv : app.catalogCache)
        if (kv.first != keep) titles += kv.second.items.size();
    if (titles > kMost)
        for (auto& kv : app.catalogCache) {
            CatalogList& l = kv.second;
            if (kv.first == keep || l.pages <= 1 || l.items.size() <= kFirst) continue;
            l.items.erase(l.items.begin() + kFirst, l.items.end());
            l.items.shrink_to_fit();
            l.pages = 1;
            l.more = true;
        }
    // (the lists of a genre only Discover shows)
    for (auto it = app.catalogCache.begin(); app.catalogCache.size() > kLists && it != app.catalogCache.end();)
        it = it->first != keep && it->first.back() != '|' ? app.catalogCache.erase(it) : std::next(it);
}

// Opens a catalog instantly with what's already loaded; pages are fetched in
// the background (append=true adds the next one) and remembered.
static void loadCatalog(App& app, bool append) {
    const Catalog c = app.catalogs[app.catalogIndex];
    std::string key = catalogKey(app);
    if (!append) trimCatalogs(app, key);
    CatalogList& list = app.catalogCache[key];
    if (!append) {
        app.listKey = key;
        app.items = list.items;
        app.moreAvailable = list.more;
        app.itemsSource = ItemsSource::Catalog;
        app.itemsTitle = c.name + (app.genre.empty() ? "" : " - " + app.genre);
        app.itemRef = 0;
        app.status.clear();
        cancelBackground();  // a page of another list
        showItems(app);
        if (list.loaded) return;  // already have pages; more follow automatically
    }
    if (s_bgJob) return;
    struct R { std::vector<MetaItem> page; bool ok = false; std::string err; };
    R* r = new R();
    std::string genre = app.genre;
    int skip = (int)list.items.size();
    auto addons = app.addons.shared();  // (the list may be replaced meanwhile)
    auto work = [r, c, genre, skip, addons] { r->ok = fetchCatalog(*addons, c, genre, skip, r->page, r->err); };
    auto finish = [r, &app, key, c](bool canceled) {
        auto it = app.catalogCache.find(key);
        if (!canceled && it != app.catalogCache.end()) {
            CatalogList& l = it->second;
            if (!r->ok) {
                l.more = false;
                if (app.listKey == key) app.status = "Catalog failed: " + r->err;
            } else {
                size_t before = l.items.size();
                for (MetaItem& m : r->page) {
                    bool dup = false;
                    for (const MetaItem& o : l.items)
                        if (o.id == m.id) { dup = true; break; }
                    if (!dup) l.items.push_back(m);
                }
                l.more = c.hasSkip && l.items.size() > before;
                l.loaded = true;
                ++l.pages;
            }
            if (app.listKey == key && app.itemsSource == ItemsSource::Catalog) {
                app.items = l.items;
                app.moreAvailable = l.more;
                keepPicked(app);  // (it went back to where it was at the last answer)
                if (app.view == View::Items) showItems(app);
            }
        }
        delete r;
    };
    if (!runBackground(append ? "Loading more titles" : "Loading " + c.name, work, finish)) delete r;
    else if (app.view == View::Items) keepPicked(app), showItems(app);
}

static void openList(App& app, ItemsSource src, const std::string& title, std::vector<MetaItem> items);
static void openItem(App& app, const MetaItem& item);

static std::vector<std::string> s_boardLoading;  // the lists (catalogKeyFor) being downloaded for the Board now

// Loads the Board rows near the cursor: two catalog pages at once on a New 3DS (one at a time filled the Board
// slowly, each addon's answer taking 1-4 s, mostly waiting), one on an Old 3DS (its TLS handshakes are the slow
// part). The very first one alone: it's the big card and the first row, and a second connection at the same time
// makes it later. Each list once: the card and the first row are the same one, and were downloaded side by side,
// everything else waiting for both (the builds of 09:37 to 22:26: 7 s to the first titles, 4 before).
static void boardLoad(App& app) {
    if (app.view != View::Home) return;
    static const bool o3ds = memwatch::tight();
    auto freeSlot = [&app]() -> Job** {
        if (!s_boardJob && !s_boardJob2) return &s_boardJob;
        if (o3ds || (s_boardJob && s_boardJob2)) return nullptr;
        for (const BoardRow& r : app.board)
            if (!r.history && r.loaded) return s_boardJob ? &s_boardJob2 : &s_boardJob;
        return nullptr;
    };
    Job** slot = freeSlot();
    if (!slot) return;
    size_t order[] = {app.boardRow, app.boardRow + 1, app.boardRow + 2, app.boardRow + 3, app.boardRow - 1};
    for (size_t idx : order) {
        if (idx >= app.board.size()) continue;
        BoardRow& row = app.board[idx];
        if (row.history || row.loaded || row.loading || row.failed) continue;
        const Catalog c = app.catalogs[row.catalog];
        std::string key = catalogKeyFor(c, "");
        auto cached = app.catalogCache.find(key);
        if (cached != app.catalogCache.end() && cached->second.loaded) {
            row.items = cached->second.items;
            row.loaded = true;
            continue;
        }
        row.loading = true;
        if (std::find(s_boardLoading.begin(), s_boardLoading.end(), key) != s_boardLoading.end()) continue;  // (another row's)
        struct R { std::vector<MetaItem> page; bool ok = false; std::string err; };
        R* r = new R();
        auto addons = app.addons.shared();
        const std::string title = row.title;
        const u64 asked = osGetTime();
        auto work = [r, c, addons] { r->ok = fetchCatalog(*addons, c, "", 0, r->page, r->err); };
        auto finish = [r, &app, key, c, title, asked](bool canceled) {
            s_boardLoading.erase(std::remove(s_boardLoading.begin(), s_boardLoading.end(), key), s_boardLoading.end());
            if (!canceled) applog::log("home: \"%s\" %s %llu ms after it was asked for", title.c_str(), r->ok ? "there" : "failed", osGetTime() - asked);
            for (BoardRow& b : app.board) {
                // (by its catalog, not its title: two addons can both have "Popular - Movies", and both rows showed the
                // titles of whichever came last)
                if (b.history || b.catalog >= app.catalogs.size() || catalogKeyFor(app.catalogs[b.catalog], "") != key) continue;
                b.loading = false;
                if (canceled) break;
                if (r->ok) {
                    b.items = r->page;
                    b.loaded = true;
                } else {
                    b.failed = true;
                }
            }
            if (!canceled && r->ok) {
                CatalogList& l = app.catalogCache[key];
                if (!l.loaded) {
                    l.items = r->page;
                    l.loaded = true;
                    l.pages = 1;
                    l.more = c.hasSkip && !r->page.empty();
                }
            }
            delete r;
        };
        if (!startJob(*slot, "Loading " + title, work, finish)) {
            delete r;
            return;
        }
        s_boardLoading.push_back(key);
        slot = freeSlot();
        if (!slot) return;
    }
}

static bool inLibrary(const App& app, const std::string& id) {
    for (const MetaItem& m : app.library)
        if (m.id == id) return true;
    return false;
}

// The Library tab's list: app.library filtered by type and sorted.
static void showLibrary(App& app) {
    std::vector<MetaItem> items;
    for (const MetaItem& m : app.library) {
        if (!app.libraryType.empty() && m.type != app.libraryType) continue;
        if (hiddenAdultTitle(app.addons, m)) continue;  // (Show NSFW content off)
        if (app.librarySort == 4 && !m.watched) continue;
        if (app.librarySort == 5 && m.watched) continue;
        items.push_back(m);
    }
    auto lower = [](std::string s) {
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        return s;
    };
    switch (app.librarySort) {
        case 1: std::stable_sort(items.begin(), items.end(), [&](const MetaItem& a, const MetaItem& b) { return lower(a.name) < lower(b.name); }); break;
        case 2: std::stable_sort(items.begin(), items.end(), [&](const MetaItem& a, const MetaItem& b) { return lower(a.name) > lower(b.name); }); break;
        case 3: std::stable_sort(items.begin(), items.end(), [](const MetaItem& a, const MetaItem& b) { return a.timesWatched > b.timesWatched; }); break;
        default: std::stable_sort(items.begin(), items.end(), [](const MetaItem& a, const MetaItem& b) { return a.lastWatched > b.lastWatched; }); break;
    }
    int keep = app.view == View::Items && app.tab == Tab::Library ? app.itemRef : 0;
    app.tab = Tab::Library;
    openList(app, ItemsSource::Library, "Library", std::move(items));
    app.itemRef = keep;
    showItems(app);
    if (!app.libraryLoaded && !s_libJob) app.status = "Loading your library...";
    else if (app.library.empty()) app.status = "Your library is empty. X on a title adds it.";
}

// Loads the account library in the background (Continue watching, Library tab, X).
static void loadLibrary(App& app) {
    if (app.authKey.empty() || s_libJob) return;
    struct R { std::vector<MetaItem> items; bool ok = false; std::string err; };
    R* r = new R();
    std::string key = app.authKey;
    auto work = [r, key] { r->ok = fetchLibrary(key, r->items, r->err); };
    auto finish = [r, &app](bool canceled) {
        if (!canceled && r->ok) {
            app.library = std::move(r->items);
            app.libraryLoaded = true;
            if (app.view == View::Home) buildBoard(app);
            if (app.view == View::Items && app.tab == Tab::Library) {
                app.status.clear();
                showLibrary(app);
            }
        } else if (!canceled && app.tab == Tab::Library) {
            app.status = "Library failed: " + r->err;
        }
        delete r;
    };
    if (!startJob(s_libJob, "Loading your library", work, finish)) delete r;
}

// X: add the title to the account library, or remove it.
static void toggleLibrary(App& app, const MetaItem& m) {
    if (app.authKey.empty()) { app.status = "Sign in to use a library."; return; }
    if (s_libJob) { app.status = "Library busy, try again in a moment."; return; }
    bool add = !inLibrary(app, m.id);
    struct R { bool ok = false; std::string err; };
    R* r = new R();
    std::string key = app.authKey;
    MetaItem item = m;
    auto work = [r, key, item, add] { r->ok = librarySet(key, item, add, r->err); };
    auto finish = [r, &app, item, add](bool canceled) {
        if (!canceled) {
            if (!r->ok) {
                app.status = "Library: " + r->err;
            } else {
                if (add) {
                    app.library.insert(app.library.begin(), item);
                } else {
                    for (size_t i = 0; i < app.library.size(); ++i)
                        if (app.library[i].id == item.id) { app.library.erase(app.library.begin() + i); break; }
                }
                app.status = (add ? "Added to library: " : "Removed from library: ") + item.name;
                if (app.view == View::Items && app.tab == Tab::Library) showLibrary(app);
            }
        }
        delete r;
    };
    app.status = add ? "Adding to library..." : "Removing from library...";
    if (!startJob(s_libJob, add ? "Adding to library" : "Removing from library", work, finish)) delete r;
}

// X on Continue watching: out of it (pressed twice, so one slip doesn't lose a position). The positions on this 3DS
// are forgotten; on the account the position goes back to 0, as the Stremio apps' "remove" does, so it doesn't come
// back from there.
static void removeFromContinue(App& app, const MetaItem item) {  // (a copy: m may point into the row it edits)
    const MetaItem& m = item;
    static std::string armed;
    static u64 armedUntil = 0;
    if (armed != m.id || osGetTime() > armedUntil) {
        armed = m.id;
        armedUntil = osGetTime() + 3000;
        app.status = "Press X again to remove " + m.name + " from Continue watching";
        return;
    }
    armed.clear();
    storage::removeHistory(m.id);
    bool onAccount = false;
    for (MetaItem& l : app.library)
        if (l.id == m.id && l.resumeSeconds > 0) l.resumeSeconds = 0, onAccount = true;
    for (size_t r = 0; r < app.board.size(); ++r) {
        BoardRow& row = app.board[r];
        if (!row.history) continue;
        for (size_t i = 0; i < row.items.size(); ++i)
            if (row.items[i].id == m.id) { row.items.erase(row.items.begin() + i); break; }
        if (row.col >= row.items.size() && row.col > 0) row.col = row.items.size() - 1;
        if (row.items.empty()) {
            app.board.erase(app.board.begin() + r);
            if (app.boardRow >= app.board.size() && app.boardRow > 0) app.boardRow = app.board.size() - 1;
        }
        break;
    }
    if (app.view == View::Items && app.itemsSource == ItemsSource::History) {
        size_t before = app.items.size();
        app.items.erase(std::remove_if(app.items.begin(), app.items.end(), [&](const MetaItem& x) { return x.id == m.id; }),
                        app.items.end());
        if (app.items.size() != before) {
            app.itemRef = std::max(0, std::min(app.itemRef, (int)app.items.size() - 1));
            showItems(app);
        }
    }
    app.status = "Removed from Continue watching: " + m.name;
    if (!onAccount || app.authKey.empty()) return;
    if (s_libJob) { app.status += " (on this 3DS; the account is busy, try again)"; return; }
    struct R { bool ok = false; std::string err; };
    R* r = new R();
    std::string key = app.authKey;
    auto work = [r, key, item] { r->ok = libraryRewind(key, item, r->err); };
    auto finish = [r, &app](bool canceled) {
        if (!canceled && !r->ok) app.status = "Continue watching (account): " + r->err;
        delete r;
    };
    if (!startJob(s_libJob, "Removing from Continue watching", work, finish)) delete r;
}

// Watch progress to the account (after playback), like the Stremio apps.
static void syncProgress(App& app, const MetaItem& m, const std::string& videoId, double position, double duration) {
    if (app.authKey.empty() || m.id.empty() || m.id == "test" || s_libJob || position < 5) return;
    if (m.id.compare(0, 3, "yt:") == 0) return;  // the YouTube tab's videos aren't Stremio titles
    struct R { bool ok = false; std::string err; };
    R* r = new R();
    std::string key = app.authKey;
    auto work = [r, key, m, videoId, position, duration] {
        r->ok = librarySaveProgress(key, m, videoId, position, duration, r->err);
    };
    auto finish = [r, &app, m, videoId, position, duration](bool canceled) {
        if (!canceled && r->ok) {
            for (MetaItem& l : app.library)
                if (l.id == m.id) {
                    l.resumeVideoId = videoId;
                    l.resumeSeconds = position;
                    l.durationSeconds = duration;
                }
        } else if (!canceled) {
            applog::log("progress sync failed: %s", r->err.c_str());
        }
        delete r;
    };
    if (!startJob(s_libJob, "Saving progress", work, finish)) delete r;
}

// Discover: a catalog with its genre (the first genre if one is required).
static void discoverCatalog(App& app, size_t catalog, const std::string& genre) {
    if (catalog >= app.catalogs.size()) return;
    const Catalog& c = app.catalogs[catalog];
    app.catalogIndex = catalog;
    app.genre = genre;
    if (app.genre.empty() && c.genreRequired && !c.genres.empty()) app.genre = c.genres[0];
    app.tab = Tab::Discover;
    app.fromBoard = false;
    loadCatalog(app, false);
}

// Search tab: our own keyboard (source/kb) on the bottom screen.
static void openSearchKeyboard() {
    if (!kb_active()) kb_open("Search movies and series", 80);
}

static void showSearch(App& app) {
    app.tab = Tab::Search;
    app.fromBoard = false;
    std::string title = !app.searchQuery.empty() ? "Search: " + app.searchQuery
                      : app.searchAll.empty() && !app.searchLoading ? std::string("Search") : std::string("Browse");
    if (!app.searchNote.empty()) title += "  (" + app.searchNote + ")";
    else if (app.searchItems.size() < app.searchAll.size())
        title += "  (" + std::to_string(app.searchItems.size()) + " of " + std::to_string(app.searchAll.size()) + ")";
    openList(app, ItemsSource::Search, title, app.searchItems);
    if (app.searchQuery.empty() && app.searchAll.empty() && !app.searchLoading) app.chip = 0;  // the search field: A types
}

// ---- search: every addon asked at once; results show as they come, best matches first ----

struct SearchRun {
    LightLock lock;
    std::string query;
    std::vector<std::string> genre;                      // the genres picked ("" none)
    AddonsPtr addons;
    std::vector<size_t> cats;                            // the search catalogs asked (Type / Catalog chips) ...
    std::vector<std::string> catGenre;                   // ... and the genre sent with each ("" none)
    size_t count = 0, next = 0, finished = 0, ok = 0;   // catalogs
    std::vector<std::vector<MetaItem>> results;          // per catalog
    std::string err;
    unsigned version = 0;
    volatile bool cancel = false;
    Thread threads[4] = {};
    // With a genre picked: titles whose search answer names no genres get their details looked up (best matches
    // first, kGenreLookups at most; the answers are cached like a title page's).
    bool lookReady = false;
    std::vector<MetaItem> lookup;
    size_t lookNext = 0, lookDone = 0;
    std::map<std::string, std::vector<std::string>> genres;  // id -> genres found (empty: none / failed)
    std::map<std::string, bool> known;                       // ids already in s_genreOf when it started (a copy)
};
static const size_t kGenreLookups = 40;
static SearchRun* s_search = nullptr;            // the newest search
static std::vector<SearchRun*> s_oldSearches;    // replaced, waiting for their threads
static unsigned s_searchSeen = 0;
static std::map<std::string, std::vector<std::string>> s_genreOf;  // looked-up genres, kept for the session
static int matchScore(const std::string& name, const std::string& query);
static void applySearchFilters(App& app);

// (lock held) Every catalog has answered: which titles need their genres looked up.
static void buildLookup(SearchRun* r) {
    std::vector<std::pair<int, const MetaItem*>> hits;
    for (const std::vector<MetaItem>& list : r->results)
        for (const MetaItem& m : list) {
            bool dup = false;
            for (const auto& h : hits)
                if (h.second->id == m.id && h.second->type == m.type) dup = true;
            if (!dup) hits.push_back({matchScore(m.name, r->query), &m});
        }
    std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& h : hits) {
        if (r->lookup.size() >= kGenreLookups) break;
        if (h.second->genres.empty() && !r->known.count(h.second->id)) r->lookup.push_back(*h.second);
    }
    r->lookReady = true;
}

static void searchThread(void* arg) {
    SearchRun* r = (SearchRun*)arg;
    while (!r->cancel) {
        LightLock_Lock(&r->lock);
        if (r->next < r->count) {
            size_t i = r->next++;
            LightLock_Unlock(&r->lock);
            std::vector<MetaItem> found;
            std::string err;
            bool ok = searchCatalog(*r->addons, r->cats[i], r->query, found, err, r->catGenre[i]);
            LightLock_Lock(&r->lock);
            r->results[i] = std::move(found);
            if (ok) ++r->ok;
            else r->err = err;
            ++r->finished;
            ++r->version;
            if (r->finished == r->count && !r->genre.empty()) buildLookup(r);
            LightLock_Unlock(&r->lock);
            continue;
        }
        if (r->genre.empty()) {
            LightLock_Unlock(&r->lock);
            break;
        }
        if (!r->lookReady) {  // other threads still waiting for their catalog
            LightLock_Unlock(&r->lock);
            svcSleepThread(50 * 1000000LL);
            continue;
        }
        if (r->lookNext >= r->lookup.size()) {
            LightLock_Unlock(&r->lock);
            break;
        }
        MetaItem m = r->lookup[r->lookNext++];
        LightLock_Unlock(&r->lock);
        MetaDetails det;
        std::string err;
        bool ok = fetchDetails(*r->addons, m, det, err);
        LightLock_Lock(&r->lock);
        r->genres[m.id] = ok ? det.genres : std::vector<std::string>();
        ++r->lookDone;
        ++r->version;
        LightLock_Unlock(&r->lock);
    }
}

// Joins a search's threads; without wait, only the ones already done. true when all are.
static bool joinSearch(SearchRun* r, bool wait) {
    bool all = true;
    for (Thread& t : r->threads) {
        if (!t) continue;
        if (threadJoin(t, wait ? U64_MAX : 0) == 0) {
            threadFree(t);
            t = nullptr;
        } else {
            all = false;
        }
    }
    return all;
}

static void stopSearches() {
    if (s_search) s_oldSearches.push_back(s_search), s_search = nullptr;
    for (SearchRun* r : s_oldSearches) {
        r->cancel = true;
        joinSearch(r, true);
        delete r;
    }
    s_oldSearches.clear();
}

static std::string lowerText(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// How well a name matches the query: 0 the same, 1 starts with it, 2 has it as a word, 3 has it,
// 4 has all its words, 5 otherwise (the addon found it some other way).
static int matchScore(const std::string& name, const std::string& query) {
    std::string n = lowerText(name), q = lowerText(query);
    while (!q.empty() && q.back() == ' ') q.pop_back();
    while (!q.empty() && q[0] == ' ') q.erase(0, 1);
    if (q.empty()) return 5;
    if (n == q) return 0;
    if (n.compare(0, q.size(), q) == 0) return 1;
    size_t p = n.find(q);
    if (p != std::string::npos) return isalnum((unsigned char)n[p - 1]) ? 3 : 2;
    size_t at = 0;
    bool all = true;
    while (at < q.size()) {
        size_t e = q.find(' ', at);
        std::string w = q.substr(at, e == std::string::npos ? std::string::npos : e - at);
        if (!w.empty() && n.find(w) == std::string::npos) all = false;
        at = e == std::string::npos ? q.size() : e + 1;
    }
    return all ? 4 : 5;
}

static void runSearch(App& app, const std::string& q) {
    if (s_search) {
        s_search->cancel = true;
        s_oldSearches.push_back(s_search);
        s_search = nullptr;
    }
    SearchRun* r = new SearchRun();
    LightLock_Init(&r->lock);
    r->query = q;
    r->genre = app.searchGenres;
    r->addons = app.addons.shared();
    std::vector<SearchCatalogInfo> list = searchCatalogList(app.addons);
    app.searchCats.erase(std::remove_if(app.searchCats.begin(), app.searchCats.end(),
                                        [&list](int c) { return c < 0 || c >= (int)list.size(); }),
                         app.searchCats.end());  // (the addons changed)
    auto has = [](const auto& v, const auto& x) { return std::find(v.begin(), v.end(), x) != v.end(); };
    bool browse = q.empty();  // no name: list what the picked types / catalogs / genres hold
    for (size_t i = 0; i < list.size(); ++i) {
        if (!app.searchTypes.empty() && !has(app.searchTypes, list[i].type)) continue;
        if (!app.searchCats.empty() && !has(app.searchCats, (int)i)) continue;
        if (browse ? !list[i].canBrowse : !list[i].canSearch) continue;
        if (browse && list[i].genreRequired && app.searchGenres.empty()) continue;
        if (list[i].genreExtra && !app.searchGenres.empty()) {  // one request per genre picked
            for (const std::string& g : app.searchGenres) r->cats.push_back(i), r->catGenre.push_back(g);
        } else {
            r->cats.push_back(i), r->catGenre.push_back("");
        }
    }
    for (const auto& kv : s_genreOf) r->known[kv.first] = true;
    r->count = r->cats.size();
    if (!r->count) {
        delete r;
        app.status = list.empty() ? "None of your addons can search."
                   : browse ? "Those catalogs need a name: type one, or pick other catalogs or a genre."
                            : "None of your addons can search that type.";
        return;
    }
    r->results.resize(r->count);
    bool any = false;
    for (size_t i = 0; i < 4 && i < r->count; ++i) {
        r->threads[i] = threadCreate(searchThread, r, 256 * 1024, 0x31, 0, false);
        any = any || r->threads[i];
    }
    if (!any) {
        delete r;
        app.status = "Busy, try again.";
        return;
    }
    s_search = r;
    s_searchSeen = (unsigned)-1;  // show "Searching..." at once
    app.searchQuery = q;
    app.searchItems.clear();
    app.searchAll.clear();
    app.searchNote.clear();
    app.searchLoading = true;
    app.status.clear();
    if (app.tab == Tab::Search) {
        showSearch(app);
        app.chip = -1;
    }
}

// Main thread, every frame: takes in what the addons have answered so far.
static void pollSearch(App& app) {
    for (size_t i = 0; i < s_oldSearches.size();) {
        if (joinSearch(s_oldSearches[i], false)) {
            delete s_oldSearches[i];
            s_oldSearches.erase(s_oldSearches.begin() + i);
        } else {
            ++i;
        }
    }
    SearchRun* r = s_search;
    if (!r) return;
    LightLock_Lock(&r->lock);
    if (r->version == s_searchSeen) {
        LightLock_Unlock(&r->lock);
        return;
    }
    s_searchSeen = r->version;
    bool catalogsDone = r->finished == r->count;
    bool all = catalogsDone && (r->genre.empty() || (r->lookReady && r->lookDone == r->lookup.size()));
    std::vector<std::pair<int, MetaItem>> hits;  // catalogs in the addons' order, then by match
    for (const std::vector<MetaItem>& list : r->results)
        for (const MetaItem& m : list) {
            bool dup = false;
            for (const auto& h : hits)
                if (h.second.id == m.id && h.second.type == m.type) dup = true;
            if (!dup) hits.push_back({matchScore(m.name, r->query), m});
        }
    for (const auto& kv : r->genres) s_genreOf[kv.first] = kv.second;
    size_t ok = r->ok;
    std::string err = r->err;
    std::string note;
    if (catalogsDone && !all) note = "Checking genres " + std::to_string(r->lookDone) + " of " + std::to_string(r->lookup.size());
    LightLock_Unlock(&r->lock);
    std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    app.searchAll.clear();
    for (auto& h : hits) app.searchAll.push_back(std::move(h.second));
    app.searchLoading = !all;
    app.searchNote = note;
    if (all) {
        joinSearch(r, true);  // its threads have finished their work
        delete r;
        s_search = nullptr;
    }
    applySearchFilters(app);
    if (all) {
        app.status = !ok ? "Search failed: " + err
                   : app.searchAll.empty() ? "No results."
                   : app.searchItems.empty() ? "None of the " + std::to_string(app.searchAll.size()) + " results match the filters."
                                             : "";
    }
}

// The year a title came out, and the last year it ran (series "2011-2019"; "2011-" still running): 0 if unknown.
static void yearSpan(const std::string& s, int& first, int& last) {
    first = last = 0;
    size_t i = 0;
    while (i < s.size() && !isdigit((unsigned char)s[i])) ++i;
    if (i + 4 > s.size()) return;
    first = last = atoi(s.substr(i, 4).c_str());
    size_t j = i + 4;
    while (j < s.size() && !isdigit((unsigned char)s[j])) ++j;
    if (j + 4 <= s.size()) last = atoi(s.substr(j, 4).c_str());
    else if (s.find_first_of("-\xe2", i + 4) != std::string::npos) last = 9999;  // "2011-" / "2011–"
}

static bool hasGenre(const std::vector<std::string>& gs, const std::string& g) {
    for (const std::string& x : gs)
        if (lowerText(x) == lowerText(g)) return true;
    return false;
}

// searchAll -> searchItems: genre and year filters, then the order; and the list on screen follows.
static void applySearchFilters(App& app) {
    std::string selId;  // keep the selection on the same title as the list changes
    bool onList = app.view == View::Items && app.itemsSource == ItemsSource::Search;
    if (onList && app.screen.ref() >= 0 && app.screen.ref() < (int)app.items.size()) selId = app.items[app.screen.ref()].id;
    std::vector<MetaItem> out;
    for (const MetaItem& m : app.searchAll) {
        if (!app.searchGenres.empty()) {  // any of the genres picked
            auto g = s_genreOf.find(m.id);
            const std::vector<std::string>& gs = !m.genres.empty() || g == s_genreOf.end() ? m.genres : g->second;
            bool any = false;
            for (const std::string& want : app.searchGenres) any = any || hasGenre(gs, want);
            if (!any) continue;  // (not looked up yet: shown once it is, if it matches)
        }
        if (!app.searchYears.empty()) {  // any of the years picked
            int a, b;
            yearSpan(m.year, a, b);
            bool any = false;
            for (int y : app.searchYears) any = any || (a && y >= a && y <= b);
            if (!any) continue;
        }
        out.push_back(m);
    }
    auto yearOf = [](const MetaItem& m) {
        int a, b;
        yearSpan(m.year, a, b);
        return a;
    };
    switch (app.searchSort) {
        case 1:
            std::stable_sort(out.begin(), out.end(), [&](const MetaItem& x, const MetaItem& y) { return yearOf(x) > yearOf(y); });
            break;
        case 2:  // unknown years last
            std::stable_sort(out.begin(), out.end(), [&](const MetaItem& x, const MetaItem& y) {
                int a = yearOf(x) ? yearOf(x) : 1 << 20, b = yearOf(y) ? yearOf(y) : 1 << 20;
                return a < b;
            });
            break;
        case 3: case 4: {
            bool az = app.searchSort == 3;
            std::stable_sort(out.begin(), out.end(), [&](const MetaItem& x, const MetaItem& y) {
                std::string a = lowerText(x.name), b = lowerText(y.name);
                return az ? a < b : a > b;
            });
            break;
        }
        default: break;
    }
    app.searchItems = std::move(out);
    if (app.tab == Tab::Search && onList) {
        int chip = app.chip;
        showSearch(app);
        app.chip = chip;
        for (size_t i = 0; i < app.items.size(); ++i)
            if (!selId.empty() && app.items[i].id == selId) {
                app.itemRef = (int)i;
                showItems(app);
                break;
            }
    }
}

// The YouTube tab (further down, "the YouTube tab").
static int s_ytSection = 0;            // its chips: Home, Subscriptions, Shorts, Search, Account
static bool s_playingYoutube = false;  // the video playing was started from the YouTube tab (it goes back there)
static void gestureHelpReset();
static void openLogView();
static void openCredits();
static void shortsInput(App& app, u32 down, u32 held, u32 repeat);
static bool shortsCommentsShown();  // a Short's comments are open
static void drawShortsBottom(App& app);
static ytapi::Item s_shortNext;        // the Short starting (its picture shows meanwhile)
static bool s_shortSwitching = false;  // a Short starting while the player stays on screen (Shorts part)
static void shortsSwitchDone(App& app);
static void shortsLeave(App& app);
static bool s_ytShorts = false;        // ... from a list of Shorts: the next plays when one ends
static std::vector<youtube::AudioTrack> s_ytAudio;  // a dubbed YouTube video playing: its languages' sound
static int s_ytAudioCur = 0;
static const int kYtSectionCount = 5;
static void showYouTube(App& app);
static std::vector<std::string> ytChipLabels();
static void ytActivateChip(App& app);
static size_t ytCursor();
static bool ytTopLevel();
static void ytAfterPlayback(App& app, bool finished);
static void ytShortStep(App& app, int dir);
static void drawShortsVideo(App& app);
static void drawShortsPop();
static int s_popKind = 0;  // a mark popping up on the Short: 1 a heart (liked), 2 pause, 3 play
static float s_popX = -1, s_popY = -1;  // where it pops (on the top screen; -1 = the middle)
static u64 s_popAt = 0;

static void switchTab(App& app, Tab t) {
    app.status.clear();
    app.chip = -1;
    app.dropdown.open = false;
    switch (t) {
        case Tab::Board:
            showHome(app);
            break;
        case Tab::Discover: {
            if (app.catalogs.empty()) { app.status = "No catalogs: check your addons."; return; }
            size_t cat = app.catalogIndex < app.catalogs.size() ? app.catalogIndex : 0;
            discoverCatalog(app, cat, app.catalogIndex < app.catalogs.size() ? app.genre : "");
            break;
        }
        case Tab::Library:
            if (app.authKey.empty()) { app.status = "Sign in (Settings) to see your library."; return; }
            app.fromBoard = false;
            showLibrary(app);
            if (!app.libraryLoaded) loadLibrary(app);
            break;
        case Tab::Search:
            if (!app.searchAvailable) { app.status = "None of your addons can search."; return; }
            showSearch(app);
            break;
        case Tab::Offline:
            app.tab = Tab::Offline;
            app.screen.title.clear();
            s_settingsPage = SettingsPage::Offline;
            showSettings(app);
            break;
        case Tab::Settings:
            app.tab = Tab::Settings;
            app.screen.title.clear();
            s_settingsPage = SettingsPage::Main;  // (a tab switch starts at the main page)
            showSettings(app);
            break;
        case Tab::Party:
            app.tab = Tab::Party;
            app.screen.title.clear();
            s_settingsPage = SettingsPage::Party;
            showSettings(app);
            break;
        case Tab::YouTube:
            showYouTube(app);
            break;
        default:
            break;
    }
}

// Views where the tab bar shows (and L/R switch tabs).
static bool tabView(const App& app) {
    if (app.view == View::Home || app.view == View::Settings || app.view == View::YouTube) return true;
    return app.view == View::Items &&
           (app.tab == Tab::Discover || app.tab == Tab::Library || app.itemsSource == ItemsSource::Search);
}

// Header chips (Discover: Type / Catalog / Genre; Library: Type + sorts).
static bool chipView(const App& app) {
    if (app.view == View::YouTube) return ytTopLevel();  // (a video's or channel's page shows its title instead)
    if (app.view == View::Items && app.tab == Tab::Search && app.itemsSource == ItemsSource::Search) return true;
    return app.view == View::Items && (app.tab == Tab::Discover || app.tab == Tab::Library) &&
           (app.itemsSource == ItemsSource::Catalog || app.itemsSource == ItemsSource::Library);
}

static int chipCount(const App& app) {
    if (app.view == View::YouTube) return kYtSectionCount;
    return app.tab == Tab::Search ? 6 : app.tab == Tab::Discover ? 3 : 1 + kLibrarySortCount;
}

static const char* kSearchSorts[] = {"Best match", "Newest first", "Oldest first", "A-Z", "Z-A"};

// Genres to offer for a search: the picked catalog's, else every search catalog's of the type, else the Discover
// catalogs' of the type, else the usual ones.
static std::vector<std::string> searchGenreChoices(const App& app) {
    std::vector<std::string> out;
    auto addAll = [&out](const std::vector<std::string>& gs) {
        for (const std::string& g : gs)
            if (!g.empty() && std::find(out.begin(), out.end(), g) == out.end()) out.push_back(g);
    };
    std::vector<SearchCatalogInfo> list = searchCatalogList(app.addons);
    auto typeOk = [&app](const std::string& t) {
        return app.searchTypes.empty() || std::find(app.searchTypes.begin(), app.searchTypes.end(), t) != app.searchTypes.end();
    };
    for (int c : app.searchCats)
        if (c >= 0 && c < (int)list.size()) addAll(list[c].genres);
    if (app.searchCats.empty())
        for (const SearchCatalogInfo& c : list)
            if (typeOk(c.type)) addAll(c.genres);
    if (out.empty())
        for (const Catalog& c : app.catalogs)
            if (typeOk(c.type)) addAll(c.genres);
    for (const std::string& g : app.searchGenres) addAll({g});  // (picked ones stay offered)
    if (out.empty())
        addAll({"Action", "Adventure", "Animation", "Comedy", "Crime", "Documentary", "Drama", "Family", "Fantasy",
                "History", "Horror", "Music", "Mystery", "Romance", "Sci-Fi", "Thriller", "War", "Western"});
    return out;
}

static std::vector<std::string> chipLabels(const App& app) {
    std::vector<std::string> out;
    if (app.view == View::YouTube) return ytChipLabels();
    if (app.tab == Tab::Discover && app.catalogIndex < app.catalogs.size()) {
        const Catalog& c = app.catalogs[app.catalogIndex];
        out.push_back(typeLabel(c.type) + " v");
        out.push_back(clip(c.name, 18) + " v");
        out.push_back((app.genre.empty() ? std::string("Genre") : clip(app.genre, 14)) + " v");
    } else if (app.tab == Tab::Search) {
        out.push_back(app.searchQuery.empty() ? std::string("Search...") : "Search: " + clip(app.searchQuery, 18));
        // one picked: its name; several: the first and how many more ("Drama +2")
        auto many = [](const std::string& first, size_t n, size_t max) {
            return clip(first, max) + (n > 1 ? " +" + std::to_string(n - 1) : "");
        };
        out.push_back((app.searchTypes.empty() ? std::string("All types") : many(typeLabel(app.searchTypes[0]), app.searchTypes.size(), 12)) + " v");
        std::vector<SearchCatalogInfo> list = searchCatalogList(app.addons);
        int c0 = app.searchCats.empty() ? -1 : app.searchCats[0];
        out.push_back((c0 >= 0 && c0 < (int)list.size() ? many(list[c0].name, app.searchCats.size(), 12)
                                                         : std::string("All catalogs")) + " v");
        out.push_back((app.searchGenres.empty() ? std::string("Genre") : many(app.searchGenres[0], app.searchGenres.size(), 10)) + " v");
        out.push_back((app.searchYears.empty() ? std::string("Year") : many(std::to_string(app.searchYears[0]), app.searchYears.size(), 4)) + " v");
        out.push_back(std::string(kSearchSorts[app.searchSort]) + " v");
    } else if (app.tab == Tab::Library) {
        out.push_back((app.libraryType.empty() ? std::string("All") : typeLabel(app.libraryType)) + " v");
        for (int i = 0; i < kLibrarySortCount; ++i) out.push_back(kLibrarySorts[i]);
    }
    return out;
}

static void openDropdown(App& app, const std::string& title, std::vector<std::string> options, size_t cursor,
                         std::function<void(App&, size_t)> pick) {
    if (options.empty()) return;
    app.dropdown.open = true;
    app.dropdown.title = title;
    app.dropdown.options = std::move(options);
    app.dropdown.cursor = std::min(cursor, app.dropdown.options.size() - 1);
    app.dropdown.pick = std::move(pick);
    app.dropdown.chip = chipView(app) ? app.chip : -1;
    app.dropdown.multi = false;
    app.dropdown.filter.clear();
}

// A dropdown where several can be ticked (row 0 = "Any ...": ticked when none are). Closing it applies the ticks.
static void openMultiDropdown(App& app, const std::string& title, std::vector<std::string> options, std::vector<bool> on,
                              std::function<void(App&, const std::vector<bool>&)> done) {
    size_t cursor = 0;
    for (size_t i = 1; i < on.size(); ++i)
        if (on[i]) {
            cursor = i;
            break;
        }
    openDropdown(app, title + "  (A: tick, B: done)", std::move(options), cursor, nullptr);
    if (!app.dropdown.open) return;
    on.resize(app.dropdown.options.size(), false);
    bool any = false;
    for (size_t i = 1; i < on.size(); ++i) any = any || on[i];
    on[0] = !any;
    app.dropdown.multi = true;
    app.dropdown.changed = false;
    app.dropdown.on = std::move(on);
    app.dropdown.done = std::move(done);
}

// Closes the dropdown; a multi one applies its ticks if they changed.
static void closeDropdown(App& app) {
    Dropdown& d = app.dropdown;
    d.open = false;
    if (d.multi && d.changed && d.done) {
        auto done = d.done;
        std::vector<bool> on = d.on;
        d.multi = false;
        done(app, on);
    }
    d.multi = false;
}

// Y on a header chip: what it picked goes back to none / the first. Returns false when there's nothing to clear (it
// says so).
static bool clearChip(App& app) {
    if (app.view == View::YouTube) return false;
    std::string what;
    if (app.tab == Tab::Search) {
        bool rerun = false;
        switch (app.chip) {
            case 0: if (!app.searchQuery.empty()) app.searchQuery.clear(), rerun = true, what = "Search cleared"; break;
            case 1: if (!app.searchTypes.empty()) app.searchTypes.clear(), rerun = true, what = "All types"; break;
            case 2: if (!app.searchCats.empty()) app.searchCats.clear(), rerun = true, what = "All catalogs"; break;
            case 3: if (!app.searchGenres.empty()) app.searchGenres.clear(), rerun = true, what = "Any genre"; break;
            case 4: if (!app.searchYears.empty()) app.searchYears.clear(), applySearchFilters(app), what = "Any year"; break;
            default: if (app.searchSort != 0) app.searchSort = 0, applySearchFilters(app), what = "Best match"; break;
        }
        if (rerun) {
            if (!app.searchQuery.empty() || !app.searchTypes.empty() || !app.searchCats.empty() || !app.searchGenres.empty()) {
                runSearch(app, app.searchQuery);
            } else {  // nothing left: the empty page
                if (s_search) s_search->cancel = true, s_oldSearches.push_back(s_search), s_search = nullptr;
                app.searchAll.clear(), app.searchItems.clear(), app.searchNote.clear(), app.searchLoading = false;
                showSearch(app);
            }
        }
    } else if (app.tab == Tab::Library) {
        if (app.chip == 0 && !app.libraryType.empty()) {
            app.libraryType.clear(), app.itemRef = 0, showLibrary(app), what = "All types";
        } else if (app.chip > 0 && app.librarySort != 0) {
            app.librarySort = 0, app.itemRef = 0, showLibrary(app), what = std::string(kLibrarySorts[0]);
        }
    } else if (app.tab == Tab::Discover && app.chip == 2 && app.catalogIndex < app.catalogs.size()) {
        const Catalog& cur = app.catalogs[app.catalogIndex];
        if (!app.genre.empty() && !cur.genreRequired) discoverCatalog(app, app.catalogIndex, ""), what = "Any genre";
        else if (cur.genreRequired) what = "This catalog needs a genre";
    }
    showToast(app, what.empty() ? "Nothing to clear here" : what);
    return !what.empty();
}

static void activateChip(App& app) {
    if (app.view == View::YouTube) return ytActivateChip(app);
    if (app.tab == Tab::Search) {
        auto rerun = [](App& a) {  // which catalogs are asked (or the genre sent) changed: ask again
            // with no name, the picks alone list titles (nothing picked: back to the empty page)
            if (!a.searchQuery.empty() || !a.searchTypes.empty() || !a.searchCats.empty() || !a.searchGenres.empty())
                runSearch(a, a.searchQuery);
            else {
                if (s_search) s_search->cancel = true, s_oldSearches.push_back(s_search), s_search = nullptr;
                a.searchAll.clear(), a.searchItems.clear(), a.searchNote.clear(), a.searchLoading = false;
                showSearch(a);
            }
        };
        std::vector<SearchCatalogInfo> list = searchCatalogList(app.addons);
        switch (app.chip) {
            case 0: openSearchKeyboard(); return;
            case 1: {
                // types with the same name ("movie", "Movie", "movies") are one row, A-Z
                std::vector<std::vector<std::string>> types;
                std::vector<std::string> names;
                for (const SearchCatalogInfo& c : list) {
                    const std::string key = typeKey(c.type);
                    size_t g = std::find(names.begin(), names.end(), key) - names.begin();
                    if (g == names.size()) names.push_back(key), types.push_back({});
                    if (std::find(types[g].begin(), types[g].end(), c.type) == types[g].end()) types[g].push_back(c.type);
                }
                std::vector<size_t> order(types.size());
                for (size_t i = 0; i < order.size(); ++i) order[i] = i;
                std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return names[x] < names[y]; });
                std::vector<std::vector<std::string>> sorted;
                for (size_t i : order) sorted.push_back(types[i]);
                types = sorted;
                std::vector<std::string> opts = {"All types"};
                std::vector<bool> on = {false};
                for (const std::vector<std::string>& g : types) {
                    opts.push_back(typeLabel(g[0]));
                    bool any = false;
                    for (const std::string& t : g) any = any || std::find(app.searchTypes.begin(), app.searchTypes.end(), t) != app.searchTypes.end();
                    on.push_back(any);
                }
                openMultiDropdown(app, "Types", opts, on, [types, list, rerun](App& a, const std::vector<bool>& on) {
                    a.searchTypes.clear();
                    for (size_t i = 1; i < on.size(); ++i)
                        if (on[i]) a.searchTypes.insert(a.searchTypes.end(), types[i - 1].begin(), types[i - 1].end());
                    // catalogs of types no longer searched drop out
                    std::vector<int> keep;
                    for (int c : a.searchCats)
                        if (c >= 0 && c < (int)list.size() &&
                            (a.searchTypes.empty() || std::find(a.searchTypes.begin(), a.searchTypes.end(), list[c].type) != a.searchTypes.end()))
                            keep.push_back(c);
                    a.searchCats = keep;
                    rerun(a);
                });
                return;
            }
            case 2: {
                // catalogs with the same name and type are one row (all their addons' asked), by type then name
                std::vector<std::vector<int>> idx;
                std::vector<std::string> keys;
                for (size_t i = 0; i < list.size(); ++i) {
                    if (!app.searchTypes.empty() &&
                        std::find(app.searchTypes.begin(), app.searchTypes.end(), list[i].type) == app.searchTypes.end())
                        continue;
                    const std::string key = typeKey(list[i].type) + "\x01" + lowerStr(list[i].name);
                    size_t g = std::find(keys.begin(), keys.end(), key) - keys.begin();
                    if (g == keys.size()) keys.push_back(key), idx.push_back({});
                    idx[g].push_back((int)i);
                }
                std::vector<size_t> order(idx.size());
                for (size_t i = 0; i < order.size(); ++i) order[i] = i;
                std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return keys[x] < keys[y]; });
                std::vector<std::vector<int>> sorted;
                for (size_t i : order) sorted.push_back(idx[i]);
                idx = sorted;
                std::vector<std::string> opts = {"All catalogs"};
                std::vector<bool> on = {false};
                for (const std::vector<int>& g : idx) {
                    std::string from;
                    bool any = false;
                    for (int i : g) {
                        const std::string& an = app.addons[list[i].addon].name;
                        if (from.find(an) == std::string::npos) from += (from.empty() ? "" : ", ") + an;
                        any = any || std::find(app.searchCats.begin(), app.searchCats.end(), i) != app.searchCats.end();
                    }
                    on.push_back(any);
                    opts.push_back(typeLabel(list[g[0]].type) + ": " + list[g[0]].name + "  (" + from + ")");
                }
                openMultiDropdown(app, "Catalogs", opts, on, [idx, rerun](App& a, const std::vector<bool>& on) {
                    a.searchCats.clear();
                    for (size_t i = 1; i < on.size(); ++i)
                        if (on[i]) a.searchCats.insert(a.searchCats.end(), idx[i - 1].begin(), idx[i - 1].end());
                    rerun(a);
                });
                return;
            }
            case 3: {
                std::vector<std::string> genres;
                {  // the same genre in any case once, A-Z
                    std::vector<std::string> seen;
                    for (const std::string& g : searchGenreChoices(app))
                        if (std::find(seen.begin(), seen.end(), lowerStr(g)) == seen.end()) seen.push_back(lowerStr(g)), genres.push_back(g);
                    std::sort(genres.begin(), genres.end(), [](const std::string& x, const std::string& y) { return lowerStr(x) < lowerStr(y); });
                }
                std::vector<std::string> opts = {"Any genre"};
                std::vector<bool> on = {false};
                for (const std::string& g : genres) {
                    opts.push_back(g);
                    on.push_back(std::find(app.searchGenres.begin(), app.searchGenres.end(), g) != app.searchGenres.end());
                }
                openMultiDropdown(app, "Genres", opts, on, [genres, rerun](App& a, const std::vector<bool>& on) {
                    a.searchGenres.clear();
                    for (size_t i = 1; i < on.size(); ++i)
                        if (on[i]) a.searchGenres.push_back(genres[i - 1]);
                    rerun(a);
                });
                return;
            }
            case 4: {
                time_t t = time(nullptr);
                int thisYear = localtime(&t)->tm_year + 1900;
                std::vector<std::string> opts = {"Any year"};
                std::vector<bool> on = {false};
                for (int y = thisYear + 1; y >= 1900; --y) {
                    opts.push_back(std::to_string(y));
                    on.push_back(std::find(app.searchYears.begin(), app.searchYears.end(), y) != app.searchYears.end());
                }
                openMultiDropdown(app, "Came out in (L/R: 10 years)", opts, on, [thisYear](App& a, const std::vector<bool>& on) {
                    a.searchYears.clear();
                    for (size_t i = 1; i < on.size(); ++i)
                        if (on[i]) a.searchYears.push_back(thisYear + 1 - (int)(i - 1));
                    applySearchFilters(a);
                });
                return;
            }
            default: {
                std::vector<std::string> opts(kSearchSorts, kSearchSorts + 5);
                openDropdown(app, "Order", opts, app.searchSort, [](App& a, size_t i) {
                    a.searchSort = (int)i;
                    applySearchFilters(a);
                });
                return;
            }
        }
    }
    if (app.tab == Tab::Library) {
        if (app.chip == 0) {
            std::vector<std::string> types;
            for (const MetaItem& m : app.library)
                if (std::find(types.begin(), types.end(), m.type) == types.end()) types.push_back(m.type);
            std::vector<std::string> opts = {"All"};
            size_t cur = 0;
            for (size_t i = 0; i < types.size(); ++i) {
                opts.push_back(typeLabel(types[i]));
                if (types[i] == app.libraryType) cur = i + 1;
            }
            openDropdown(app, "Type", opts, cur, [types](App& a, size_t i) {
                a.libraryType = i == 0 ? "" : types[i - 1];
                a.itemRef = 0;
                showLibrary(a);
            });
        } else {
            app.librarySort = app.chip - 1;
            app.itemRef = 0;
            showLibrary(app);
        }
        return;
    }
    if (app.catalogIndex >= app.catalogs.size()) return;
    const Catalog& cur = app.catalogs[app.catalogIndex];
    if (app.chip == 0) {  // type (the same name in any case / plural once), A-Z
        std::vector<std::string> keys;
        for (const Catalog& c : app.catalogs)
            if (std::find(keys.begin(), keys.end(), typeKey(c.type)) == keys.end()) keys.push_back(typeKey(c.type));
        std::sort(keys.begin(), keys.end());
        std::vector<std::string> opts;
        size_t at = 0;
        for (size_t i = 0; i < keys.size(); ++i) {
            for (const Catalog& c : app.catalogs)
                if (typeKey(c.type) == keys[i]) { opts.push_back(typeLabel(c.type)); break; }
            if (keys[i] == typeKey(cur.type)) at = i;
        }
        openDropdown(app, "Type", opts, at, [keys](App& a, size_t i) {
            for (size_t k = 0; k < a.catalogs.size(); ++k)
                if (typeKey(a.catalogs[k].type) == keys[i]) { discoverCatalog(a, k, ""); return; }
        });
    } else if (app.chip == 1) {  // every catalog of this type, A-Z (the addon after the name)
        std::vector<size_t> idx;
        for (size_t k = 0; k < app.catalogs.size(); ++k)
            if (typeKey(app.catalogs[k].type) == typeKey(cur.type)) idx.push_back(k);
        std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) { return lowerStr(app.catalogs[x].name) < lowerStr(app.catalogs[y].name); });
        std::vector<std::string> opts;
        size_t at = 0;
        for (size_t j = 0; j < idx.size(); ++j) {
            if (idx[j] == app.catalogIndex) at = j;
            opts.push_back(app.catalogs[idx[j]].name + "  (" + app.addons[app.catalogs[idx[j]].addon].name + ")");
        }
        openDropdown(app, "Catalog", opts, at, [idx](App& a, size_t i) { discoverCatalog(a, idx[i], ""); });
    } else {  // genre
        if (cur.genres.empty()) { app.status = "This catalog has no genres."; return; }
        std::vector<std::string> opts;
        if (!cur.genreRequired) opts.push_back("All");
        size_t at = 0;
        for (const std::string& g : cur.genres) {
            if (g == app.genre) at = opts.size();
            opts.push_back(g);
        }
        bool required = cur.genreRequired;
        std::vector<std::string> genres = cur.genres;
        size_t catalog = app.catalogIndex;
        openDropdown(app, "Genre", opts, at, [required, genres, catalog](App& a, size_t i) {
            std::string g = required ? genres[i] : i == 0 ? "" : genres[i - 1];
            discoverCatalog(a, catalog, g);
        });
    }
}

// ---- tab screens: drawing ----

// ---- the rail: tab icons down the left of the top screen (as in the Stremio apps) ----
static const float kRailStep = 29, kRailTop = 20;  // (8 tabs: 20 + 7 x 29 = 223, the last fits above 240)

static void switchTab(App& app, Tab t);
static bool railClick(App& app, int i) {  // the cursor on a tab's icon
    if ((Tab)i == Tab::Library && app.authKey.empty()) return false;
    if ((Tab)i == Tab::Search && !app.searchAvailable) return false;
    if ((Tab)i != app.tab) switchTab(app, (Tab)i);
    return false;
}
static void drawRail(const App& app) {
    u32 clear = fx::alpha(kBg, 0);
    if (portrait()) {
        const float y0 = s_H - kTabBarH, step = s_W / (int)Tab::Count;
        C2D_DrawRectSolid(0, y0, 0.68f, s_W, kTabBarH, kBg);  // the page slides under it
        C2D_DrawRectangle(0, y0 - 5, 0.68f, s_W, 5, clear, clear, kBg, kBg);
        s_anim.tabX = fx::ease(s_anim.tabX, (int)app.tab * step, 0.3f);
        float hx = step / 2 + s_anim.tabX;
        fx::glow(hx - 16, y0 + 3, 0.685f, 32, 32, 9, kGlow, 0.45f);
        fx::roundRect(hx - 16, y0 + 3, 0.69f, 32, 32, 9, kSel);
        for (int i = 0; i < (int)Tab::Count; ++i) {
            icons::draw(i, (int)app.tab == i, step / 2 + i * step - 16, y0 + 3, 0.70f);
            topHit(i * step, y0, step, kTabBarH, [i](App& a) { return railClick(a, i); });
        }
        return;
    }
    C2D_DrawRectSolid(0, 0, 0.68f, kRailW, 240, kBg);  // the page slides under it
    C2D_DrawRectangle(kRailW, 0, 0.68f, 5, 240, kBg, clear, kBg, clear);
    s_anim.tabX = fx::ease(s_anim.tabX, (int)app.tab * kRailStep, 0.3f);  // the lit square slides
    float hy = kRailTop + s_anim.tabX;
    fx::glow(4, hy - 16, 0.685f, 32, 32, 9, kGlow, 0.45f);
    fx::roundRect(4, hy - 16, 0.69f, 32, 32, 9, kSel);
    for (int i = 0; i < (int)Tab::Count; ++i) {
        bool on = (int)app.tab == i;
        float cy = kRailTop + i * kRailStep;
        icons::draw(i, on, kRailW / 2 - 16, cy - 16, 0.70f);  // anti-aliased textures (icons.cpp)
        topHit(0, cy - kRailStep / 2, kRailW, kRailStep, [i](App& a) { return railClick(a, i); });
    }
}

// Header chips over the top screen's title bar.
static void drawChips(const App& app) {
    std::vector<std::string> labels = chipLabels(app);
    pageEdgeTop(20, 0.57f);  // over the title bar and its text (0.52 / 0.56); the page fades in under it
    // More chips than fit (Search has six): the row slides so the focused one is in view; the rail covers the left.
    std::vector<float> widths;
    float total = 0;
    for (const std::string& l : labels) {
        C2D_Text t;
        C2D_TextParse(&t, s_buf, l.c_str());
        float tw, th;
        C2D_TextGetDimensions(&t, 0.42f, 0.42f, &tw, &th);
        widths.push_back(tw + 12);
        total += tw + 16;
    }
    float shift = 0;
    const float left = railLeft() + (portrait() ? 4 : 8), right0 = s_W - 2;
    if (app.chip > 0 && left + total > right0) {
        float right = left;
        for (int i = 0; i <= app.chip && i < (int)widths.size(); ++i) right += widths[i] + 4;
        shift = std::max(0.0f, right - right0);
    }
    static float s_chipShift = 0;
    s_chipShift = fx::ease(s_chipShift, shift, 0.3f);
    float x = left - s_chipShift;
    for (size_t i = 0; i < labels.size(); ++i) {
        C2D_Text t;
        C2D_TextParse(&t, s_buf, labels[i].c_str());
        C2D_TextOptimize(&t);
        float w = widths[i];
        if (x + w > right0) break;
        if (x < left - 12) {  // under the rail (or off the left edge)
            x += w + 4;
            continue;
        }
        bool focus = app.chip == (int)i;
        bool active = (app.tab == Tab::Library && i > 0 && app.librarySort == (int)i - 1) ||
                      (app.view == View::YouTube && (int)i == s_ytSection);
        u32 fill = focus ? kBar : active ? kChipOn : kSel;
        if (focus) fx::glow(x, 2, 0.575f, w, 16, 8, kGlow, 0.6f);
        fx::roundRect(x, 2, 0.58f, w, 16, 8, fill);
        C2D_DrawText(&t, C2D_WithColor, x + 6, 3, 0.6f, 0.42f, 0.42f, focus || active ? kText : kDim);
        topHit(x, 0, w, 20, [i](App& a) {
            a.chip = (int)i;
            return true;  // (A on the chip: it opens)
        });
        x += w + 4;
    }
}

static void drawDropdown(const App& app) {
    const Dropdown& d = app.dropdown;
    if (!d.open) return;
    const int visible = portrait() ? 17 : 10;  // (turned: a tall, narrow screen)
    const float dx = portrait() ? 6 : 40, dw = s_W - 2 * dx;
    const size_t chars = (size_t)((dw - 12) / 6.5f);
    const std::vector<size_t> shown = ddShown(d);  // (the rows its search bar lets through)
    size_t pos = 0;
    for (size_t k = 0; k < shown.size(); ++k)
        if (shown[k] == d.cursor) pos = k;
    size_t first = pos >= (size_t)visible / 2 ? pos - visible / 2 : 0;
    if (shown.size() > (size_t)visible && first + visible > shown.size()) first = shown.size() - visible;
    float h = 22 + std::max<size_t>(1, std::min<size_t>(visible, shown.size())) * 18 + 18;
    fx::glow(dx, 22, 0.78f, dw, h, 10, kGlow, 0.5f);
    fx::roundRect(dx, 22, 0.8f, dw, h, 10, kSel);
    fx::roundRect(dx, 22, 0.81f, dw, 18, 9, kBar);
    C2D_DrawRectSolid(dx, 31, 0.81f, dw, 9, kBar);  // square under the header
    C2D_Text t;
    C2D_TextParse(&t, s_buf, clip(d.title, chars).c_str());
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, dx + 6, 23, 0.85f, 0.45f, 0.45f, kText);
    {  // its search bar, under the rows
        const float by = 42 + std::max<size_t>(1, std::min<size_t>(visible, shown.size())) * 18;
        fx::roundRect(dx + 4, by, 0.82f, dw - 8, 16, 7, fx::alpha(kBlack, 0x50));
        std::string bar = d.filter.empty() ? "[Y] find by name" : "Find: " + d.filter + (s_ddTyping ? "_" : "") + "   [X] clear";
        if (!d.filter.empty() && shown.size() <= (d.multi ? 1u : 0u)) bar += "   (nothing matches)";
        textZ(clip(bar, chars), dx + 10, by + 1, 0.4f, d.filter.empty() ? kDim : kText, 0.85f);
    }
    for (int i = 0; i < visible && first + i < shown.size(); ++i) {
        size_t idx = shown[first + i];
        float y = 42 + i * 18;
        if (idx == d.cursor) fx::roundRect(dx + 4, y - 1, 0.82f, dw - 8, 17, 7, kBar);
        topHit(dx + 4, y - 1, dw - 8, 18, [idx](App& a) {
            if (!a.dropdown.open || idx >= a.dropdown.options.size()) return false;
            a.dropdown.cursor = idx;
            return true;
        });
        float tx = dx + 8;
        if (d.multi) {  // a tick box
            bool on = idx < d.on.size() && d.on[idx];
            fx::roundRect(tx, y + 2, 0.83f, 12, 12, 3, on ? kGood : fx::alpha(kText, 0x40));
            if (on) {
                C2D_DrawLine(tx + 2.5f, y + 8, kBlack, tx + 5, y + 11, kBlack, 1.8f, 0.84f);
                C2D_DrawLine(tx + 5, y + 11, kBlack, tx + 10, y + 4.5f, kBlack, 1.8f, 0.84f);
            }
            tx += 18;
        }
        C2D_Text o;
        C2D_TextParse(&o, s_buf, clip(d.options[idx], d.multi ? chars - 3 : chars).c_str());
        C2D_TextOptimize(&o);
        C2D_DrawText(&o, C2D_WithColor, tx, y, 0.85f, 0.45f, 0.45f, idx == d.cursor || (d.multi && d.on[idx]) ? kText : kDim);
    }
}

// ---- Board page: a row per catalog, each scrolls sideways ----
static float kBoardX = 44;  // (relayout: no rail on the left when turned)
static const float kBoardTop = 6;
// Home rows' poster size (Settings > Poster size): set by setPosterSize.
static float kBoardPosterW = 100, kBoardPosterH = 150, kBoardColW = 110, kBoardRowH = 194;
static int s_rowFull = 2;  // posters fully on the bottom screen in a row
static int s_posterSizeNow = 2;
static void setPosterSize(int size) {
    s_posterSizeNow = size;
    // Large: under 3 across, and the next row's posters peek in below. Normal: about 3.5. Small: about 4.5.
    static const float w[3] = {66, 82, 100}, col[3] = {72, 90, 110};
    size = std::max(0, std::min(2, size));
    kBoardPosterW = w[size];
    kBoardPosterH = roundf(w[size] * 1.5f);
    kBoardColW = col[size];
    kBoardRowH = kBoardPosterH + 44;  // the row's name above, the title below
    s_rowFull = std::max(1, (int)((portrait() ? pageSpanW() - 6 - kBoardX : 360 - kBoardX) / kBoardColW));
}

static float kBannerW = 350, kBannerH = 240;  // the whole top screen: the rows start on the bottom one (relayout)
static const size_t kBannerMax = 10;

static float rowMax(const BoardRow& r) {
    if (r.banner) return std::max(0.0f, (float)r.items.size() - 1);
    return std::max(0.0f, (float)r.items.size() - s_rowFull);
}

// Rows have different heights (the banner is taller): canvas top of row r, its height, the row at y.
static bool hasBanner(const App& app) { return !app.board.empty() && app.board[0].banner; }
static float rowTop(const App& app, size_t r) {
    if (!hasBanner(app) || r == 0) return kBoardTop + r * kBoardRowH;
    return kBoardTop + kBannerH + (r - 1) * kBoardRowH;
}
static float rowHeight(const App& app, size_t r) { return r == 0 && hasBanner(app) ? kBannerH : kBoardRowH; }
static int rowAt(const App& app, float cy) {
    for (size_t r = 0; r < app.board.size(); ++r)
        if (cy >= rowTop(app, r) && cy < rowTop(app, r) + rowHeight(app, r)) return (int)r;
    return -1;
}
static size_t firstRowBelow(const App& app, float cy) {  // first row whose bottom is below canvas y
    size_t r = 0;
    while (r < app.board.size() && rowTop(app, r) + rowHeight(app, r) < cy) ++r;
    return r;
}

// Sideways scroll of a row: follows its selection, momentum after a swipe.
static void rowUpdate(BoardRow& r) {
    if (r.banner && r.items.size() > kBannerMax) r.items.resize(kBannerMax);
    if (r.dragging) return;
    if (r.banner) {  // one title at a time, round and round: the scroll keeps going past the ends
        int n = (int)r.items.size();
        if (n > 0 && r.lastCol < (size_t)n && r.col != r.lastCol) {
            int d = (int)r.col - (int)r.lastCol;  // the short way round (last -> first is one step on)
            if (d > n / 2) d -= n;
            else if (d < -(n / 2)) d += n;
            r.target += d;
        } else if (r.lastCol == (size_t)-1) {
            r.target = r.scroll = (float)r.col;
        }
        r.lastCol = r.col;
        if (n > 0 && fabsf(r.target) > 2 * n) {  // keep the numbers small: whole loops off both
            float k = n * floorf(r.target / n);
            r.target -= k;
            r.scroll -= k;
        }
        r.scroll = fx::ease(r.scroll, r.target, 0.12f);  // a cross-fade of about half a second
        return;
    } else if (r.col != r.lastCol) {
        float t = r.target;
        if (r.col < t) t = (float)r.col;
        if (r.col > t + s_rowFull - 1) t = r.col - (s_rowFull - 1.0f);
        r.target = t;
        r.vel = 0;
        r.lastCol = r.col;
    }
    if (r.vel != 0) {
        r.target += r.vel;
        r.vel *= 0.92f;
        if (fabsf(r.vel) < 0.003f) r.vel = 0;
    }
    float hi = rowMax(r);
    if (r.target < 0 || r.target > hi) {
        r.target = std::max(0.0f, std::min(hi, r.target));
        r.vel = 0;
    }
    r.scroll = fx::ease(r.scroll, r.target, 0.25f);
}

// The banner: one big card (poster, name, type, description) sliding to the next title (kBannerOn: the theme's).

// A vertical gradient (top colours tl / tr, bottom bl / br) with round bottom corners (radius rl left, rr right).
static void roundedBottomGradient(float x, float y, float w, float h, float z, u32 tl, u32 tr, u32 bl, u32 br, float rl,
                                  float rr) {
    float R = std::min(h, std::max(rl, rr)), body = h - R;
    if (body > 0) C2D_DrawRectangle(x, y, z, w, body, tl, tr, fx::mix(tl, bl, body / h), fx::mix(tr, br, body / h));
    for (float a = std::max(0.0f, body); a < h; a += 0.5f) {  // half-pixel rows (the screens are drawn at 2x)
        float a1 = std::min(h, a + 0.5f), d = (a + 0.25f) - body;
        auto inset = [&](float r) {
            float c = d - (R - r);
            return r <= 0 || c <= 0 ? 0.0f : r - sqrtf(std::max(0.0f, r * r - c * c));
        };
        float il = inset(rl), ir = inset(rr), t0 = a / h, t1 = a1 / h;
        C2D_DrawRectangle(x + il, y + a, z, w - il - ir, a1 - a, fx::mix(tl, bl, t0), fx::mix(tr, br, t0), fx::mix(tl, bl, t1),
                          fx::mix(tr, br, t1));
    }
}

// Turned (the page across both screens): two cards side by side, the picked one on the left screen, the next on
// the right; moving on slides them along (the next comes in on the right, goes to the left, then off).
static bool bannerPair() { return portrait() && pageOnBottom(); }
static const float kBannerSlot = 240;  // a card's step: one screen across

static void drawBanner(const BoardRow& row, float y0, bool focus) {
    float x = kBoardX + s_dx + par(focus), w = kBannerW, h = kBannerH - 12;
    const bool pair = bannerPair();
    if (pair && s_bottomPass && y0 < 4) {  // the bottom screen starts 40 lower: the card smaller to fit, bottoms in line
        const float cut = std::min(4 - y0, bottomPageY() + 4), k = (h - cut) / h, w2 = w * k;
        y0 += cut, h -= cut;
        x += (w - w2) / 2, w = w2;  // (centred on its screen)
    }
    u32 card = focus ? kBannerOn : kSel;
    if (row.loaded && !row.items.empty()) {  // under a wide picture the card is the dark tint too
        const MetaItem& cur = row.items[row.col % row.items.size()];
        if (s_posters.has(PosterCache::big(cur.background)))
            card = fx::mix(card, kBlack, 0.55f);
    }
    if (focus && !pair) fx::glow(x, y0, 0.30f, w, h, 14, kGlow, 0.75f + 0.25f * sinf(fx::now() * 3.2f));
    if (!pair || !row.loaded || row.items.empty()) fx::roundRect(x, y0, 0.32f, w, h, 14, card);
    if (!row.loaded) {
        if (row.failed) text("Couldn't load " + row.title + ".", x + 14, y0 + h / 2 - 7, 0.45f, kDim);
        else fx::spinner(x + w / 2, y0 + h / 2, 14, 0.6f, kText);
        return;
    }
    if (row.items.empty()) return;
    const float tx = 128, tw = w - tx - 12;  // text column (no wide picture)
    int n = (int)row.items.size();
    int from = (int)floorf(row.scroll);
    // Moving on cross-fades: the title now stays, the next one's picture fades in over it while the words of
    // one fade out and the other's in (k runs past the ends; the title is k round the list).
    // Drawn a stage at a time for both (pictures, tints, shades, logos, words): every draw writes depth even where
    // it's see-through, so one title drawn whole first would hide parts of the other's lower layers.
    const float f = row.scroll - from;
    struct Layer {
        const MetaItem* m;
        float pa, ta, dz;  // picture alpha, words alpha, depth offset (the incoming one just above)
        bool wide, pic, logo;
        float pr[4];
        float bx;  // the card's left
    };
    Layer L[3];
    int nl = 0;
    if (pair) {  // side by side, sliding (no cross-fade)
        for (int k = from; k <= from + 2; ++k) {
            float bx = x + (k - row.scroll) * kBannerSlot;
            if (bx > s_W || bx + w < 0) continue;  // (not on this screen)
            Layer& l = L[nl++];
            l.m = &row.items[((k % n) + n) % n];
            l.pa = l.ta = 1;
            l.dz = 0;
            l.wide = l.pic = l.logo = false;
            l.bx = bx;
            const bool picked = focus && k == (int)lroundf(row.scroll);  // (the left screen's)
            u32 c = picked ? kBannerOn : kSel;
            if (s_posters.has(PosterCache::big(l.m->background))) c = fx::mix(c, kBlack, 0.55f);
            if (picked)
                fx::glow(bx, y0, 0.30f, w, h, 14, kGlow, 0.75f + 0.25f * sinf(fx::now() * 3.2f));
            fx::roundRect(bx, y0, 0.32f, w, h, 14, c);
        }
    } else {
        for (int k = from; k <= from + 1; ++k) {
            if (k != from && f < 0.002f) continue;
            Layer& l = L[nl++];
            l.m = &row.items[((k % n) + n) % n];
            l.pa = k == from ? 1.0f : f;
            l.ta = k == from ? 1.0f - f : f;
            l.dz = k == from ? 0 : 0.002f;
            l.wide = l.pic = l.logo = false;
            l.bx = x;
        }
    }
    u32 tint = fx::mix(card, kBlack, 0.55f);  // dark, see-through: the picture shows through
    for (int st = 0; st < 5; ++st)
        for (int li = 0; li < nl; ++li) {
            Layer& l = L[li];
            const MetaItem& m = *l.m;
            const float dz = l.dz, ta = l.ta, bx = l.bx;
            auto fade = [ta](u32 c) { return fx::alpha(c, (int)(((c >> 24) & 0xFF) * ta)); };
            if (st == 0) {  // the pictures
                PosterCache::setAlpha(l.pa);
                // the wide picture fills the whole card, its round corners cut from the picture (no masks)
                l.wide = !m.background.empty() &&
                         s_posters.drawCoverRounded(PosterCache::big(m.background), bx, y0, w, h, 0.33f + dz, 14);
                l.pic = l.wide || s_posters.draw(PosterCache::big(m.poster), bx + w - 158, y0 + 8, 150, h - 16, 0.33f + dz, l.pr);
                PosterCache::setAlpha(1);
                if (l.wide) l.pr[0] = bx, l.pr[1] = y0, l.pr[2] = w, l.pr[3] = h;
                else if (l.pic) fx::roundCorners(l.pr[0], l.pr[1], 0.335f + dz, l.pr[2], l.pr[3], kRound, card);
                else posterTile(m.poster, s_posters.has(m.poster) ? "" : m.name, bx + 12, y0 + 14, PosterCache::kMaxW,
                                PosterCache::kMaxH, true, card);
            } else if (st == 1 && l.pic) {  // darker towards the bottom
                float fy = l.pr[1] + l.pr[3] * 0.55f, fh = l.pr[1] + l.pr[3] - fy;
                u32 t0 = fx::alpha(tint, 0), t1 = fx::alpha(tint, (int)(0xA0 * ta));
                if (l.wide) roundedBottomGradient(bx, fy, w, fh, 0.34f + dz, t0, t0, t1, t1, 14, 14);  // round with the card
                else C2D_DrawRectangle(bx, fy, 0.34f + dz, w, fh + 1, t0, t0, t1, t1);
            } else if (st == 2 && l.wide) {  // shade behind the words, fading out to the right, down into the round corner
                // fades in from nothing at its top (no edge), darkest at the bottom left, gone at the right
                u32 sh = fx::alpha(kBlack, (int)(0x90 * ta)), mid = fx::alpha(kBlack, (int)(0x58 * ta)), none = fx::alpha(kBlack, 0);
                const float sw = std::min(290.0f, w);
                C2D_DrawRectangle(bx, y0 + h - 180, 0.345f + dz, sw, 50, none, none, mid, none);
                roundedBottomGradient(bx, y0 + h - 130, sw, 130, 0.345f + dz, mid, none, sh, none, 14, sw < w ? 0 : 14);
            } else if (st == 3 && l.pic) {  // the logo fades with the words
                float r4[4];
                PosterCache::setAlpha(ta);
                l.logo = s_posters.draw(PosterCache::logo(m.logo), bx + 18, y0 + h - 120, 160, 34, 0.4f + dz, r4, true);
                PosterCache::setAlpha(1);
            } else if (st == 4 && l.pic) {
                float iy = y0 + h - 120;
                if (l.logo) {
                    iy += 38;
                } else {
                    textZ(clip(m.name, 24), bx + 18, iy, 0.62f, fade(kBannerText), 0.5f + dz);
                    iy += 22;
                }
                textZ(typeLabel(m.type) + (m.year.empty() ? "" : "  -  " + m.year), bx + 18, iy, 0.4f, fade(kGlow), 0.5f + dz);
                iy += 15;
                const std::vector<std::string>& lines = wrapLines(m.description, std::min(218.0f, w - 36), 0.4f);
                int maxLines = (int)((y0 + h - 30 - iy) / 12);
                for (int i = 0; i < (int)lines.size() && i < maxLines; ++i) {
                    std::string l2 = lines[i];
                    if (i == maxLines - 1 && (int)lines.size() > maxLines) l2 = clip(l2 + "...", l2.size());
                    textZ(l2, bx + 18, iy + i * 12, 0.4f, fade(kBannerText), 0.5f + dz);
                }
            } else if (st == 4) {  // no picture: the poster on the left (drawn with the pictures), words beside it
                text(clip(row.title, 40), bx + tx, y0 + 12, 0.4f, fade(kGlow));
                float y = y0 + 28;
                std::vector<std::string> name = wrapLines(m.name, tw, 0.7f);
                for (size_t i = 0; i < name.size() && i < 2; ++i, y += 21)
                    text(i == 1 && name.size() > 2 ? clip(name[i] + "...", name[i].size()) : name[i], bx + tx, y, 0.7f, fade(kBannerText));
                std::string meta = typeLabel(m.type) + (m.year.empty() ? "" : "  -  " + m.year);
                text(meta, bx + tx, y + 2, 0.42f, fade(fx::mix(kBannerText, kBlack, 0.35f)));
                y += 22;
                int maxLines = (int)((y0 + h - 22 - y) / 13);
                const std::vector<std::string>& lines = wrapLines(m.description, tw, 0.42f);
                for (int i = 0; i < (int)lines.size() && i < maxLines; ++i) {
                    std::string l2 = lines[i];
                    if (i == maxLines - 1 && (int)lines.size() > maxLines) l2 = clip(l2 + "...", l2.size());
                    text(l2, bx + tx, y + i * 13, 0.42f, fade(kBannerText));
                }
            }
        }
    PosterCache::setAlpha(1);
    if (focus) hint("[A] open   [Y] see all", x + 12, y0 + h - 21, 0.4f, kBannerText);  // stays put while titles slide
    for (int i = 0; i < n; ++i) {
        bool on = (size_t)i == row.col;
        C2D_DrawCircleSolid(x + w - 14 - (n - 1 - i) * 10, y0 + h - 12, 0.45f, on ? 3 : 2, on ? kBannerText : fx::mix(kBannerText, kBlack, 0.35f));
    }
}

// Turned (portrait): the bottom screen shows the title picked on the top screen's page: poster, name, facts, story.
static void drawMetaPanel(const MetaItem* m, const std::string& rowTitle, const std::string& hints) {
    float hintTop = hintFit(hints, 6, s_H - 18, 0.4f, kDim);
    if (!m) {
        if (!rowTitle.empty()) text(clip(rowTitle, 36), 6, 8, 0.5f, kDim);
        return;
    }
    float r[4], x = 6, y = 6;
    if (s_posters.draw(m->poster, 6, 6, PosterCache::kMaxW, PosterCache::kMaxH, 0.40f, r)) {
        fx::roundCorners(r[0], r[1], 0.42f, r[2], r[3], 6, kBg);
        x = r[0] + r[2] + 6;
    }
    const float wrap = s_W - x - 6;
    if (!rowTitle.empty()) text(clip(rowTitle, (size_t)(wrap / 5.5f)), x, y, 0.38f, kGlow), y += 14;
    std::vector<std::string> name = wrapLines(m->name, wrap, 0.55f);
    for (size_t i = 0; i < name.size() && i < 4; ++i, y += 17) text(name[i], x, y, 0.55f, kText);
    y += 2;
    text(typeLabel(m->type) + (m->year.empty() ? "" : "  -  " + m->year), x, y, 0.4f, kDim);
    float ty = std::max(y + 18, 6.0f + PosterCache::kMaxH + 8);
    if (!m->description.empty()) scrollText(m->description, 6, ty, s_W - 12, hintTop - 4 - ty, 0.42f, kText);
}

// The catalog row that left / right scrolls: a dim glowing outline around it, sliding from row to row; there while
// the page is scrolled and the poster highlight is hidden too. Set once a frame by drawBoard.
static float s_rowRingY = -1, s_rowRingA = 0;

static void drawBoardPass(App& app, float screenW, bool glow, float gx, float gy) {
    (void)glow, (void)gx, (void)gy;  // the picked poster draws its own glow (posterTile)
    if (s_rowRingA > 0.02f) {
        const float x0 = kBoardX - 8 + s_dx, x1 = (portrait() ? pageSpanW() + s_dx : screenW) - 4;
        fx::outline(x0, s_rowRingY + s_dy - 5, 0.36f, x1 - x0, kBoardRowH - 3, 10, 1.2f, fx::alpha(kGlow, (int)(120 * s_rowRingA)),
                    0.9f);
    }
    size_t rFrom = firstRowBelow(app, -s_dy);
    for (size_t r = rFrom; r < rFrom + 5 && r < app.board.size(); ++r) {  // (turned: screens 400 / 320 tall)
        BoardRow& row = app.board[r];
        bool focusRow = r == app.boardRow && !s_selHidden;
        float y0 = rowTop(app, r) + s_dy;
        if (y0 > s_H) break;
        if (row.banner) {
            drawBanner(row, y0, focusRow);  // (turned: a card on each screen)
            continue;
        }
        text(clip(row.title, 40), kBoardX + s_dx, y0, 0.5f, focusRow ? kText : kDim);
        if (focusRow && !row.items.empty())
            hintRight(row.history ? "[X] remove   [Y] see all" : "[Y] see all", (portrait() ? pageSpanW() - 6 : 356) + s_dx, y0 + 1, 0.4f, kDim);  // the bottom screen ends at 360
        float py = y0 + 18;
        if (!row.loaded) {
            for (int c = 0; c < 6; ++c) {
                float x = kBoardX + c * kBoardColW + s_dx + par(false);
                fx::roundRect(x, py, 0.40f, kBoardPosterW, kBoardPosterH, kRound, row.failed ? kSel : fx::shimmer(kSel, x + py));
            }
            if (row.failed) text("Couldn't load this catalog.", kBoardX + 6 + s_dx, py + kBoardPosterH / 2 - 6, 0.45f, kDim);
            else fx::spinner((portrait() ? pageSpanW() / 2 : 200) + s_dx, py + kBoardPosterH / 2, 12, 0.6f, kText);
            continue;
        }
        if (row.items.empty()) {
            text("Nothing here.", kBoardX + 6 + s_dx, py + 30, 0.45f, kDim);
            continue;
        }
        size_t from = (size_t)std::max(0.0f, floorf(row.scroll - 1));
        for (size_t idx = from; idx < from + 9 && idx < row.items.size(); ++idx) {
            const MetaItem& m = row.items[idx];
            bool sel = focusRow && idx == row.col;
            float x = kBoardX + ((float)idx - row.scroll) * kBoardColW + s_dx + par(sel);
            if (x > screenW || x + kBoardPosterW < 0) continue;
            posterTile(m.poster, s_posters.has(m.poster) ? "" : m.name, x, py, kBoardPosterW, kBoardPosterH, true, kBg, sel);
            if (m.durationSeconds > 0 && m.resumeSeconds > 0) {  // progress bar, as in Stremio
                float f = std::min(1.0, m.resumeSeconds / m.durationSeconds);
                fx::roundRect(x + 4, py + kBoardPosterH - 8, 0.6f, kBoardPosterW - 8, 4, 2, kShade);
                fx::roundRect(x + 4, py + kBoardPosterH - 8, 0.65f, std::max(4.0f, (kBoardPosterW - 8) * f), 4, 2, kBar);
            }
            textCentered(clip(m.name, (int)(kBoardPosterW / 5.3f)), x + kBoardPosterW / 2, py + kBoardPosterH + 2 + (sel ? kBoardPosterH * 0.06f : 0), 0.36f,
                         sel ? kText : kDim, 0.5f);  // under the glow (light passes over it)
        }
    }
    flushGlow();
}

// The board's top screen as last laid out by drawBoard() (drawn again for the right eye).
static bool s_boardGlow = false;
static float s_boardGx = 0, s_boardGy = 0;

static void drawBoardTop(App& app) {
    targetClear(s_top, kBg);
    sceneBegin(s_top);
    s_dx = -topPageX();
    s_dy = -s_page.scroll;
    drawBoardPass(app, s_W, s_boardGlow, s_boardGx, s_boardGy);
    if (app.board.empty()) text(app.catalogs.empty() ? "No catalogs yet..." : "Nothing to show.", kBoardX, 30, 0.5f, kDim);
    drawJobBanner();
    drawRail(app);
}

static void drawBoard(App& app) {
    // The banner moves on by itself every few seconds while you look elsewhere.
    static float bannerAt = 0;
    if (hasBanner(app)) {
        BoardRow& b = app.board[0];
        if (app.boardRow == 0 || b.items.size() < 2) bannerAt = fx::now();
        else if (fx::now() - bannerAt > 6) {
            b.col = (b.col + 1) % std::min(b.items.size(), kBannerMax);
            bannerAt = fx::now();
        }
    }
    for (BoardRow& r : app.board) rowUpdate(r);
    bool glow = false;
    float gx = 0, gy = 0, selTop = 0, selH = kBoardRowH;
    std::string sel;
    if (app.boardRow < app.board.size()) {
        const BoardRow& row = app.board[app.boardRow];
        selTop = rowTop(app, app.boardRow);
        selH = rowHeight(app, app.boardRow);
        sel = std::to_string(app.boardRow) + ":" + std::to_string(row.col);
        if (!row.banner && row.loaded && row.col < row.items.size()) {
            animSel("board", kBoardX + ((float)row.col - row.target) * kBoardColW, selTop + 18, gx, gy);
            glow = true;
        }
    }
    {
        const bool ring = app.boardRow < app.board.size() && !app.board[app.boardRow].banner;
        if (ring) s_rowRingY = s_rowRingY < 0 || s_rowRingA < 0.02f ? selTop : fx::ease(s_rowRingY, selTop, 0.35f);
        s_rowRingA = fx::ease(s_rowRingA, ring ? 1.0f : 0.0f, 0.2f);
    }
    std::vector<float> tops;
    for (size_t r = 0; r < app.board.size(); ++r) tops.push_back(rowTop(app, r));
    pageUpdate("board", sel, selTop, selTop + selH - 6, rowTop(app, app.board.size()), tops, portrait() ? 0 : 240);
    if (!app.board.empty()) {  // the page was scrolled (stick, swipe): the selection moves to a row on screen
        // Only to a row that is wholly in view: where two rows don't both fit, moving to the other put this one out
        // of view, the page went back to it and the selection back again, every frame.
        float t = s_page.target;
        size_t r = app.boardRow;
        auto fits = [&](size_t k) { return rowTop(app, k) >= t && rowTop(app, k) + rowHeight(app, k) - 6 <= t + kPageVisible; };
        if (selTop < t) {
            while (r + 1 < app.board.size() && rowTop(app, r) < t) ++r;
        } else if (selTop + selH - 6 > t + kPageVisible) {
            while (r > 0 && rowTop(app, r) + rowHeight(app, r) - 6 > t + kPageVisible) --r;
        }
        if (r != app.boardRow && !fits(r)) r = app.boardRow;
        if (r != app.boardRow) {
            app.boardRow = r;
            const BoardRow& row = app.board[r];
            sel = std::to_string(r) + ":" + std::to_string(row.col);
            s_page.lastSel = sel;
            selTop = rowTop(app, r);
            selH = rowHeight(app, r);
            glow = false;
            if (!row.banner && row.loaded && row.col < row.items.size()) {
                animSel("board", kBoardX + ((float)row.col - row.target) * kBoardColW, selTop + 18, gx, gy);
                glow = true;
            }
        }
    }

    // Posters wanted: the selection, then the rows on the two screens, then the next row.
    std::vector<std::string> want;
    if (const MetaItem* m = boardItem(app)) want.push_back(m->poster);
    if (hasBanner(app) && app.board[0].loaded && !app.board[0].items.empty()) {  // the banner's title and its neighbours
        const BoardRow& b = app.board[0];
        int n = (int)std::min(b.items.size(), kBannerMax), c = (int)b.col;
        for (int d : {0, 1, -1}) {
            const MetaItem& m = b.items[((c + d) % n + n) % n];
            want.push_back(PosterCache::big(m.background));
            if (m.background.empty()) want.push_back(PosterCache::big(m.poster));
            want.push_back(PosterCache::logo(m.logo));
        }
    }
    size_t rFrom = firstRowBelow(app, s_page.scroll);
    for (size_t r = rFrom; r < rFrom + 5 && r < app.board.size(); ++r) {
        const BoardRow& row = app.board[r];
        size_t from = (size_t)std::max(0.0f, floorf(row.scroll));
        for (size_t c = from; c < from + 9 && c < row.items.size(); ++c) want.push_back(row.items[c].poster);
    }
    s_posters.want(want);

    s_boardGlow = glow, s_boardGx = gx, s_boardGy = gy;
    drawBoardTop(app);

    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    if (!pageOnBottom()) {  // (Settings: the picked title's details on the bottom screen)
        const MetaItem* m = boardItem(app);
        const BoardRow* row = app.boardRow < app.board.size() ? &app.board[app.boardRow] : nullptr;
        drawMetaPanel(m, row ? row->title : "", row && row->history ? "[A] open  [X] remove  [Y] see all" : "[A] open  [X] library  [Y] see all");
        drawStatus(app.status, s_H - 22);
        return;
    }
    s_dx = -bottomPageX();
    s_dy = -s_page.scroll - bottomPageY();
    float keep = s_par;
    s_par = 0;  // the bottom screen stays flat
    s_bottomPass = true;
    drawBoardPass(app, bottomScreenW(), glow, gx, gy);
    s_bottomPass = false;
    s_par = keep;
    drawStatus(app.status, s_H - 4);
}

// Touch on the page (bottom screen): drag up/down scrolls the page, sideways on a Board
// row scrolls the row, a tap picks a title, a tap on the picked one opens it (adds KEY_A).
struct TouchDrag {
    bool on = false, decided = false, sideways = false;
    float sx = 0, sy = 0, lx = 0, ly = 0, startPage = 0, startRow = 0;
    int row = -1;
};
static TouchDrag s_drag;

static float stretch(float t, float hi) {  // rubber-band past the ends
    if (t < 0) return t * 0.35f;
    if (t > hi) return hi + (t - hi) * 0.35f;
    return t;
}

// Show the hidden highlight on a title in view: the board's row in focus (kept on screen as the page scrolls) at
// its first whole poster; a grid's cursor is already on a row in view.
static void revealSelection(App& app) {
    s_selHidden = false;
    if (app.view != View::Home || app.boardRow >= app.board.size()) return;
    BoardRow& r = app.board[app.boardRow];
    if (r.banner || r.items.empty()) return;
    size_t c = (size_t)std::max(0.0f, ceilf(r.target - 0.05f));
    r.col = std::min(r.items.size() - 1, c);
    r.lastCol = r.col;  // in view: no scrolling
    s_page.lastSel = std::to_string(app.boardRow) + ":" + std::to_string(r.col);
}

// Settings' list on the bottom screen (drawBottomRows): a tap picks a row, a tap on the picked row is A (changes
// it), a drag up or down scrolls the list.
static bool listOnBottom(const App& app) {
    return (app.view == View::Settings || app.view == View::Streams) && !app.screen.grid && !kb_active();
}
static bool bottomListTouch(App& app, u32& down, u32 held) {
    static bool on = false, moved = false;
    static float sy = 0;
    static size_t startCur = 0;
    static int tapRow = -1;
    Screen& s = app.screen;
    if (!listOnBottom(app) || s.rows.empty() || app.dropdown.open) {
        on = false;
        return false;
    }
    touchPosition tp = {0, 0};
    if (down & KEY_TOUCH) {
        applog::readTouch(tp);
        on = true, moved = false, sy = tp.py, startCur = s.cursor;
        int r = (int)floorf((tp.py - (kBotRowTop - 1)) / kBotRowH);
        tapRow = r >= 0 && r < s_bottomListRows ? (int)(s_bottomListFirst + r) : -1;
        return true;
    }
    if (!on) return false;
    if (held & KEY_TOUCH) {
        applog::readTouch(tp);
        float dy = tp.py - sy;
        if (fabsf(dy) > 10) moved = true;
        if (moved) {  // the finger up: the list moves up, further rows come
            long c = (long)startCur - (long)(dy / kBotRowH);
            s.cursor = (size_t)std::max(0L, std::min((long)s.rows.size() - 1, c));
        }
        return true;
    }
    on = false;  // let go
    if (!moved && tapRow >= 0 && tapRow < (int)s.rows.size()) {
        if ((size_t)tapRow == s.cursor) down |= KEY_A;
        else s.cursor = (size_t)tapRow;
    }
    return true;
}

static bool pageInput(App& app, u32& down, u32 held) {
    bool board = app.view == View::Home;
    bool grid = !board && tabView(app) && app.screen.grid;
    TouchDrag& d = s_drag;
    s_stick = 0;
    if ((!board && !grid) || app.dropdown.open) {
        d.on = false;
        s_page.dragging = false;
        return false;
    }
    circlePosition cp, cs;
    readCircle(cp);
    readCstick(cs);
    int sy = abs(cs.dy) > abs(cp.dy) ? cs.dy : cp.dy;
    if (abs(sy) > 24) s_stick = std::max(-1.0f, std::min(1.0f, (sy - (sy > 0 ? 24 : -24)) / 120.0f));
    // Sideways: the row in focus scrolls freely (the highlight stays where it is, hidden), faster the further pushed.
    int sx = abs(cs.dx) > abs(cp.dx) ? cs.dx : cp.dx;
    float stickX = abs(sx) > 24 ? std::max(-1.0f, std::min(1.0f, (sx - (sx > 0 ? 24 : -24)) / 120.0f)) : 0;
    if (stickX != 0 && board && !d.on && app.boardRow < app.board.size()) {
        BoardRow& r = app.board[app.boardRow];
        if (!r.banner && r.loaded) {
            r.vel = 0;
            r.target = std::max(0.0f, std::min(rowMax(r), r.target + stickX * fabsf(stickX) * 0.3f));
            s_selHidden = true;
        }
    }
    if (s_stick != 0 && !d.on) s_selHidden = true;
    struct {
        float px = 0, py = 0;
    } tp;  // (the cursor's touch may lie on the top screen: above / beside the bottom one)
    bool touching = held & KEY_TOUCH;
    if (touching || (down & KEY_TOUCH)) applog::touchExact(tp.px, tp.py);
    if (down & KEY_TOUCH) {
        d = TouchDrag();
        d.on = true;
        d.sx = d.lx = tp.px;
        d.sy = d.ly = tp.py;
        d.startPage = s_page.scroll;
        s_page.vel = 0;
        s_page.target = s_page.scroll;
        if (board) {
            float cy = tp.py + s_page.scroll + bottomPageY();
            // the picked title's details on the bottom screen: sideways drags move the row in focus
            int r = !pageOnBottom() ? (int)app.boardRow : rowAt(app, cy);
            if (r >= 0 && (size_t)r < app.board.size()) {
                d.row = r;
                d.startRow = app.board[r].scroll;
                app.board[r].vel = 0;
                app.board[r].target = app.board[r].scroll;
            }
        }
        return true;
    }
    if (!d.on) return false;
    if (touching) {
        float dx = tp.px - d.sx, dy = tp.py - d.sy;
        if (!d.decided && (fabsf(dx) > 6 || fabsf(dy) > 6)) {
            d.decided = true;
            d.sideways = board && d.row >= 0 && fabsf(dx) > fabsf(dy);
            if (d.sideways) app.board[d.row].dragging = true;
            else s_page.dragging = true;
            if (!d.sideways || !app.board[d.row].banner) s_selHidden = true;
        }
        if (d.decided && d.sideways && (size_t)d.row < app.board.size() && !app.board[d.row].banner) {
            BoardRow& r = app.board[d.row];
            r.scroll = r.target = stretch(d.startRow - dx / kBoardColW, rowMax(r));
            r.vel = r.vel * 0.5f - (tp.px - d.lx) / kBoardColW * 0.5f;
        } else if (d.decided) {
            s_page.scroll = s_page.target = stretch(d.startPage - dy, s_page.hi);
            s_page.vel = s_page.vel * 0.5f - (tp.py - d.ly) * 0.5f;
        }
        d.lx = tp.px;
        d.ly = tp.py;
        return true;
    }
    d.on = false;  // released
    if (d.decided) {
        if (d.sideways && (size_t)d.row < app.board.size()) {
            BoardRow& r = app.board[d.row];
            r.dragging = false;
            if (r.banner) {  // a swipe flips to the next / previous title
                float dx = d.lx - d.sx;
                size_t n = r.items.size();
                if (n && dx < -20) r.col = (r.col + 1) % n;
                if (n && dx > 20) r.col = (r.col + n - 1) % n;
            }
        }
        s_page.dragging = false;
        return true;
    }
    // A tap.
    float cx = d.sx + bottomPageX(), cy = d.sy + s_page.scroll + bottomPageY();
    app.chip = -1;
    if (!pageOnBottom()) {  // the bottom screen is the picked title's panel: a tap opens it
        if (s_selHidden) revealSelection(app);
        else down |= KEY_A;
        return true;
    }
    if (board) {
        if (d.row < 0 || (size_t)d.row >= app.board.size()) return true;
        BoardRow& row = app.board[d.row];
        if (row.banner) {  // the card: tap = pick it, tap again = open the title
            if (!row.loaded || row.items.empty()) return true;
            if (bannerPair() && cx - kBoardX >= kBannerSlot - 8) {  // turned: the next card, on the right
                row.col = (row.col + 1) % std::min(row.items.size(), kBannerMax);
                app.boardRow = d.row;
                s_selHidden = false;
                s_page.lastSel = std::to_string(app.boardRow) + ":" + std::to_string(row.col);  // (a tap doesn't move the page)
                return true;
            }
            if ((size_t)d.row == app.boardRow && !s_selHidden) down |= KEY_A;
            else app.boardRow = d.row, s_page.lastSel = std::to_string(app.boardRow) + ":" + std::to_string(row.col);
            s_selHidden = false;
            return true;
        }
        float py = cy - rowTop(app, d.row) - 18;
        if (py < 0 || py > kBoardPosterH + 14 || !row.loaded) return true;
        int i = (int)floorf((cx - kBoardX) / kBoardColW + row.scroll);
        float within = cx - (kBoardX + (i - row.scroll) * kBoardColW);
        if (i < 0 || (size_t)i >= row.items.size() || within > kBoardPosterW) return true;
        if ((size_t)d.row == app.boardRow && (size_t)i == row.col && !s_selHidden) {
            down |= KEY_A;
        } else {
            s_selHidden = false;
            app.boardRow = d.row;
            row.col = i;
            row.lastCol = i;  // on screen already: no scrolling
            s_page.lastSel = std::to_string(app.boardRow) + ":" + std::to_string(row.col);
        }
    } else {
        Screen& sc = app.screen;
        int r = (int)floorf((cy - kGridY) / kCellH), c = (int)floorf((cx - kGridX) / kCellW);
        float py = cy - (kGridY + r * kCellH);
        if (r < 0 || c < 0 || c >= kGridCols || py > kPosterH + 14) return true;
        size_t idx = (size_t)r * kGridCols + c;
        if (idx >= sc.rows.size()) return true;
        if (idx == sc.cursor && !s_selHidden) {
            down |= KEY_A;
        } else {
            s_selHidden = false;
            sc.cursor = idx;
            s_page.lastSel = std::to_string(idx);
        }
    }
    return true;
}

// Board input (D-pad moves, A opens, Y see all, X library).
static void boardInput(App& app, u32 down, u32 repeat) {
    if (app.board.empty()) return;
    BoardRow& row = app.board[app.boardRow];
    if (repeat & KEY_DOWN) app.boardRow = std::min(app.board.size() - 1, app.boardRow + 1);
    if (repeat & KEY_UP) app.boardRow = app.boardRow > 0 ? app.boardRow - 1 : 0;
    if (row.banner && !row.items.empty()) {  // the banner goes round
        size_t n = row.items.size();
        if (repeat & KEY_RIGHT) row.col = (row.col + 1) % n;
        if (repeat & KEY_LEFT) row.col = (row.col + n - 1) % n;
    } else {
        if ((repeat & KEY_RIGHT) && row.col + 1 < row.items.size()) ++row.col;
        if ((repeat & KEY_LEFT) && row.col > 0) --row.col;
    }
    const MetaItem* m = boardItem(app);
    BoardRow& cur = app.board[app.boardRow];
    if ((down & KEY_A) && m) {
        app.status.clear();
        app.fromBoard = true;
        app.itemsSource = cur.history ? ItemsSource::History : ItemsSource::Catalog;
        MetaItem item = *m;
        if (cur.history && item.resumeVideoId.empty()) app.itemsSource = ItemsSource::Catalog;
        openItem(app, item);
    } else if ((down & KEY_Y) && cur.loaded && !cur.items.empty()) {
        if (cur.history) {
            app.tab = Tab::Board;
            app.fromBoard = false;
            openList(app, ItemsSource::History, "Continue watching", cur.items);
        } else {
            discoverCatalog(app, cur.catalog, "");
        }
    } else if ((down & KEY_X) && m) {
        if (cur.history) removeFromContinue(app, *m);
        else toggleLibrary(app, *m);
    }
}

// Tab screens' input, before the list's own. true = handled.
static bool uiInput(App& app, u32 down, u32 repeat) {
    Dropdown& d = app.dropdown;
    if (d.open && d.chip >= 0 && chipView(app) && (down & (KEY_ZL | KEY_ZR))) {
        // ZL / ZR: the dropdown of the chip before / after this one
        const int n = chipCount(app);
        int c = (d.chip + ((down & KEY_ZR) ? 1 : -1) + n) % n;  // (round from either end)
        if (n > 1) {
            closeDropdown(app);  // (ticks applied first)
            app.chip = c;
            activateChip(app);
        }
        return true;
    }
    if (d.open) {
        // (moves go along the rows the filter shows)
        std::vector<size_t> shown = ddShown(d);
        size_t n = shown.size(), at = 0;
        for (size_t k = 0; k < n; ++k)
            if (shown[k] == d.cursor) at = k;
        if (n) {
            if (repeat & KEY_DOWN) at = (at + 1) % n;
            if (repeat & KEY_UP) at = (at + n - 1) % n;
            if (repeat & KEY_R) at = std::min(n - 1, at + 10);
            if (repeat & KEY_L) at = at > 10 ? at - 10 : 0;
            d.cursor = shown[at];
        }
        if (down & KEY_Y) {  // its search bar
            kb_open_for(("Find in " + d.title.substr(0, d.title.find("  ("))).c_str(), 40, kDropKeyboard);
            kb_set_text(d.filter.c_str());
            s_ddTyping = true;
            return true;
        }
        if ((down & KEY_X) && !d.filter.empty()) {
            ddSetFilter(d, "");
            return true;
        }
        if (!n && (down & KEY_A)) return true;  // (nothing matches)
        if (down & KEY_B) {
            closeDropdown(app);
        } else if ((down & KEY_A) && d.multi) {  // tick / untick; the first row ("Any") clears them
            size_t i = d.cursor;
            if (i == 0) std::fill(d.on.begin(), d.on.end(), false);
            else d.on[i] = !d.on[i];
            bool any = false;
            for (size_t k = 1; k < d.on.size(); ++k) any = any || d.on[k];
            d.on[0] = !any;
            d.changed = true;
        } else if (down & KEY_A) {
            d.open = false;
            auto pick = d.pick;
            size_t i = d.cursor;
            app.chip = -1;
            pick(app, i);
        }
        return true;
    }
    if (tabView(app) && (down & (KEY_L | KEY_R))) {
        const int n = (int)Tab::Count;  // Board, Discover, Library, Search, Settings
        int step = (down & KEY_R) ? 1 : n - 1, next = (int)app.tab;
        for (int tries = 0; tries < n; ++tries) {
            next = (next + step) % n;
            if ((Tab)next == Tab::Library && app.authKey.empty()) continue;
            if ((Tab)next == Tab::Search && !app.searchAvailable) continue;
            break;
        }
        switchTab(app, (Tab)next);
        return true;
    }
    if (app.view == View::Home) {
        boardInput(app, down, repeat);
        return true;
    }
    if (chipView(app) && (down & (KEY_ZL | KEY_ZR))) {
        // ZL / ZR: step along the header chips from anywhere on the page (YouTube: switch section at once)
        int n = chipCount(app), step = (down & KEY_ZR) ? 1 : -1;
        int from = app.chip >= 0 ? app.chip : app.view == View::YouTube ? s_ytSection : (step > 0 ? -1 : n);
        int c = ((from + step) % n + n) % n;  // (round from either end: ZL on the first goes to the last)
        app.chip = c;
        if (app.view == View::YouTube && c != s_ytSection) activateChip(app);
        return true;
    }
    if (chipView(app)) {
        if (app.chip >= 0) {
            int n = chipCount(app);
            if (repeat & KEY_RIGHT) app.chip = std::min(n - 1, app.chip + 1);
            if (repeat & KEY_LEFT) app.chip = std::max(0, app.chip - 1);
            if ((repeat & KEY_DOWN) || (down & KEY_B)) app.chip = -1;
            else if (down & KEY_A) activateChip(app);
            else if (down & KEY_Y) clearChip(app);
            return true;
        }
        if (app.view == View::YouTube) {  // a list: Up on its first row reaches the chips
            if ((repeat & KEY_UP) && ytCursor() == 0) {
                app.chip = s_ytSection;
                return true;
            }
        } else if ((repeat & KEY_UP) && app.screen.cursor < (size_t)kGridCols) {
            app.chip = 0;
            return true;
        }
    }
    if (app.view == View::Streams && (down & KEY_X)) {
        openSourceFilters(app);
        return true;
    }
    if (app.view == View::Items && (down & KEY_X) && app.screen.ref() >= 0 && app.screen.ref() < (int)app.items.size()) {
        if (app.itemsSource == ItemsSource::History) {
            app.itemRef = app.screen.ref();
            MetaItem m = app.items[app.screen.ref()];
            removeFromContinue(app, m);
        } else {
            toggleLibrary(app, app.items[app.screen.ref()]);
        }
        return true;
    }
    return false;
}

static void openStreams(App& app, const std::string& videoId, const std::string& label);  // (a party host: asked first)
static void openStreamsList(App& app, const std::string& videoId, const std::string& label) {
    app.videoId = videoId;
    app.videoLabel = label;
    app.cursorStreams = 1;  // the first source (row 0 is Sort & filter)
    if (s_checker.cachedStreams(app.current.type, videoId, app.streams)) {
        app.status.clear();
        showStreams(app);
        return;
    }
    struct R { StreamResult res; };
    R* r = new R();
    std::string type = app.current.type;
    bool strict = app.settings.requireKnownAudio;
    auto addons = app.addons.shared();  // (the list may be replaced meanwhile)
    runJob("Asking addons for sources",
        [r, addons, type, videoId, strict] { r->res = fetchStreams(*addons, type, videoId, strict); },
        [r, &app](bool canceled) {
            if (!canceled) {
                app.streams = std::move(r->res);
                showStreams(app);
                bool any = false;
                for (bool off : app.screen.off) any = any || !off;
                app.status = app.streams.accepted.empty() ? "No playable sources for this one."
                           : !any ? "Only the PC helper can play these sources (it isn't running, or is off in Settings)." : "";
            }
            delete r;
        });
    if (s_job) s_job->quiet = true;  // a plain spinner while the addons answer
}

// The episode to show first: the one being watched (or the next one when it was finished),
// else the first of season 1.
static int resumeIndex(const App& app, std::string focus) {
    if (focus.empty())
        for (const MetaItem& l : app.library)
            if (l.id == app.current.id) focus = l.resumeVideoId;
    std::vector<storage::HistoryEntry> hist = storage::loadHistory();  // newest first
    if (focus.empty())
        for (const storage::HistoryEntry& h : hist)
            if (h.metaId == app.current.id) {
                focus = h.videoId;
                break;
            }
    bool finished = false;
    for (const storage::HistoryEntry& h : hist)
        if (h.videoId == focus) {
            finished = h.duration > 0 && h.position > h.duration - 60;
            break;
        }
    int idx = -1;
    for (int i = 0; i < (int)app.episodes.size(); ++i)
        if (app.episodes[i].id == focus) idx = i;
    if (idx < 0) return 0;
    if (finished && idx + 1 < (int)app.episodes.size()) ++idx;
    return idx;
}

static void startTrailer(App& app);
static void stopTrailer(App& app);

// Opens the title page at once and fills in the details and episodes when they arrive.
static void openEpisodes(App& app, const std::string& focusVideoId) {
    stopTrailer(app);
    app.trailerTried = false;
    struct R { MetaDetails d; bool ok = false; std::string err; };
    R* r = new R();
    MetaItem item = app.current;
    auto addons = app.addons.shared();  // (the list may be replaced meanwhile)
    cancelBackground();  // catalog paging resumes when the list is back
    app.episodes.clear();
    app.details = MetaDetails();
    app.details.poster = item.poster;
    if (item.resumeVideoId.empty()) app.details.description = item.description;  // (resume items keep a label there)
    app.details.releaseInfo = item.year;
    app.episodesLoading = true;
    app.episodeRef = 0;
    app.titleOnButton = true;
    app.seasonOpen = false;
    app.titleTop = 0;
    app.titleScroll = 0;
    showEpisodes(app);
    bool started = runBackground("Loading details",
        [r, addons, item] { r->ok = fetchDetails(*addons, item, r->d, r->err); },
        [r, &app, focusVideoId, item](bool canceled) {
            if (!canceled && app.current.id == item.id) {
                app.episodesLoading = false;
                if (r->ok) {
                    MetaDetails& d = r->d;
                    if (d.poster.empty()) d.poster = app.details.poster;
                    if (d.description.empty()) d.description = app.details.description;
                    if (d.releaseInfo.empty()) d.releaseInfo = app.details.releaseInfo;
                    app.episodes = std::move(d.episodes);
                    d.episodes.clear();
                    app.details = std::move(d);
                    if (!app.episodes.empty()) {
                        app.episodeRef = resumeIndex(app, focusVideoId);
                        app.titleOnButton = false;
                    }
                    app.status.clear();
                } else if (isSeries(item.type)) {
                    app.status = "Episodes failed: " + r->err;
                }
                if (app.view == View::Episodes) showEpisodes(app);
            }
            delete r;
        });
    if (!started) {
        delete r;
        app.episodesLoading = false;
        app.status = "Busy, try again.";
    }
}

static const float kSeasonX = 8, kSeasonY = 6, kSeasonW = 150, kSeasonH = 24;
static const float kEpTop = 36, kEpRow = 46;

// The list was scrolled by hand: the shown rows follow, and the picked episode stays among them.
static void followEpisodeScroll(App& app, int first, int last) {
    app.titleTop = (int)roundf(app.titleScroll);
    if (app.titleOnButton || last < first) return;
    int lo = first + app.titleTop, hi = std::min(last, lo + 3);
    app.episodeRef = std::max(lo, std::min(hi, app.episodeRef));
}

// A finger on the episode list: moves it (a tap = on release, without moving).
struct EpisodeDrag {
    bool on = false, moved = false;
    float sx = 0, sy = 0, ly = 0, start = 0;
};
static EpisodeDrag s_epDrag;
static const float kSeasonRow = 20;
static const int kSeasonRows = 9;
static const float kPlayY = 70, kPlayW = 200, kPlayH = 48;
#define kPlayX ((portrait() ? 240.0f : 320.0f) / 2 - kPlayW / 2)  // (centred on the bottom screen, turned or not)

static int s_seasonTop = 0;  // first season row shown in the dropdown

static void drawSeasonDropdown(App& app) {
    std::vector<int> seasons = seasonsOf(app);
    int n = (int)seasons.size(), visible = std::min(n, kSeasonRows);
    int& top = s_seasonTop;
    if (app.seasonCursor < top) top = app.seasonCursor;
    if (app.seasonCursor >= top + visible) top = app.seasonCursor - visible + 1;
    top = std::max(0, std::min(top, n - visible));
    float y0 = kSeasonY + kSeasonH + 2, h = visible * kSeasonRow + 8;
    C2D_DrawRectSolid(0, 0, 0.74f, s_W, s_H, fx::alpha(kBlack, 0x60));
    fx::glow(kSeasonX, y0, 0.75f, kSeasonW, h, 8, kGlow, 0.5f);
    fx::roundRect(kSeasonX - 1, y0 - 1, 0.76f, kSeasonW + 2, h + 2, 9, kBar);
    fx::roundRect(kSeasonX, y0, 0.77f, kSeasonW, h, 8, kBg);
    int cur = currentSeason(app);
    for (int k = 0; k < visible; ++k) {
        int i = top + k;
        float y = y0 + 4 + k * kSeasonRow;
        if (i == app.seasonCursor) fx::roundRect(kSeasonX + 4, y, 0.78f, kSeasonW - 8, kSeasonRow - 1, 5, kSel);
        if (seasons[i] == cur) fx::roundRect(kSeasonX + 9, y + kSeasonRow / 2 - 3, 0.79f, 5, 5, 2.5f, kGood);
        textZ(seasonHeading(app, seasons[i]), kSeasonX + 20, y + 3, 0.47f, seasons[i] == cur ? kText : kDim, 0.8f);
    }
}

// Season dropdown row under a touch, or -1.
static int seasonDropdownAt(App& app, float px, float py) {
    std::vector<int> seasons = seasonsOf(app);
    int n = (int)seasons.size(), visible = std::min(n, kSeasonRows);
    int top = s_seasonTop;
    float y0 = kSeasonY + kSeasonH + 2 + 4;
    int k = (int)floorf((py - y0) / kSeasonRow);
    if (px < kSeasonX || px > kSeasonX + kSeasonW || py < y0 || k < 0 || k >= visible) return -1;
    return top + k;
}

// Round chips ("Drama", "Tom Burke") after a small label; stops at maxX.
static void chipRow(const std::string& label, const std::vector<std::string>& items, float x, float y, float maxX) {
    if (items.empty()) return;
    textZ(label, x, y + 2, 0.36f, kDim, 0.53f);
    float cx = x + 46;
    for (const std::string& it : items) {
        C2D_Text t;
        C2D_TextParse(&t, s_buf, it.c_str());
        C2D_TextOptimize(&t);
        float w, h;
        C2D_TextGetDimensions(&t, 0.4f, 0.4f, &w, &h);
        if (cx + w + 12 > maxX) break;
        fx::roundRect(cx, y, 0.52f, w + 12, 16, 8, C2D_Color32(0xFF, 0xFF, 0xFF, 0x26));
        C2D_DrawText(&t, C2D_WithColor, cx + 6, y + 2, 0.53f, 0.4f, 0.4f, kText);
        cx += w + 18;
    }
}

// Speaker (trailer sound) at (x, y), 24 x 20; crossed out when muted.
static void speakerIcon(float x, float y, bool muted, float z) {
    C2D_DrawRectSolid(x + 3, y + 7, z, 5, 6, kText);
    C2D_DrawTriangle(x + 6, y + 10, kText, x + 13, y + 3, kText, x + 13, y + 17, kText, z);
    if (muted) {
        C2D_DrawLine(x + 16, y + 6, kBtnA, x + 22, y + 14, kBtnA, 2, z);
        C2D_DrawLine(x + 22, y + 6, kBtnA, x + 16, y + 14, kBtnA, 2, z);
    } else {
        C2D_DrawLine(x + 16, y + 7, kText, x + 17, y + 10, kText, 1.6f, z);
        C2D_DrawLine(x + 17, y + 10, kText, x + 16, y + 13, kText, 1.6f, z);
        C2D_DrawLine(x + 19, y + 4, kText, x + 21, y + 10, kText, 1.6f, z);
        C2D_DrawLine(x + 21, y + 10, kText, x + 19, y + 16, kText, 1.6f, z);
    }
}

static const float kMuteY = 6, kMuteW = 30, kMuteH = 24;
#define kMuteX ((portrait() ? 240.0f : 320.0f) - 36)

static void drawTitle(App& app) {
    const MetaDetails& d = app.details;
    bool series = isSeries(app.current.type);
    int first = 0, last = -1;
    if (!app.episodes.empty()) seasonRange(app, currentSeason(app), first, last);
    int count = last - first + 1;
    if (!app.titleDragging && app.titleVel != 0) {
        float hi = (float)std::max(0, count - 4);
        app.titleScroll += app.titleVel;
        app.titleVel *= 0.92f;
        if (fabsf(app.titleVel) < 0.01f) app.titleVel = 0;
        if (app.titleScroll < 0 || app.titleScroll > hi) {
            app.titleScroll = std::max(0.0f, std::min(hi, app.titleScroll));
            app.titleVel = 0;
        }
        followEpisodeScroll(app, first, last);
    }
    app.titleTop = std::max(0, std::min(app.titleTop, std::max(0, count - 4)));
    if (!app.titleOnButton && last >= 0) {
        int k = app.episodeRef - first;
        if (k < app.titleTop) app.titleTop = k;
        if (k > app.titleTop + 3) app.titleTop = k - 3;
    }
    if (!app.titleDragging && app.titleVel == 0) app.titleScroll = fx::ease(app.titleScroll, (float)app.titleTop, 0.3f);

    std::string bigUrl = PosterCache::big(d.background);
    std::string logoUrl = PosterCache::logo(d.logo);
    std::vector<std::string> want = {bigUrl, logoUrl, d.poster, PosterCache::big(d.poster)};
    int top = (int)floorf(app.titleScroll);
    for (int i = first + top; i <= last && i < first + top + 6; ++i) want.push_back(app.episodes[i].thumbnail);
    s_posters.want(want);

    // ---- top screen: the wide picture (or the trailer) with the logo, facts, story, genres and cast
    targetClear(s_top, kBg);
    sceneBegin(s_top);
    if (app.trailerOn && s_player.isOpen() && !s_player.buffering()) app.trailerShown = true;
    bool video = app.trailerOn && s_player.isOpen() && app.trailerShown;  // no flipping back to the picture on a hiccup
    const bool tall = portrait();  // turned: the picture on top, the words under it
    const float picH = tall ? 136 : 240, textW = tall ? s_W - 20 : 262;
    if (video) s_player.draw(0, 0, s_W, picH, PictureMode::Fill);
    else if (d.background.empty() || !s_posters.drawCover(bigUrl, 0, 0, s_W, picH, 0.1f)) {
        if (tall) s_posters.draw(PosterCache::big(d.poster), s_W / 2 - 45, 0, 90, picH, 0.1f);
        else s_posters.draw(PosterCache::big(d.poster), 230, 0, 170, 240, 0.1f) || s_posters.draw(d.poster, 290, 30, 104, 156, 0.1f);
    }
    // shade the left, where the text goes, and the bottom (turned: the picture fades into the words below it)
    u32 a0 = fx::alpha(kBg, 0), aMid = fx::alpha(kBg, video ? 0x90 : 0xB0), aFull = fx::alpha(kBg, video ? 0xC8 : 0xE6);
    if (tall) {
        C2D_DrawRectangle(0, picH - 50, 0.2f, s_W, 50, a0, a0, kBg, kBg);
        C2D_DrawRectSolid(0, picH, 0.2f, s_W, s_H - picH, kBg);
    } else {
        C2D_DrawRectangle(0, 0, 0.2f, 270, 240, aFull, aMid, aFull, aMid);
        C2D_DrawRectangle(270, 0, 0.2f, 130, 240, aMid, a0, aMid, a0);
    }
    float r[4];
    float y = tall ? picH - 30 : 10;
    if (s_posters.draw(logoUrl, 12, y - 2, std::min(230.0f, textW), tall ? 48 : 62, 0.4f, r, true)) {
        y += tall ? 50 : 64;
    } else {
        std::vector<std::string> name = wrapLines(app.current.name, textW - 10, 0.75f);
        for (size_t i = 0; i < name.size() && i < 2; ++i, y += 24) text(name[i], 12, y, 0.75f, kText);
        y += 6;
    }
    std::string facts;
    for (const std::string& f : {d.releaseInfo, d.runtime, d.rating.empty() ? std::string() : "IMDb " + d.rating})
        if (!f.empty()) facts += (facts.empty() ? "" : "     ") + f;
    text(facts, 12, y, 0.48f, kText);
    y += 20;
    std::string body = d.description;
    if (!app.titleOnButton && last >= 0) {
        const Episode& e = app.episodes[app.episodeRef];
        body = episodeLabel(e) + (e.overview.empty() ? "" : "\n" + e.overview);
    }
    if (body.empty()) body = app.episodesLoading ? "Loading..." : "No description.";
    float chipsH = (d.genres.empty() ? 0 : 20) + (d.cast.empty() ? 0 : 20);
    scrollText(body, 12, y, textW, s_H - 4 - chipsH - y, 0.42f, kText);
    float cy = s_H - 2 - chipsH;
    chipRow("GENRES", d.genres, 12, cy, tall ? s_W - 4 : 300);
    if (!d.genres.empty()) cy += 20;
    chipRow("CAST", d.cast, 12, cy, s_W - 10);
    drawJobBanner(true);  // asking for sources: the spinner is on the bottom screen

    // ---- bottom screen: Play (movies) or the season picker and episodes
    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    float pulse = 0.75f + 0.25f * sinf(fx::now() * 3.2f);
    bool showMute = app.trailerOn;  // only once there is a trailer playing (not while the PC looks for one)
    if (!series) {
        fx::glow(kPlayX, kPlayY, 0.3f, kPlayW, kPlayH, 14, kGlow, pulse);
        fx::roundRect(kPlayX, kPlayY, 0.35f, kPlayW, kPlayH, 14, kBar);
        const float mid = s_W / 2;
        textCentered(app.titleResume > 0 ? "Resume " + clockText(app.titleResume) : "Play", mid, kPlayY + 13, 0.7f, kText);
        SourceChecker::State st = s_checker.state(SourceChecker::videoKey(app.current.type, app.current.id));
        if (s_job && s_job->quiet) fx::spinner(mid, kPlayY + kPlayH + 22, 11, 0.5f, kText);  // asking for sources
        else textCentered(st == SourceChecker::Playable      ? "Playable sources found"
                     : st == SourceChecker::NotPlayable ? "No playable sources found"
                                                        : "Checking sources...",
                     mid, kPlayY + kPlayH + 10, 0.42f, st == SourceChecker::Playable ? kGood : kDim);
        hintFit(showMute ? "[A] sources  [B] back  [X] trailer sound" : "[A] sources  [B] back", 6, s_H - 20, 0.4f, kDim);
    } else if (app.episodes.empty()) {
        if (app.episodesLoading) {
            fx::spinner(s_W / 2, 100, 12, 0.5f, kText);
            textCentered(app.current.type == "channel" ? "Loading videos..." : "Loading episodes...", s_W / 2, 124, 0.45f, kDim);
        } else {
            textCentered(app.current.type == "channel" ? "No videos found." : "No episodes found.", s_W / 2, 100, 0.45f, kDim);
        }
    } else {
        // Episodes (scrolling under the header)
        for (int i = first; i <= last; ++i) {
            float ey = kEpTop + (i - first - app.titleScroll) * kEpRow;
            if (ey > s_H || ey + kEpRow < kEpTop - kEpRow) continue;
            const Episode& e = app.episodes[i];
            bool sel = !app.titleOnButton && i == app.episodeRef;
            if (sel) {
                fx::glow(4, ey, 0.28f, s_W - 8, kEpRow - 4, 8, kGlow, pulse * 0.7f);
                fx::roundRect(4, ey, 0.3f, s_W - 8, kEpRow - 4, 8, kSel);
            }
            posterTile(e.thumbnail, "", 10, ey + 3, 64, 36, true, sel ? kSel : kBg);
            std::string name = (e.episode > 0 ? std::to_string(e.episode) + ". " : "") + (e.title.empty() ? episodeLabel(e) : e.title);
            text(clip(name, (size_t)((s_W - 100) / 7)), 82, ey + 4, 0.46f, sel ? kText : kDim);
            auto w = app.watched.find(e.id);
            bool done = w != app.watched.end() && w->second.second > 0 && w->second.first > w->second.second - 60;
            if (w != app.watched.end() && !done && w->second.first > 15 && w->second.second > 0) {
                float f = (float)std::min(1.0, w->second.first / w->second.second);
                const float bw = portrait() ? 90 : 120;
                fx::roundRect(82, ey + 26, 0.42f, bw, 4, 2, kShade);
                fx::roundRect(82, ey + 26, 0.43f, std::max(4.0f, bw * f), 4, 2, kBar);
                text(clockText(w->second.first), 88 + bw, ey + 21, 0.38f, kDim);
            } else {
                text(done ? "Watched" + (e.released.empty() ? "" : "  -  " + e.released) : e.released, 82, ey + 21, 0.38f,
                     done ? kGood : kDim);
            }
            SourceChecker::State st = s_checker.state(SourceChecker::videoKey(app.current.type, e.id));
            if (st == SourceChecker::Playable) C2D_DrawCircleSolid(s_W - 16, ey + 20, 0.45f, 3, kGood);
            else if (st == SourceChecker::NotPlayable) text("x", s_W - 20, ey + 12, 0.42f, kDim);
        }
        // Header: season picker over the list
        C2D_DrawRectSolid(0, 0, 0.55f, s_W, kEpTop - 2, kBg);
        if (app.titleOnButton) fx::glow(kSeasonX, kSeasonY, 0.56f, kSeasonW, kSeasonH, 8, kGlow, pulse);
        fx::roundRect(kSeasonX, kSeasonY, 0.57f, kSeasonW, kSeasonH, 8, app.titleOnButton ? kBar : kSel);
        textZ(seasonHeading(app, currentSeason(app)), kSeasonX + 10, kSeasonY + 4, 0.5f, kText, 0.6f);
        textZ("v", kSeasonX + kSeasonW - 16, kSeasonY + 4, 0.5f, kText, 0.6f);
        if (!portrait()) textZ(std::to_string(count) + (count == 1 ? " episode" : " episodes"), 170, kSeasonY + 6, 0.42f, kDim, 0.6f);
    }
    if (showMute) {  // trailer sound: tap it or press X
        fx::roundRect(kMuteX, kMuteY, 0.6f, kMuteW, kMuteH, 8, app.trailerOn ? kSel : fx::alpha(kSel, 0x80));
        speakerIcon(kMuteX + 3, kMuteY + 2, app.trailerMuted, 0.62f);
    }
    if (series && app.seasonOpen) drawSeasonDropdown(app);
    if (series && s_job && s_job->quiet) {  // asking for an episode's sources: the spinner over the list
        C2D_DrawCircleSolid(s_W / 2, 130, 0.7f, 24, fx::alpha(kBlack, 0x80));
        fx::spinner(s_W / 2, 130, 13, 0.72f, kText);
    }
    drawStatus(app.status, s_H - 2);
}

static void setTrailerMuted(App& app, bool muted) {
    app.trailerMuted = muted;
    if (app.trailerOn) s_player.setVolume(muted ? 0 : app.settings.volume);
}

static void back(App& app);

static void titleInput(App& app, u32 down, u32 repeat, u32 held) {
    bool tap = down & KEY_TOUCH;
    touchPosition t = {};
    if (tap) applog::readTouch(t);
    if (app.seasonOpen) {
        std::vector<int> seasons = seasonsOf(app);
        int n = (int)seasons.size();
        if (n == 0 || (down & KEY_B)) {
            app.seasonOpen = false;
            return;
        }
        if (repeat & KEY_DOWN) app.seasonCursor = (app.seasonCursor + 1) % n;
        if (repeat & KEY_UP) app.seasonCursor = (app.seasonCursor + n - 1) % n;
        int pick = (down & KEY_A) ? app.seasonCursor : -1;
        if (tap) {
            pick = seasonDropdownAt(app, t.px, t.py);
            if (pick < 0) app.seasonOpen = false;  // tap outside closes it
        }
        if (pick >= 0 && pick < n) {
            app.seasonOpen = false;
            int f, l;
            seasonRange(app, seasons[pick], f, l);
            app.episodeRef = f;
            app.titleTop = 0;
            app.titleScroll = 0;
            showEpisodes(app);
        }
        return;
    }
    if (down & KEY_B) {
        back(app);
        return;
    }
    if (app.trailerOn &&
        ((down & KEY_X) || (tap && t.px >= kMuteX && t.px < kMuteX + kMuteW && t.py >= kMuteY && t.py < kMuteY + kMuteH))) {
        setTrailerMuted(app, !app.trailerMuted);
        return;
    }
    if (app.episodes.empty()) {
        if (isSeries(app.current.type)) return;
        bool onPlay = tap && t.px >= kPlayX && t.px < kPlayX + kPlayW && t.py >= kPlayY && t.py < kPlayY + kPlayH;
        if ((down & KEY_A) || onPlay) openStreams(app, app.current.id, app.current.name);
        return;
    }
    std::vector<int> seasons = seasonsOf(app);
    int cur = currentSeason(app), first, last;
    seasonRange(app, cur, first, last);
    int si = (int)(std::find(seasons.begin(), seasons.end(), cur) - seasons.begin());
    {  // drag / swipe the episode list; the C-stick scrolls it too
        float hi = (float)std::max(0, last - first + 1 - 4);
        EpisodeDrag& g = s_epDrag;
        bool onSeason = t.px >= kSeasonX && t.px < kSeasonX + kSeasonW && t.py >= kSeasonY && t.py < kSeasonY + kSeasonH;
        if (tap && !onSeason && t.py >= kEpTop) {
            g = EpisodeDrag();
            g.on = true;
            g.sx = t.px;
            g.sy = g.ly = t.py;
            g.start = app.titleScroll;
            app.titleVel = 0;
            tap = false;  // decided on release
        } else if (g.on && (held & KEY_TOUCH)) {
            touchPosition tp = {};
            applog::readTouch(tp);
            float dy = tp.py - g.sy;
            if (!g.moved && fabsf(dy) > 6) g.moved = app.titleDragging = true;
            if (g.moved) {
                app.titleScroll = std::max(0.0f, std::min(hi, g.start - dy / kEpRow));
                app.titleVel = app.titleVel * 0.5f - (tp.py - g.ly) / kEpRow * 0.5f;
                followEpisodeScroll(app, first, last);
            }
            g.ly = tp.py;
        } else if (g.on) {  // released
            g.on = false;
            app.titleDragging = false;
            if (!g.moved) {
                tap = true;
                t.px = (u16)g.sx;
                t.py = (u16)g.sy;
            }
        }
        circlePosition cs;
        readCstick(cs);
        if (!g.on && abs(cs.dy) > 24) app.titleVel = -std::max(-1.0f, std::min(1.0f, cs.dy / 140.0f)) * 0.22f;
    }
    auto gotoSeason = [&](int idx) {
        int f, l;
        seasonRange(app, seasons[idx], f, l);
        app.episodeRef = f;
        app.titleTop = 0;
        app.titleScroll = 0;
        showEpisodes(app);
    };
    if ((repeat & KEY_LEFT) && si > 0) {
        gotoSeason(si - 1);
        return;
    }
    if ((repeat & KEY_RIGHT) && si + 1 < (int)seasons.size()) {
        gotoSeason(si + 1);
        return;
    }
    if (app.titleOnButton) {
        if (repeat & KEY_DOWN) app.titleOnButton = false;
        if (down & KEY_A) {
            app.seasonOpen = true;
            app.seasonCursor = si;
        }
    } else {
        if ((repeat & KEY_DOWN) && app.episodeRef < last) ++app.episodeRef;
        if (repeat & KEY_UP) {
            if (app.episodeRef > first) --app.episodeRef;
            else app.titleOnButton = true;
        }
        if (repeat & KEY_R) app.episodeRef = std::min(last, app.episodeRef + 4);
        if (repeat & KEY_L) app.episodeRef = std::max(first, app.episodeRef - 4);
        if (down & KEY_A) {
            const Episode& e = app.episodes[app.episodeRef];
            openStreams(app, e.id, episodeLabel(e));
            return;
        }
    }
    if (tap) {
        if (t.px >= kSeasonX && t.px < kSeasonX + kSeasonW && t.py >= kSeasonY && t.py < kSeasonY + kSeasonH) {
            app.titleOnButton = true;
            app.seasonOpen = true;
            app.seasonCursor = si;
        } else if (t.py >= kEpTop) {
            int idx = first + (int)floorf((t.py - kEpTop) / kEpRow + app.titleScroll);
            if (idx >= first && idx <= last) {
                if (!app.titleOnButton && idx == app.episodeRef) {  // tapping the selected one opens it
                    const Episode& e = app.episodes[idx];
                    openStreams(app, e.id, episodeLabel(e));
                    return;
                }
                app.episodeRef = idx;
                app.titleOnButton = false;
            }
        }
    }
    syncTitleScreen(app);
}

// ---- playback ----

// ---- YouTube: how far each video was watched ----
// Kept apart from Stremio's Continue watching: a bar on the video's picture in the YouTube tab, and it goes on from
// there when it's played again (Settings > Resume). Shorts, lives and videos under 2 minutes have none.
struct YtSeen {
    double pos = 0, dur = 0;
    long long at = 0;  // when (unix seconds)
};
static const char* kYtSeenFile = APP_DIR "/youtube_positions.json";
static std::map<std::string, YtSeen> s_ytSeen;  // by video id, 300 at most (main thread only)
static void ytSeenLoad() {
    static bool done = false;
    if (done) return;
    done = true;
    Json j;
    if (!Json::parse(storage::readFile(kYtSeenFile), j)) return;
    for (size_t i = 0; i < j.size() && i < 300; ++i)
        if (!j[i]["id"].str().empty())
            s_ytSeen[j[i]["id"].str()] = {j[i]["pos"].num(), j[i]["dur"].num(), (long long)j[i]["at"].num()};
}
static void ytSeenWrite() {
    std::string out = "[";
    for (const auto& kv : s_ytSeen) {
        char t[96];
        snprintf(t, sizeof t, ",\"pos\":%.0f,\"dur\":%.0f,\"at\":%lld}", kv.second.pos, kv.second.dur, kv.second.at);
        out += std::string(out.size() > 1 ? ",\n" : "\n") + "{\"id\":" + Json::quote(kv.first) + t;
    }
    storage::writeFile(kYtSeenFile, out + "\n]\n");
}
static void ytSeenSave(const std::string& id, double pos, double dur, bool closing) {
    static u64 wroteAt = 0;
    ytSeenLoad();
    if (s_ytShorts || dur < 120 || (pos < 15 && !s_ytSeen.count(id))) return;
    s_ytSeen[id] = {pos, dur, storage::now()};
    while (s_ytSeen.size() > 300) {
        auto oldest = s_ytSeen.begin();
        for (auto it = s_ytSeen.begin(); it != s_ytSeen.end(); ++it)
            if (it->second.at < oldest->second.at) oldest = it;
        s_ytSeen.erase(oldest);
    }
    // (every 10 s while playing: on the card once a minute, and when it closes)
    if (osGetTime() - wroteAt < 60000 && !closing) return;
    wroteAt = osGetTime();
    ytSeenWrite();
}
static float ytSeenPart(const std::string& id) {  // 0 = not watched .. 1 = to the end
    ytSeenLoad();
    auto it = s_ytSeen.find(id);
    if (it == s_ytSeen.end() || it->second.dur <= 0) return 0;
    return (float)std::min(1.0, it->second.pos / it->second.dur);
}
static double ytSeenResume(const std::string& id) {
    ytSeenLoad();
    auto it = s_ytSeen.find(id);
    if (it == s_ytSeen.end() || it->second.pos > it->second.dur - std::max(30.0, it->second.dur * 0.03)) return 0;  // (seen: again)
    return it->second.pos > 15 ? it->second.pos : 0;
}

static void saveProgress(App& app, bool closing = true) {
    if (!s_player.isOpen() || app.current.id == "test") return;
    if (app.current.id.compare(0, 3, "yt:") == 0) {  // the YouTube tab's videos stay off Continue watching
        const double dur = s_player.duration();
        ytSeenSave(app.current.id.substr(3), s_player.ended() && s_player.error().empty() ? dur : s_player.position(), dur, closing);
        return;
    }
    storage::HistoryEntry h;
    h.metaId = app.current.id;
    h.type = app.current.type;
    h.name = app.current.name;
    h.videoId = app.videoId;
    h.label = app.videoLabel;
    bool finished = s_player.ended() && s_player.error().empty();
    h.position = finished ? s_player.duration() : s_player.position();
    h.duration = s_player.duration();
    if (h.position > 5 || finished) storage::saveProgress(h);
}

static bool loadSubtitle(const SubtitleInfo& info, SubtitleTrack& out) {
    http::Response r = http::get(info.url);
    return r.ok && out.parse(r.body);
}

// ---- a series' own languages ----
// The sound or subtitles picked by hand while an episode plays: the series' next episodes start with the same (an anime
// in Japanese with subtitles, everything else as in Settings). Not a setting: Settings' languages stay as they are.
struct SeriesChoice {
    std::string id, audio, sub;  // sub: its language, also while off (Y brings that one back)
    int subs = 0;                // 0 as in Settings, 1 on, 2 off
};
static const char* kSeriesChoices = APP_DIR "/series_languages.json";
static std::vector<SeriesChoice> s_choices;  // the last picked first
static void loadSeriesChoices() {
    static bool done = false;
    if (done) return;
    done = true;
    Json j;
    if (!Json::parse(storage::readFile(kSeriesChoices), j)) return;
    for (size_t i = 0; i < j.size() && i < 100; ++i)
        s_choices.push_back({j[i]["id"].str(), j[i]["audio"].str(), j[i]["sub"].str(), (int)j[i]["subs"].num()});
}
static bool hasSeriesChoice(const App& app) {
    return isSeries(app.current.type) && app.current.type != "channel" && !app.current.id.empty() && app.current.id != "test" &&
           app.current.id.compare(0, 3, "yt") != 0;
}
static SeriesChoice seriesChoice(const App& app) {
    loadSeriesChoices();
    if (hasSeriesChoice(app))
        for (const SeriesChoice& c : s_choices)
            if (c.id == app.current.id) return c;
    return SeriesChoice();
}
static void setSeriesChoice(const App& app, const std::function<void(SeriesChoice&)>& change) {
    if (!hasSeriesChoice(app)) return;
    SeriesChoice c = seriesChoice(app);
    c.id = app.current.id;
    change(c);
    s_choices.erase(std::remove_if(s_choices.begin(), s_choices.end(), [&](const SeriesChoice& o) { return o.id == c.id; }),
                    s_choices.end());
    s_choices.insert(s_choices.begin(), c);
    if (s_choices.size() > 100) s_choices.resize(100);
    std::string out = "[";
    for (const SeriesChoice& o : s_choices)
        out += std::string(out.size() > 1 ? ",\n" : "\n") + "{\"id\":" + Json::quote(o.id) + ",\"audio\":" + Json::quote(o.audio) +
               ",\"sub\":" + Json::quote(o.sub) + ",\"subs\":" + std::to_string(o.subs) + "}";
    storage::writeFile(kSeriesChoices, out + "\n]\n");
}

static void selectSubtitle(App& app, int index) {
    app.embeddedSub = -1;
    if (index < 0 || index >= (int)app.subs.size()) {
        app.subIndex = -1;
        app.subTrack = SubtitleTrack();
        showToast(app, "Subtitles off");
        return;
    }
    struct R { SubtitleTrack track; bool ok = false; };
    R* r = new R();
    SubtitleInfo info = app.subs[index];
    showToast(app, "Loading subtitles (" + info.lang + ")...");
    bool started = runBackground("Loading subtitles",
        [r, info] { r->ok = loadSubtitle(info, r->track); },
        [r, &app, index, info](bool canceled) {
            if (!canceled && app.view == View::Playing && app.embeddedSub < 0) {
                if (r->ok) {
                    app.subIndex = index;
                    app.subTrack = std::move(r->track);
                    showToast(app, "Subtitles: " + info.lang + " (" + std::to_string(index + 1) + "/" + std::to_string(app.subs.size()) + ")");
                } else {
                    app.subIndex = index;
                    app.subTrack = SubtitleTrack();
                    showToast(app, "Couldn't load subtitles (" + info.lang + ")");
                }
            }
            delete r;
        });
    if (!started) {
        delete r;
        showToast(app, "Still loading subtitles...");
    }
}

// A line of text written by a job thread and read by the screen.
struct SharedText {
    LightLock lock;
    std::string text;
    SharedText() { LightLock_Init(&lock); }
    void set(const std::string& t) {
        LightLock_Lock(&lock);
        text = t;
        LightLock_Unlock(&lock);
    }
    std::string get() {
        LightLock_Lock(&lock);
        std::string t = text;
        LightLock_Unlock(&lock);
        return t;
    }
};

// Job thread: has the PC helper get the source ready (torrent download,
// probing), then plays its converted stream from `start` with the audio track
// in `audioLang` (if the source has one).
static bool openViaHelper(const std::string& src, double start, bool hw, const std::string& audioLang, std::string& id,
                          double& duration, std::vector<pchelper::AudioTrack>& audio, int& audioIndex,
                          std::string& err, SharedText& detail) {
    audioIndex = -1;
    if (src.compare(0, 11, "s3dshelper:") == 0) id = src.substr(11);  // (the party host's video on this helper)
    else if (!pchelper::prepare(src, id, err)) return false;
    u64 began = osGetTime();
    for (;;) {
        if (s_player.cancelRequested()) { err = "canceled"; return false; }
        pchelper::Status st;
        if (!pchelper::status(id, st, err)) return false;
        detail.set(st.text);
        if (st.state == "ready") {
            duration = st.duration;
            // vertical: the helper says its shape; an older one doesn't, then a Short at least counts as vertical
            s_helperVertical = st.width > 0 && st.height > 0 ? st.height > st.width : (s_playingYoutube && s_ytShorts);
            s_player.setPictureHint(st.pic2d, st.pic3d);
            audio = st.audio;
            if (!audioLang.empty())
                for (size_t i = 0; i < audio.size(); ++i)
                    if (audio[i].lang == audioLang) {
                        audioIndex = (int)i;
                        break;
                    }
            break;
        }
        if (st.state == "error") {
            err = "PC helper: " + st.error;
            return false;
        }
        if (osGetTime() - began > 6 * 60 * 1000) {
            err = "the PC helper took too long to get the video ready";
            return false;
        }
        for (int i = 0; i < 10 && !s_player.cancelRequested(); ++i) svcSleepThread(100000000LL);
    }
    if (!pchelper::formatOverridden()) shareSet(id, pchelper::formatQuery(use3d()));  // (a party host: guests join now)
    detail.set("Receiving the converted video...");
    if (s_want3d && !use3d()) applog::log("helper: a vertical video, in 2D (Settings: vertical videos in 3D is off)");
    s_player.setPreferredAudioIndex(audioIndex);  // (a shared stream carries every track: this one plays)
    return s_player.openLive(pchelper::streamUrl(id, start, audioIndex, use3d()), start, duration, hw, err);
}

// Progress line while playing: torrent on the 3DS, or what the PC helper reports.
static std::string netLine() {
    if (!s_player.isLive()) return s_player.netStatus();
    std::string t = pchelper::activeText();
    return t.empty() ? "Converted by " + pchelper::name() : t;
}

// The addons' subtitles for the video now playing, in the background; the preferred language is switched on
// when it arrives (unless one inside the file already is).
static void fetchPlaybackSubtitles(App& app, AddonsPtr addons, const std::string& type,
                                   const std::string& videoId, const std::string& lang) {
    struct R {
        std::vector<SubtitleInfo> subs;
        SubtitleTrack track;
        int subIndex = -1;
    };
    R* r = new R();
    bool want = !lang.empty() && app.embeddedSub < 0;
    std::string playing = app.playUrl;
    // YouTube: its own subtitles (the uploader's, then auto-generated), from the answer the video was played from
    std::string ytId;
    if (youtube::isSource(playing)) ytId = playing.substr(3, playing.rfind(':') - 3);
    else if (playing.compare(0, 5, "ytdl:") == 0) ytId = playing.substr(5, playing.find('@') == std::string::npos ? std::string::npos : playing.find('@') - 5);
    if (!startJob(s_subJob, "Subtitles",
            [r, addons, type, videoId, lang, want, ytId] {
                if (!ytId.empty()) {
                    std::vector<youtube::Caption> caps;
                    if (youtube::captions(ytId, caps))
                        for (const youtube::Caption& c : caps) {
                            SubtitleInfo si;
                            si.lang = c.lang;
                            si.url = c.url;
                            si.addonName = "YouTube: " + c.name;
                            r->subs.push_back(si);
                        }
                } else {
                    r->subs = fetchSubtitles(*addons, type, videoId);
                }
                if (want)
                    for (size_t i = 0; i < r->subs.size(); ++i)
                        if (r->subs[i].lang == lang && loadSubtitle(r->subs[i], r->track)) {
                            r->subIndex = (int)i;
                            break;
                        }
            },
            [r, &app, playing](bool canceled) {
                if (!canceled && app.playUrl == playing) {  // still the same video
                    app.subs = std::move(r->subs);
                    if (r->subIndex >= 0 && app.subIndex < 0 && app.embeddedSub < 0) {
                        app.subIndex = r->subIndex;
                        app.subTrack = std::move(r->track);
                    }
                }
                delete r;
            }))
        delete r;
}

// Software decoding for the rest of this video: the hardware decoder turned it down (set at the switch, cleared when
// another video starts).
static bool s_softwareOnly = false;
// Settings are only ever changed by the user. Where one can't apply (an Old 3DS has no hardware decoder, a video
// the hardware decoder turns down), the app falls back for now and the saved setting stays as the user set it.
static bool s_hwPossible = true;  // a New 3DS (main() sets it)
static bool hwDecoding(const App& app) { return app.settings.hardwareDecoding && s_hwPossible; }

// A source whose picture turned out to be in a codec the 3DS can't decode: started again through the PC helper.
static Stream s_helperRetry;
static bool s_helperRetryPending = false;
static bool s_restarting = false;  // startPlayback is starting the same video again by itself (another version, the helper)
// The Old 3DS playing YouTube at 360p, and it lags: "240p?" on the bottom screen (see ask240Tick).
static struct {
    bool open = false;
    bool lit = false;       // the bottom screen was off, and is on for this
    int lower = 240;
    std::string url;        // the source it's about
    u64 since = 0;
    u64 quietUntil = 0;     // after No: 30 minutes
    bool declined = false;  // ... and not for this video however long it plays (or is started again by the app)
} s_ask240;
static double s_helperRetryAt = -1;   // where to start it (-1: as usual)
static Stream s_lastStream;           // the source playing now ...
static bool s_lastViaHelper = false;  // ... and whether it goes through the PC helper

// The player's error says the 3DS can't decode this video itself (its codec, or too large for software decoding).
static bool cantDecodeHere(const std::string& err) {
    return err.find("unsupported video codec") != std::string::npos || err.find("too large") != std::string::npos;
}

// The video playing can't be decoded here (its codec, or the hardware decoder turned it down): with the PC helper
// running and the video not already going through it, it starts again through the helper from where it was (for
// this video only; no setting changes). false = no helper: the caller falls back as before.
static bool retryThroughHelper(App& app, double at, const std::string& why) {
    if (s_lastViaHelper || !app.settings.pcHelper || !pchelper::available()) return false;
    if (s_lastStream.url.empty() || youtube::isSource(s_lastStream.url)) return false;
    applog::log("through the helper instead: %s | %s", why.c_str(), s_lastStream.label.c_str());
    s_helperRetry = s_lastStream;
    s_helperRetry.needsHelper = true;
    s_helperRetryAt = at;
    s_helperRetryPending = true;
    app.status = why + ": playing it through " + pchelper::name() + ".";
    return true;
}

static void startPlayback(App& app, const Stream& st) {
    if (!s_restarting) s_ask240.declined = false;  // (a new playback session)
    if (s_bgPlay) bgEnd(app, "");  // (picked while browsing: the one playing on stops, its progress kept)
    if (!s_canceled.empty()) {
        app.status = "Still closing the previous video, try again in a moment.";
        applog::log("still closing: \"%s\" canceled, its thread busy for %u s", s_canceled[0]->label.c_str(),
                    (unsigned)((osGetTime() - s_canceled[0]->started) / 1000));
        return;
    }
    // (stopping goes back to the page it was started from; the next Short starts from the player itself)
    s_playingYoutube = app.view == View::YouTube || (s_shortSwitching && s_playingYoutube);
    double start = 0;
    s_lastStream = st;
    const std::string told = s_ytFellBack;  // (why this one instead: shown once it plays, or not at all)
    s_ytFellBack.clear();
    if (s_partyAwaitHost && st.url.compare(0, 11, "s3dshelper:") != 0) {
        showToast(app, "The host picks the source for everyone on " + pchelper::name() + ": you'll join their stream");
        return;
    }
    if (!s_shareLockInit) LightLock_Init(&s_shareLock), s_shareLockInit = true;
    shareSet("", "");
    if (st.url.compare(0, 11, "s3dshelper:") != 0) pchelper::setFormatOverride("");  // (a party's shared stream only)
    if (s_helperRetryAt >= 0) {  // (started again through the helper: from where it was)
        start = s_helperRetryAt;
        s_helperRetryAt = -1;
    } else if (app.settings.autoResume) {
        start = app.videoId.compare(0, 3, "yt:") == 0 ? ytSeenResume(app.videoId.substr(3)) : storage::resumePosition(app.videoId);
        if (start <= 0 && app.current.resumeVideoId == app.videoId && app.current.resumeSeconds > 15)
            start = app.current.resumeSeconds;
    }
    // Torrents and sources the 3DS can't play go through the PC helper when it's there.
    bool viaHelper = app.settings.pcHelper && pchelper::available() && (st.needsHelper || st.torrent);
    s_lastViaHelper = viaHelper;
    if (st.needsHelper && !viaHelper) {
        app.status = "This source needs the PC helper, which isn't running (or is off in Settings).";
        return;
    }
    struct R {
        bool ok = false;
        std::string err;
        std::vector<SubtitleInfo> subs;
        int subIndex = -1, embeddedSub = -1;
        SubtitleTrack track;
        std::string helperId;
        double duration = 0;
        std::vector<pchelper::AudioTrack> audio;
        int audioIndex = -1;
        std::vector<youtube::AudioTrack> ytAudio;  // a dubbed YouTube video's languages
        int ytAudioCur = -1;
        std::string fellBack;  // a YouTube version that failed and the one playing instead
    };
    R* r = new R();
    auto detail = std::make_shared<SharedText>();
    std::string url = st.url, type = app.current.type, videoId = app.videoId, lang = app.settings.subtitleLang;
    std::string audioLang = app.settings.audioLang;
    {  // (this series' own, picked by hand in an episode)
        const SeriesChoice c = seriesChoice(app);
        if (!c.audio.empty()) audioLang = c.audio;
        if (c.subs) lang = c.subs == 1 ? c.sub : "";
    }
    // YouTube: software decoding (the hardware decoder showed its pictures out of order, a stutter back every few
    // pictures; the versions listed, 480p at most, decode in software)
    // (downloaded YouTube / HLS files too: offline.h)
    s_softwareOnly = youtube::isSource(url) || offline::softwareOnly(url);
    if (!offline::isOffline(url)) s_playingOffline = false;
    bool hw = hwDecoding(app) && !s_softwareOnly;
    auto addons = app.addons.shared();  // (the list may be replaced meanwhile)
    pchelper::setActive("");
    app.helperId.clear();
    s_player.setPreferredAudio(audioLang);
    s_player.setVolume(app.settings.volume);
    // 3D through the PC: a longer head start (the PC converts only ~1.7x as fast as it plays, slower just after a jump)
    // (a Short: a shorter head start, the next one comes quickly)
    s_player.setPreroll(viaHelper && use3d() ? 4.0 : s_ytShorts && s_playingYoutube && !viaHelper ? 1.5 : 2.5);
    s_player.prepareOpen();
    std::string label = viaHelper ? "Starting the video on " + pchelper::name() : st.torrent ? "Starting the torrent" : "Connecting to the video";
    bool started = runJob(label,
        [r, url, start, hw, addons, type, videoId, lang, audioLang, viaHelper, detail] {
            if (viaHelper) {
                r->ok = openViaHelper(url, start, hw, audioLang, r->helperId, r->duration, r->audio, r->audioIndex, r->err, *detail);
            } else if (youtube::isSource(url)) {  // YouTube, straight from YouTube: its links are fetched now (they expire)
                detail->set("Asking YouTube for the video");
                std::string video, audio;
                youtube::setAudioChoice(audioLang);  // a dubbed video: the preferred language's sound, else the original
                // A version that won't open: the next one down (720 -> 480 -> 360 ...), saying so meanwhile.
                const std::string ytId = url.substr(3, url.rfind(':') - 3);
                int height = abs(atoi(url.c_str() + url.rfind(':') + 1));
                std::string src = url;
                for (;;) {
                    r->ok = youtube::resolve(src, video, audio, r->err);
                    const bool noVersion = !r->ok && r->err.compare(0, 14, "YouTube has no") == 0;
                    detail->set("");
                    if (s_player.cancelRequested()) { r->ok = false, r->err = "canceled"; break; }
                    if (r->ok) {
                        r->ytAudio.clear(), r->ytAudioCur = -1;
                        youtube::Video v;
                        if (youtube::fetch(ytId, v))
                            for (size_t i = 0; i < v.audio.size(); ++i) {
                                r->ytAudio.push_back(v.audio[i]);
                                if (v.audio[i].url == audio) r->ytAudioCur = (int)i;
                            }
                        r->ok = s_player.open(video, start, hw, r->err, audio);
                    }
                    if (!r->ok && s_player.cancelRequested()) { r->err = "canceled"; break; }
                    if (r->ok || (!noVersion && (!r->ok && video.empty()))) break;  // (YouTube itself didn't answer)
                    if (r->err == "canceled" || cantDecodeHere(r->err) || r->err.compare(0, 23, "unsupported video codec") == 0) break;
                    const int lower = height > 0 ? ytLowerHeight(height) : 0;
                    if (!lower) break;
                    applog::log("youtube: %dp failed (%s): trying %dp", height, r->err.c_str(), lower);
                    r->fellBack = std::to_string(height) + "p failed: playing " + std::to_string(lower) + "p";
                    detail->set(std::to_string(height) + "p failed: loading " + std::to_string(lower) + "p");
                    height = lower;
                    src = youtube::sourceUrl(ytId, -lower);
                    video.clear(), audio.clear();
                }
            } else {
                // (a downloaded video: its separate sound file, if it has one)
                r->ok = s_player.open(url, start, hw, r->err, offline::isOffline(url) ? offline::audioFor(url) : "",
                                      offline::isOffline(url) && offline::sideBySide(url));
            }
            if (!r->ok) return;
            // Subtitles in the preferred language: a track inside the file first, then the addons'.
            if (!lang.empty()) {
                std::vector<Player::Track> inFile = s_player.subtitleTracks();
                for (size_t i = 0; i < inFile.size(); ++i)
                    if (inFile[i].lang == lang) {
                        r->embeddedSub = (int)i;
                        break;
                    }
            }
            // The addons' subtitles come afterwards (fetchPlaybackSubtitles): the video is already playing, and
            // waiting for them here kept its picture off screen while its sound ran (the start stuttered).
        },
        [r, &app, start, url, addons, type, videoId, lang, st, viaHelper, told](bool canceled) {
            if (canceled) {
                s_player.close();
            } else if (!r->ok && (applog::log("playback failed (%s%s): %s | %s", viaHelper ? "via the helper, " : "",
                                             st.addonName.c_str(), r->err.c_str(), st.label.c_str()),
                                  false)) {
            } else if (!r->ok && viaHelper && st.url.compare(0, 5, "ytdl:") == 0 && st.url.find('@') != std::string::npos &&
                       ytLowerHeight(atoi(st.url.c_str() + st.url.find('@') + 1)) > 0) {
                // A YouTube version the PC couldn't give (log: 1080p and 720p "couldn't read the video file", every
                // try): the next one down, from the same spot; the setting stays.
                const size_t at = st.url.find('@');
                const int h = atoi(st.url.c_str() + at + 1), lower = ytLowerHeight(h);
                Stream next = st;
                next.url = st.url.substr(0, at + 1) + std::to_string(lower);
                applog::log("youtube: %dp failed through the PC: trying %dp", h, lower);
                s_ytFellBack = std::to_string(h) + "p failed: playing " + std::to_string(lower) + "p";
                s_helperRetry = next;
                s_helperRetryAt = start;
                s_helperRetryPending = true;  // (started once this job is over)
                app.status = std::to_string(h) + "p failed: loading " + std::to_string(lower) + "p";
            } else if (!r->ok && !viaHelper && r->err.compare(0, 23, "unsupported video codec") != 0 && cantDecodeHere(r->err)) {
                // too large to decode here (HLS and YouTube decode in software): through the helper if it's there
                s_lastStream = st;
                s_lastViaHelper = false;
                if (!retryThroughHelper(app, start, "This video is too large to decode on the 3DS"))
                    app.status = "Can't play this source: " + r->err + "  (SELECT: the log)";
            } else if (!r->ok && !viaHelper && r->err.compare(0, 23, "unsupported video codec") == 0) {
                // The file's picture is in a codec the 3DS can't decode (AV1, HEVC, VP9: its label didn't say):
                // this video goes through the PC helper, which converts it (no setting changes).
                std::string codec = r->err.size() > 25 ? r->err.substr(25) : std::string("this codec");
                for (char& ch : codec) ch = (char)toupper((unsigned char)ch);
                s_lastStream = st;
                s_lastViaHelper = false;
                if (!retryThroughHelper(app, start, "The video is " + codec + ", which the 3DS can't decode")) {
                    app.status = "The video is " + codec + ", which the 3DS can't decode. It plays with the PC helper running" +
                                 std::string(app.settings.pcHelper ? "." : " (turned off in Settings).");
                }
            } else if (!r->ok) {
                app.status = "Can't play this source: " + r->err + "  (SELECT: the log)";
            } else {
                app.subs = std::move(r->subs);
                app.subIndex = r->subIndex;
                app.embeddedSub = r->embeddedSub;
                app.subTrack = std::move(r->track);
                app.subDelay = 0;
                app.helperId = r->helperId;
                app.helperDuration = r->duration;
                app.helperAudio = std::move(r->audio);
                app.helperAudioIndex = r->audioIndex;
                s_ytAudio = std::move(r->ytAudio);
                s_ytAudioCur = r->ytAudioCur < 0 ? 0 : r->ytAudioCur;
                app.playUrl = url;
                app.optionsOpen = false;
                pchelper::setActive(r->helperId);
                app.view = View::Playing;
                s_checker.setWanted({});  // leave the network to the video
                app.lastSave = osGetTime();
                app.osdUntil = osGetTime() + 3000;
                app.status.clear();
                if (start > 0) showToast(app, "Resuming at " + clockText(start) + " (L+R+Left: from start)");
                if (r->fellBack.empty()) r->fellBack = told;
                if (!r->fellBack.empty()) {  // (a YouTube version that failed: which one plays)
                    showToast(app, r->fellBack);
                    app.toastUntil = osGetTime() + 5000;
                }
                fetchPlaybackSubtitles(app, addons, type, videoId, lang);
            }
            delete r;
        });
    if (!started) {
        delete r;
        return;
    }
    s_job->onCancel = [] { s_player.cancelOpen(); };
    s_job->detail = [detail] {
        std::string t = detail->get();
        return t.empty() ? s_player.netStatus() : t;
    };
}

// ---- trailers behind title pages (YouTube through the PC helper's yt-dlp) ----

static void startTrailer(App& app) {
    app.trailerTried = true;
    if (!app.settings.autoTrailers || app.details.trailer.empty() || s_player.isOpen() || !s_canceled.empty() || s_bgJob || s_job)
        return;
    // Through the PC helper when it's there (it can fill the screen, and make 3D); else straight from YouTube.
    bool viaHelper = app.settings.pcHelper && pchelper::available();
    int maxHeight = applog::oldConsole() ? 240 : ytDirectMax();  // (a preview behind the page: it asks nothing when it lags)
    struct R {
        bool ok = false;
        std::string err, helperId;
        double duration = 0;
        std::vector<pchelper::AudioTrack> audio;
        int audioIndex = -1;
    };
    R* r = new R();
    auto detail = std::make_shared<SharedText>();
    std::string trailers = app.details.trailer, src = "ytdl:" + trailers, id = app.current.id;
    bool hw = hwDecoding(app) && viaHelper;  // straight from YouTube: software (see startPlayback)
    s_player.setVolume(app.trailerMuted ? 0 : app.settings.volume);
    s_player.setPreroll(3.0);  // a trailer starts once it has 3 s in hand (Wi-Fi comes in bursts)
    app.trailerShown = false;
    s_player.prepareOpen();
    app.trailerStarting = true;
    bool started = runBackground("Loading the trailer",
        [r, src, hw, detail, viaHelper, trailers, maxHeight] {
            if (viaHelper) {
                r->ok = openViaHelper(src, 0, hw, "", r->helperId, r->duration, r->audio, r->audioIndex, r->err, *detail);
                return;
            }
            size_t i = 0;  // the next one when one is blocked here
            while (!r->ok && i <= trailers.size() && !s_player.cancelRequested()) {
                size_t e = trailers.find(',', i);
                if (e == std::string::npos) e = trailers.size();
                std::string yt = trailers.substr(i, e - i), video, audio;
                i = e + 1;
                if (yt.empty()) continue;
                r->ok = youtube::resolveBest(yt, maxHeight, video, audio, r->err) && s_player.open(video, 0, hw, r->err, audio);
            }
        },
        [r, &app, id](bool canceled) {
            app.trailerStarting = false;
            if (!canceled && r->ok && app.view == View::Episodes && app.current.id == id) {
                app.trailerOn = true;
                s_player.setVolume(app.trailerMuted ? 0 : app.settings.volume);
            } else {
                if (!r->ok && !canceled) applog::log("trailer: %s", r->err.c_str());
                s_player.close();
            }
            delete r;
        });
    if (!started) {
        app.trailerStarting = false;
        delete r;
    }
}

static void stopTrailer(App& app) {
    if (app.trailerStarting && s_bgJob) {
        s_player.cancelOpen();
        cancelBackground();
    }
    app.trailerStarting = false;
    if (app.trailerOn) {
        s_player.close();
        s_player.setVolume(app.settings.volume);
        app.trailerOn = false;
    }
}

// Opens the video playing again at t: jumping in a PC helper video (the helper restarts the conversion there, with
// app.helperAudioIndex), or after a change that needs a fresh start (hardware decoding). A jump in a PC helper
// stream is a new start from the helper (a job): while it loads, Left/Right, L/R and the timeline go on working;
// they add up to one more jump, made as soon as this one has started.
static double s_seekJobAt = -1;  // the jump loading
static double s_seekAgain = -1;  // pressed meanwhile: where to go next

static void reopenAt(App& app, double t, const std::string& label) {
    saveProgress(app);
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    bool live = !app.helperId.empty();
    std::string url = live ? pchelper::streamUrl(app.helperId, t, app.helperAudioIndex, use3d()) : app.playUrl;
    if (live && !pchelper::formatOverridden()) shareSet(app.helperId, pchelper::formatQuery(use3d()));  // (a party host: its new format)
    if (live) s_player.setPreferredAudioIndex(app.helperAudioIndex);
    double dur = app.helperDuration;
    bool hw = hwDecoding(app) && !s_softwareOnly;
    std::string audio = live ? "" : s_player.audioUrl();
    if (!live) {
        // Keep the audio track playing now.
        std::vector<Player::Track> tracks = s_player.audioTracks();
        int cur = s_player.currentAudio();
        if (cur >= 0 && cur < (int)tracks.size() && !tracks[cur].lang.empty()) s_player.setPreferredAudio(tracks[cur].lang);
    }
    s_player.prepareOpen();
    bool started = runJob(label,
        [r, url, t, dur, hw, live, audio] {
            if (live) {
                r->ok = s_player.openLive(url, t, dur, hw, r->err);
            } else if (youtube::isSource(url)) {  // YouTube: fresh links (they expire)
                std::string video, sound;
                r->ok = youtube::resolve(url, video, sound, r->err) && s_player.open(video, t, hw, r->err, sound);
            } else {
                r->ok = s_player.open(url, t, hw, r->err, audio, offline::isOffline(url) && offline::sideBySide(url));
            }
        },
        [r, &app, t](bool canceled) {
            const double again = s_seekAgain;
            s_seekAgain = s_seekJobAt = -1;
            if (canceled || !r->ok) {
                if (!canceled) applog::log("reopen failed: %s | %s", r->err.c_str(), s_lastStream.label.c_str());
                s_player.close();
                pchelper::setActive("");
                app.view = View::Streams;
                showStreams(app);
                app.status = canceled ? "Stopped." : "Can't continue: " + r->err + "  (SELECT: the log)";
                if (!canceled && cantDecodeHere(r->err))
                    retryThroughHelper(app, t, "The 3DS can't decode this video");
            } else {
                app.osdUntil = osGetTime() + 3000;
                app.lastSave = osGetTime();
                if (again >= 0) s_player.seek(again);  // (a helper stream: the next jump, quiet as this one)
            }
            delete r;
        });
    if (!started) {
        delete r;
        return;
    }
    s_job->onCancel = [] { s_player.cancelOpen(); };
}

// A jump in a helper stream: just the spinner.
static void restartLive(App& app, double t) {
    Job* before = s_job;
    reopenAt(app, t, "Jumping to " + clockText(t));
    if (s_job && s_job != before) {
        s_job->quiet = true;
        s_job->seekJob = true;
        s_seekJobAt = t;
    }
}

static void saveSettingsIfChanged(App& app) {
    if (!app.settingsDirty) return;
    storage::saveSettings(app.settings);
    app.settingsDirty = false;
}

static void optRestartClear();
static void applyRestartOptions(App& app);
static void stopPlayback(App& app, const std::string& msg) {
    bool finished = s_player.ended() && s_player.error().empty();
    saveProgress(app);
    if (s_player.isOpen()) {
        double dur = s_player.duration();
        syncProgress(app, app.current, app.videoId, finished ? dur : s_player.position(), dur);
    }
    s_player.close();
    pchelper::setActive("");
    app.optionsOpen = false;
    optRestartClear();  // (changes waiting for Apply: saved, the next video has them)
    if (finished) partyVideoFinished(app);  // (a watch party's queue: the next one)
    s_chatFull = s_chatBlack = false;
    app.locked = app.seekDrag = false;
    app.picker = 0;
    app.lastSubChoice = -1;
    saveSettingsIfChanged(app);
    if (app.bottomOff) {
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        app.bottomOff = false;
    }
    app.status = msg;
    if (s_playingYoutube && !s_playingOffline) {  // back to the YouTube tab (a Short: the next one)
        ytAfterPlayback(app, finished);
        return;
    }
    if (s_playingOffline) {  // back to the Offline tab
        s_playingOffline = false;
        app.tab = Tab::Offline;
        s_settingsPage = SettingsPage::Offline;
        showSettings(app);
        return;
    }
    // A finished episode: jump to the next one in the list.
    if (finished && isSeries(app.current.type) && !app.episodes.empty()) {
        for (size_t i = 0; i + 1 < app.episodes.size(); ++i)
            if (app.episodes[i].id == app.videoId) {
                if (app.settings.nextEpisode == 0 && nextEpisodeIndex(app) == (int)i + 1 && party::role() != party::Role::Guest &&
                    !partyQueueWaiting()) {  // (Settings > Next episode; a party's guest: the host's next; its queue first)
                    const Episode e = app.episodes[i + 1];
                    app.episodeRef = (int)i + 1;
                    app.titleOnButton = false;
                    app.trailerTried = true;
                    showEpisodes(app);
                    autoPlayVideo(app, e.id, episodeLabel(e), s_lastStream);
                    return;
                }
                app.episodeRef = (int)i + 1;
                app.titleOnButton = false;
                app.status = "Finished. Next: " + episodeLabel(app.episodes[i + 1]);
                showEpisodes(app);
                return;
            }
    }
    showStreams(app);
}

// ---- browsing while it plays ----
static const float kBgBarY = 222;  // the bottom screen's "now playing" bar (tap: back to it; its right end: hide/show)
static const float kBgEyeW = 64;

static void bgSetShow(App& app, bool show) {
    s_bgShow = show;
    if (!show && !app.settings.bgSound && !s_bgMuted) {
        s_player.setVolume(0);
        s_bgMuted = true;
    } else if (show && s_bgMuted) {
        s_player.setVolume(app.settings.volume);
        s_bgMuted = false;
    }
    showToast(app, show ? "Video shown (hold START: hide it)" : app.settings.bgSound ? "Video hidden, its sound plays on (hold START: show it)"
                                                                                    : "Video hidden and muted (hold START: show it)");
}

// From the player to the app; the video plays on.
static void bgEnter(App& app) {
    if (s_playingYoutube && s_ytShorts) {
        showToast(app, "Shorts can't play on while browsing");
        return;
    }
    if (party::role() == party::Role::Guest && s_partyAwaitHost) return;
    s_np = PlayCtx{app.current, app.episodes, app.streams, app.videoId, app.videoLabel, app.episodeRef, app.watched, app.details};
    s_bgPlay = true;
    s_ctxIn = false;
    s_bgShow = true;
    s_bgMuted = false;
    app.optionsOpen = false;
    app.picker = 0;
    app.seekDrag = false;
    s_chatFull = s_chatBlack = false;
    if (app.bottomOff) {
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        app.bottomOff = false;
    }
    saveSettingsIfChanged(app);
    app.chip = -1;
    app.dropdown.open = false;
    if (s_playingYoutube) {  // (the YouTube tab, where it was started)
        app.view = View::YouTube;
        app.tab = Tab::YouTube;
    } else if (s_playingOffline) {
        app.tab = Tab::Offline;
        s_settingsPage = SettingsPage::Offline;
        showSettings(app);
    } else if (isSeries(app.current.type) && !app.episodes.empty()) {  // its title page, at the episode playing
        for (size_t i = 0; i < app.episodes.size(); ++i)
            if (app.episodes[i].id == app.videoId) app.episodeRef = (int)i;
        app.titleOnButton = false;
        app.trailerTried = true;  // (the player is the video's: no trailer)
        showEpisodes(app);
    } else {
        showHome(app);
    }
    showToast(app, "The video plays on: START back to it, hold START to hide / show it");
}

// Back to the player (what is playing is app's again).
static void bgToPlayer(App& app) {
    if (!s_bgPlay) return;
    if (!s_ctxIn) ctxSwap(app);
    s_ctxIn = false;  // (inside an InPlayCtx: it stays, the scope's end leaves it)
    s_bgPlay = false;
    if (s_bgMuted) s_player.setVolume(app.settings.volume), s_bgMuted = false;
    stopTrailer(app);
    app.dropdown.open = false;
    app.chip = -1;
    app.view = View::Playing;
    app.osdUntil = osGetTime() + 3000;
}

// The video stops; the app stays where it is.
static void bgEnd(App& app, const std::string& msg) {
    if (!s_bgPlay) return;
    {
        InPlayCtx pc(app);
        saveProgress(app);
        if (s_player.isOpen()) {
            const bool finished = s_player.ended() && s_player.error().empty();
            const double dur = s_player.duration();
            syncProgress(app, app.current, app.videoId, finished ? dur : s_player.position(), dur);
        }
    }
    if (s_ctxIn) ctxSwap(app), s_ctxIn = false;  // (called inside an InPlayCtx: the app's own again)
    s_bgPlay = false;
    s_player.close();
    pchelper::setActive("");
    if (s_bgMuted) s_player.setVolume(app.settings.volume), s_bgMuted = false;
    s_playingYoutube = s_playingOffline = false;
    optRestartClear();
    if (!msg.empty()) showToast(app, msg);
}

static bool hasNextEpisode(const App& app);
// Every frame while browsing: its progress saved, its end.
static void bgTick(App& app) {
    if (!s_bgPlay) return;
    if (!s_player.isOpen()) {
        if (s_ctxIn) ctxSwap(app), s_ctxIn = false;
        s_bgPlay = false;
        return;
    }
    InPlayCtx pc(app);
    skipTick(app);  // (its intro skipped by itself, if so set)
    if (s_player.hwRejected() || (s_player.ended() && !s_player.error().empty())) {
        bgToPlayer(app);  // (the player sorts it out: the helper, software decoding, or why it stopped)
        return;
    }
    if (s_player.ended()) {
        if (partyQueueWaiting()) {  // the queue first (as in the player)
            const std::string name = app.current.name;
            bgEnd(app, "Finished: " + name);
            s_queuePlayNext = true;
            return;
        }
        if (!s_playingYoutube && hasNextEpisode(app) && app.settings.nextEpisode == 0) {
            bgToPlayer(app);  // the next episode starts (in the player)
            return;
        }
        if (s_playingYoutube) {  // (its autoplay: the player goes on with the next video)
            bgToPlayer(app);
            return;
        }
        const std::string name = app.current.name;
        bgEnd(app, "Finished: " + name);
        return;
    }
    if (osGetTime() - app.lastSave > 10000) {
        saveProgress(app, false);
        app.lastSave = osGetTime();
    }
}

// START: back to the video; held: hide / show it. The bar at the bottom: the same by touch.
static void bgInput(App& app, u32& down, u32& held, u32& repeat) {
    static u64 at = 0;
    static bool fired = false, eatTouch = false;
    if (!s_bgPlay || kb_active()) {
        at = 0;
        return;
    }
    if (down & KEY_START) at = osGetTime(), fired = false;
    bool back = false;
    if (at && (held & KEY_START) && !fired && osGetTime() - at > 500) {
        fired = true;
        bgSetShow(app, !s_bgShow);
    }
    if (at && !(held & KEY_START)) {
        back = !fired;
        at = 0;
    }
    down &= ~KEY_START, held &= ~KEY_START, repeat &= ~KEY_START;
    if ((down & KEY_TOUCH) && !app.dropdown.open) {
        touchPosition t = {0, 0};
        applog::readTouch(t);
        if (t.py >= kBgBarY) {
            if (t.px >= s_W - kBgEyeW) bgSetShow(app, !s_bgShow);
            else back = true;
            eatTouch = true;
        }
    }
    if (eatTouch) {
        if (held & KEY_TOUCH) down &= ~KEY_TOUCH, held &= ~KEY_TOUCH;
        else eatTouch = false;
    }
    if (back && !s_job) bgToPlayer(app);
}

// The "now playing" bar over the bottom of the app's bottom screen.
static void drawBgBar(App& app) {
    if (!s_bgPlay || !s_bottomDrawn || kb_active()) return;
    sceneBegin(s_bottom, true);
    const float y = kBgBarY, h = s_H - kBgBarY;
    C2D_DrawRectSolid(0, y, 0.9f, s_W, h, fx::alpha(kBlack, 0xE0));
    const double pos = s_player.position(), dur = s_player.duration();
    if (dur > 0) C2D_DrawRectSolid(0, y, 0.91f, (float)(s_W * std::max(0.0, std::min(1.0, pos / dur))), 2, kBar);
    const std::string what = s_np.current.name.empty() ? s_np.videoLabel
                           : s_np.current.name + (s_np.videoLabel.empty() || isSeries(s_np.current.type) == false ? "" : " - " + s_np.videoLabel);
    const std::string t = std::string(s_player.paused() ? "|| " : "> ") + clockText(pos) + "  " + what;
    text(clip(t, (size_t)((s_W - kBgEyeW - 8) / 5.6f)), 4, y + 4, 0.4f, kText);
    fx::roundRect(s_W - kBgEyeW + 2, y + 2, 0.92f, kBgEyeW - 4, h - 4, 4, kSel);
    textCentered(s_bgShow ? "Hide" : "Show", s_W - kBgEyeW / 2, y + 4, 0.4f, kText, 0.93f);
}

// ---- playback options (bottom screen, SELECT) ----

enum Opt { OptAudio, OptSubs, OptSubSize, OptSubBg, OptSubDelay, OptVolume, OptBrightness, OptPicture, OptFlip, OptAmbient, OptInfo, OptHardware, OptRotate, OptTo3d, OptYtHeight, OptApply, OptPartySource, OptPartyHost, OptPartySync, OptEpisodes, OptBrowse, OptQueue };
static bool s_partyHostable = false;  // (for the options: a video that could be watched with a party, none on)
static bool s_partyHostReq = false;   // the options asked to host one with the video playing
static bool s_partySyncNow = false;   // the options asked a guest to get in sync now

static bool isNew3ds() {
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    return n3ds;
}

// Options that need the video started again (resolution, 2D to 3D, hardware decoding) change only what's shown,
// marked; "Apply settings" (the first row while any differ) starts it again once, with all of them. Closing the
// options leaves them waiting (still marked); stopping the video drops the wait (they're saved: the next video has
// them).
struct OptRestart {
    bool open = false;  // the values from when the options were opened are kept below
    int ytHeight = 0;
    bool to3d = false, hw = false;
};
static OptRestart s_optRestart;
static bool s_viaHelperNow = false;
static bool s_ytPlayingNow = false;
static void optRestartClear() { s_optRestart = OptRestart(); }
static bool optPending(const App& app) {
    const OptRestart& w = s_optRestart;
    return w.open && ((app.settings.ytHeight != w.ytHeight && s_ytPlayingNow) || (app.settings.to3d != w.to3d && s_viaHelperNow) ||
                      app.settings.hardwareDecoding != w.hw);
}
// (s_ytPlayingNow: a YouTube video plays, its resolution can change; above)  // the video playing comes through the PC helper (its 2D to 3D can change)
static const App* s_optApp = nullptr;  // (for optionRows: Apply settings shows while changes wait)
static std::vector<Opt> optionRows() {
    std::vector<Opt> rows = {OptAudio, OptSubs, OptSubSize, OptSubBg, OptSubDelay, OptVolume,
                             OptBrightness, OptPicture, OptFlip, OptRotate, OptAmbient, OptInfo};
    if (s_optEpisodes) rows.insert(rows.begin(), OptEpisodes);
    if (s_optBrowse) rows.insert(rows.begin(), OptBrowse);
    if (!s_queue.empty() && !s_partyGuestNow) rows.insert(rows.begin() + (s_optEpisodes ? 1 : 0) + (s_optBrowse ? 1 : 0), OptQueue);
    if (s_viaHelperNow) rows.insert(rows.begin() + 6, OptTo3d);
    if (s_ytPlayingNow) rows.insert(rows.begin() + 2, OptYtHeight);  // (YouTube: its resolution) //
    if (isNew3ds()) rows.push_back(OptHardware);
    if (s_optApp && optPending(*s_optApp)) rows.insert(rows.begin(), OptApply);
    if (s_partyGuestNow && (pchelper::formatOverridden() || s_partyOwnSource)) rows.push_back(OptPartySource);
    if (s_partyGuestNow) rows.insert(rows.begin() + (s_optApp && optPending(*s_optApp) ? 1 : 0), OptPartySync);
    if (s_partyHostable) rows.insert(rows.begin() + (s_optApp && optPending(*s_optApp) ? 1 : 0), OptPartyHost);
    return rows;
}

static std::string channelsText(int ch) {
    switch (ch) {
        case 0: return "";
        case 1: return "mono";
        case 2: return "stereo";
        case 6: return "5.1";
        case 8: return "7.1";
        default: return std::to_string(ch) + " ch";
    }
}

static std::string trackText(const std::string& lang, const std::string& title, const std::string& codec, int channels) {
    std::string out = lang.empty() ? "unknown language" : lang;
    std::string extra = codec;
    std::string ch = channelsText(channels);
    if (!ch.empty()) extra += (extra.empty() ? "" : " ") + ch;
    if (!extra.empty()) out += "  " + extra;
    if (!title.empty()) out += "  " + title;
    return out;
}

// Subtitle choices: 0 = off, then the tracks inside the file, then the addons'.
static int subChoiceCount(const App& app) { return 1 + (int)s_player.subtitleTracks().size() + (int)app.subs.size(); }

// Every language in the subtitle list, also those this video has none in: after the ones there are, each missing
// language; choosing one looks for subtitle addons for this video (its type and id) in that language, listed under
// it to add.
struct BrowseItem {
    std::string name, url, slug;  // url: install link when known (Stremio's lists); slug: stremio-addons.net page
    Json manifest;
};
struct SubFind {
    std::string lang, videoId;  // the language looked for, for this video
    bool busy = false, done = false;
    std::vector<BrowseItem> found;  // (BrowseItem: name, install link or stremio-addons.net page, manifest)
    std::string err;
};
static SubFind s_subFind;
static void subFindStart(App& app, const std::string& lang);
static void subFindInstall(App& app, size_t i);
struct SubRow {
    int kind = 0;   // 0: a subtitle choice (index), 1: a missing language (lang), 2: an addon found (index)
    int index = 0;
    std::string lang;
};
static bool subLangHere(const App& app, const std::string& code, const std::string& name) {
    auto same = [&](const std::string& l) {
        std::string a = l;
        for (char& c : a) c = (char)tolower((unsigned char)c);
        std::string n = name;
        for (char& c : n) c = (char)tolower((unsigned char)c);
        return a == code || (a.size() >= 2 && code.compare(0, 2, a.substr(0, 2)) == 0 && a.size() == 2) ||
               (!n.empty() && a.find(n.substr(0, n.find(' '))) != std::string::npos);
    };
    for (const Player::Track& t : s_player.subtitleTracks())
        if (same(t.lang)) return true;
    for (const SubtitleInfo& s : app.subs)
        if (same(s.lang)) return true;
    return false;
}
static std::vector<SubRow> subRows(const App& app) {
    std::vector<SubRow> rows;
    const int n = subChoiceCount(app);
    for (int i = 0; i < n; ++i) rows.push_back({0, i, ""});
    if (s_playingYoutube || youtube::isSource(app.playUrl)) return rows;  // (YouTube: its own captions only)
    for (int k = 1; k < kSubLangCount; ++k) {
        if (subLangHere(app, kSubLangs[k], kSubLangNames[k])) continue;
        rows.push_back({1, k, kSubLangs[k]});
        if (s_subFind.lang == kSubLangs[k] && s_subFind.videoId == app.videoId)
            for (size_t i = 0; i < s_subFind.found.size() && i < 8; ++i) rows.push_back({2, (int)i, kSubLangs[k]});
    }
    return rows;
}
static std::string subRowText(const App& app, const SubRow& r);
static int subRowsCurrent(const App& app);

static int currentSubChoice(const App& app) {
    if (app.embeddedSub >= 0) return 1 + app.embeddedSub;
    if (app.subIndex >= 0) return 1 + (int)s_player.subtitleTracks().size() + app.subIndex;
    return 0;
}

static std::string subChoiceText(const App& app, int choice) {
    std::vector<Player::Track> inFile = s_player.subtitleTracks();
    if (choice <= 0) return "Off";
    if (choice <= (int)inFile.size()) {
        const Player::Track& t = inFile[choice - 1];
        return (t.lang.empty() ? "unknown" : t.lang) + " (in the file" + (t.title.empty() ? "" : ", " + t.title) + ")";
    }
    int i = choice - 1 - (int)inFile.size();
    if (i < (int)app.subs.size() && app.subs[i].addonName.compare(0, 9, "YouTube: ") == 0)
        return app.subs[i].addonName.substr(9) + " (YouTube)";
    if (i < (int)app.subs.size())
        return app.subs[i].lang + " (addon " + std::to_string(i + 1) + "/" + std::to_string(app.subs.size()) + ")";
    return "Off";
}

static std::string subChoiceLang(const App& app, int choice) {
    const std::vector<Player::Track> inFile = s_player.subtitleTracks();
    if (choice >= 1 && choice <= (int)inFile.size()) return inFile[choice - 1].lang;
    const int i = choice - 1 - (int)inFile.size();
    return choice >= 1 && i < (int)app.subs.size() ? app.subs[i].lang : "";
}
static int subChoiceIn(const App& app, const std::string& lang) {  // the first in that language, 0 = none
    for (int c = 1, n = subChoiceCount(app); !lang.empty() && c < n; ++c)
        if (subChoiceLang(app, c) == lang) return c;
    return 0;
}

static void setSubChoice(App& app, int choice) {
    int inFile = (int)s_player.subtitleTracks().size();
    {
        const std::string lang = subChoiceLang(app, choice), was = subChoiceLang(app, currentSubChoice(app));
        if (choice <= 0 || !lang.empty())
            setSeriesChoice(app, [&](SeriesChoice& c) {
                c.subs = choice <= 0 ? 2 : 1;
                if (!lang.empty()) c.sub = lang;
                else if (!was.empty()) c.sub = was;
            });
    }
    if (choice >= 1 && choice <= inFile) {
        app.embeddedSub = choice - 1;
        app.subIndex = -1;
        app.subTrack = SubtitleTrack();
        showToast(app, "Subtitles: " + subChoiceText(app, choice));
    } else if (choice > inFile) {
        selectSubtitle(app, choice - 1 - inFile);  // clears embeddedSub
    } else {
        selectSubtitle(app, -1);
    }
}

static bool ytAudioChoices(const App& app) { return !s_player.isLive() && youtube::isSource(app.playUrl) && s_ytAudio.size() > 1; }

static std::string audioText(App& app) {
    if (ytAudioChoices(app))
        return s_ytAudio[s_ytAudioCur].name + " (" + std::to_string(s_ytAudioCur + 1) + "/" + std::to_string(s_ytAudio.size()) + ")";
    if (s_player.isLive()) {
        if (app.helperAudio.empty()) return "the source's default";
        int i = app.helperAudioIndex < 0 ? 0 : app.helperAudioIndex;
        if (i >= (int)app.helperAudio.size()) i = 0;
        const pchelper::AudioTrack& t = app.helperAudio[i];
        return trackText(t.lang, t.title, t.codec, t.channels) + " (" + std::to_string(i + 1) + "/" +
               std::to_string(app.helperAudio.size()) + ")";
    }
    std::vector<Player::Track> tracks = s_player.audioTracks();
    int cur = s_player.currentAudio();
    if (tracks.empty() || cur < 0 || cur >= (int)tracks.size()) return tracks.empty() ? "none" : "off";
    const Player::Track& t = tracks[cur];
    return trackText(t.lang, t.title, t.codec, t.channels) + " (" + std::to_string(cur + 1) + "/" + std::to_string(tracks.size()) + ")";
}

static std::string optionText(App& app, Opt o) {
    char buf[64];
    switch (o) {
        case OptAudio: return "Audio: " + audioText(app);
        case OptSubs: return "Subtitles: " + subChoiceText(app, currentSubChoice(app));
        case OptSubSize: return std::string("Subtitle size: ") + kSubSizeNames[app.settings.subSize];
        case OptSubDelay:
            snprintf(buf, sizeof buf, "Subtitle delay: %+.2f s", app.subDelay);
            return buf;
        case OptVolume: return "Volume: " + std::to_string((int)lround(s_player.volume() * 100)) + "%";
        case OptSubBg: return std::string("Subtitle background: ") + (app.settings.subBackground ? "On" : "Off");
        case OptBrightness: return "Brightness: " + brightnessText(app.settings.brightness);
        case OptAmbient: return std::string("Ambient light: ") + kAmbientNames[app.settings.ambient];
        case OptPicture: return std::string("Picture: ") + kPictureNames[app.settings.pictureMode];
        case OptFlip: return std::string("Flip: ") + kFlipNames[app.settings.flip];
        case OptRotate: return std::string("Turn: ") + kRotateNames[app.settings.rotate];
        case OptInfo: return std::string("Info on the video: ") + (app.settings.showInfo ? "On" : "Off (full screen)");
        case OptHardware:
            return std::string("Hardware decoding: ") + (app.settings.hardwareDecoding ? "On" : "Off") +
                   (s_optRestart.open && app.settings.hardwareDecoding != s_optRestart.hw ? "  (not applied yet)" : "");
        case OptTo3d:
            return std::string("2D to 3D: ") + (app.settings.to3d ? "On" : "Off") +
                   (s_optRestart.open && app.settings.to3d != s_optRestart.to3d ? "  (not applied yet)" : "");
        case OptApply: return "> Apply settings (restarts the video here)";
        case OptPartySource: return pchelper::formatOverridden() ? "> Party: pick my own source" : "> Party: join the host's stream";
        case OptPartyHost: return "> Host a watch party with this video";
        case OptPartySync: return "> Party: sync now";
        case OptEpisodes: return "Episodes: " + app.videoLabel;
        case OptQueue: return "Queue (" + std::to_string(s_queue.size()) + "): " + (s_queue.empty() ? std::string() : s_queue.front().name);
        case OptBrowse: return "> Browse the app (the video plays on)";
        case OptYtHeight:
            return "Resolution: " + ytHeightText(app) +
                   (s_optRestart.open && app.settings.ytHeight != s_optRestart.ytHeight ? "  (not applied yet)" : "");
    }
    return "";
}

static const char* optionHelp(Opt o) {
    switch (o) {
        case OptAudio: return "[A] pick a language track.\nPC helper videos restart the conversion at the current spot.";
        case OptSubs: return "[A] pick a track (in the file first, then your addons').\n[Y] turns subtitles on/off while playing.";
        case OptSubBg: return "Dark box behind subtitles. Off: outlined text straight on the video.";
        case OptBrightness: return "Left: darker (Extra dim 5 is the darkest), right: brighter. For the whole app.";
        case OptAmbient: return "Black bars glow with the picture's edge colours, like TV ambient lights. Left/right: strength.";
        case OptSubSize: return "Text size of subtitles.";
        case OptSubDelay: return "Move subtitles later (+) or earlier (-) if they don't match the speech.";
        case OptVolume: return "Up to 400%. Above 100% amplifies quiet videos (may distort). Up/Down while playing.";
        case OptPicture: return "Fit shows everything; Fill fills the screen and cuts edges; Stretch distorts.";
        case OptFlip: return "If the picture shows upside down or mirrored.";
        case OptRotate: return "Turns the picture, for holding the console sideways.";
        case OptInfo: return "Off: no title bar or messages over the video (still shown when paused).";
        case OptHardware: return "New 3DS H.264 decoder (not for YouTube without the PC helper). Turn off if the picture looks wrong.\nThe video starts again here once you close the options.";
        case OptApply: return "Starts the video again here, once, with the changes marked 'not applied yet'.";
        case OptPartySync: return "Gets in step with the host now: plays a little faster (or waits) until it is - no jump.";
        case OptQueue: return "[A] what plays when this video ends: A plays one now, Y takes it out of the queue.";
        case OptEpisodes: return "[A] the series' episodes: A plays one (a source like this one's), L/R the season before / after.\nWhile playing: L+R+Up opens it, L+R+Right the next episode.";
        case OptBrowse: return "Home, the tabs, Settings... while it plays on the top screen.\nSTART: back to it. Hold START: hide / show it (its sound: Settings).";
        case OptPartyHost: return "Others join from their Watch party tab (same Wi-Fi: it's listed; else your code) and watch this with you, from where you are.";
        case OptPartySource: return pchelper::formatOverridden()
                                        ? "You play the host's stream (its 3D and format). Your own source: a stream of your own, from the sources list."
                                        : "Back to the host's stream on the same PC helper (one conversion for everyone).";
        case OptYtHeight: return "YouTube's version: larger is sharper through the PC (it shrinks it to the screen).\nThe video starts again here once you close the options.";
        case OptTo3d: return "The PC turns the video into 3D (raise the 3D slider).\nThe video starts again here once you close the options.";
    }
    return "";
}

// ---- audio / subtitle dropdowns ----

static int audioChoiceCount(App& app) {
    if (ytAudioChoices(app)) return (int)s_ytAudio.size();
    return s_player.isLive() ? (int)app.helperAudio.size() : (int)s_player.audioTracks().size();
}

static int currentAudioChoice(App& app) {
    int n = audioChoiceCount(app);
    int cur = ytAudioChoices(app) ? s_ytAudioCur : s_player.isLive() ? app.helperAudioIndex : s_player.currentAudio();
    return cur < 0 || cur >= n ? 0 : cur;
}

static std::string audioChoiceText(App& app, int i) {
    if (ytAudioChoices(app)) {
        if (i < 0 || i >= (int)s_ytAudio.size()) return "";
        return s_ytAudio[i].name;
    }
    if (s_player.isLive()) {
        if (i < 0 || i >= (int)app.helperAudio.size()) return "";
        const pchelper::AudioTrack& t = app.helperAudio[i];
        return trackText(t.lang, t.title, t.codec, t.channels);
    }
    std::vector<Player::Track> tracks = s_player.audioTracks();
    if (i < 0 || i >= (int)tracks.size()) return "";
    return trackText(tracks[i].lang, tracks[i].title, tracks[i].codec, tracks[i].channels);
}

static void setAudioChoice(App& app, int i) {
    if (i == currentAudioChoice(app)) return;
    if (ytAudioChoices(app)) {  // another language's sound file: the video starts again here with it
        if (i < 0 || i >= (int)s_ytAudio.size()) return;
        s_ytAudioCur = i;
        youtube::setAudioChoice(s_ytAudio[i].id);
        reopenAt(app, s_player.position(), "Switching to " + s_ytAudio[i].name);
        return;
    }
    std::string lang;
    if (s_player.isLive()) {
        if (i >= 0 && i < (int)app.helperAudio.size()) lang = app.helperAudio[i].lang;
    } else {
        const std::vector<Player::Track> tracks = s_player.audioTracks();
        if (i >= 0 && i < (int)tracks.size()) lang = tracks[i].lang;
    }
    if (!lang.empty()) setSeriesChoice(app, [&](SeriesChoice& c) { c.audio = lang; });
    if (s_player.isLive()) {
        app.helperAudioIndex = i;
        reopenAt(app, s_player.position(), "Switching the audio track");
        return;
    }
    s_player.selectAudio(i);
    showToast(app, "Audio: " + audioChoiceText(app, i));
}

static int pickerCount(App& app) {
    return app.picker == 1 ? audioChoiceCount(app) : app.picker == 2 ? (int)subRows(app).size() : app.picker == 3 ? (int)app.episodes.size() : app.picker == 4 ? (int)s_queue.size() : 0;
}
static int currentEpisodeIndex(const App& app) {
    for (size_t i = 0; i < app.episodes.size(); ++i)
        if (app.episodes[i].id == app.videoId) return (int)i;
    return -1;
}

static std::string pickerText(App& app, int i) {
    if (app.picker == 1) return audioChoiceText(app, i);
    if (app.picker == 4) {  // the queue
        if (i < 0 || i >= (int)s_queue.size()) return "";
        const QueueItem& q = s_queue[i];
        return std::to_string(i + 1) + ". " + q.name + (q.label.empty() || q.label == q.name ? "" : " - " + q.label);
    }
    if (app.picker == 3) {  // Episodes: watched ones marked
        if (i < 0 || i >= (int)app.episodes.size()) return "";
        const Episode& e = app.episodes[i];
        auto w = app.watched.find(e.id);
        const bool seen = w != app.watched.end() && w->second.second > 0 && w->second.first > w->second.second - 60;
        return (e.id == app.videoId ? "Playing  " : seen ? "Seen  " : "") + episodeLabel(e);
    }
    std::vector<SubRow> rows = subRows(app);
    return i >= 0 && i < (int)rows.size() ? subRowText(app, rows[i]) : "";
}
static std::string subRowText(const App& app, const SubRow& r) {
    if (r.kind == 0) return subChoiceText(app, r.index);
    if (r.kind == 2) {
        const BrowseItem& b = s_subFind.found[r.index];
        return "      + Add " + b.name;
    }
    const bool mine = s_subFind.lang == r.lang && s_subFind.videoId == app.videoId;
    const std::string name = kSubLangNames[r.index];
    if (mine && s_subFind.busy) return name + "  - looking for addons...";
    if (mine && s_subFind.done && s_subFind.found.empty())
        return name + "  - " + (s_subFind.err.empty() ? std::string("no addon found for it") : "couldn't look: " + s_subFind.err);
    if (mine && s_subFind.done) return name + "  - addons that have it:";
    return name + "  - none here: find addons";
}
static int subRowsCurrent(const App& app) { return currentSubChoice(app); }  // (the choices come first)

static void openPicker(App& app, int which) {
    if (which == 3) {  // the series' episodes
        if (app.episodes.size() <= 1) {
            showToast(app, "No other episodes");
            return;
        }
        app.picker = 3;
        app.pickerCursor = std::max(0, currentEpisodeIndex(app));
        app.pickerTop = std::max(0, app.pickerCursor - 3);
        epListOpen(app);
        return;
    }
    app.picker = which;
    int n = pickerCount(app);
    if (n <= 1) {
        app.picker = 0;
        if (which == 1) showToast(app, n ? "This video has one audio track" : "This video has no audio");
        else showToast(app, "No subtitles found for this video");
        return;
    }
    app.pickerCursor = which == 1 ? currentAudioChoice(app) : subRowsCurrent(app);
    app.pickerTop = std::max(0, app.pickerCursor - 3);
}

static void pickerChoose(App& app) {
    int which = app.picker, i = app.pickerCursor;
    if (which == 3) {  // an episode: plays (a source like this one's); this one: nothing to do
        app.picker = 0;
        if (i == currentEpisodeIndex(app)) return;
        app.optionsOpen = false;
        playEpisodeAt(app, i);
        return;
    }
    if (which == 4) {  // the queue: this one plays now
        app.picker = 0;
        app.optionsOpen = false;
        queuePlayAt(app, (size_t)i);
        return;
    }
    if (which == 2) {
        std::vector<SubRow> rows = subRows(app);
        if (i >= 0 && i < (int)rows.size() && rows[i].kind == 1) {  // a missing language: look for addons (stays open)
            subFindStart(app, rows[i].lang);
            return;
        }
        app.picker = 0;
        if (i >= 0 && i < (int)rows.size() && rows[i].kind == 2) subFindInstall(app, (size_t)rows[i].index);
        else if (i >= 0 && i < (int)rows.size()) setSubChoice(app, rows[i].index);
        return;
    }
    app.picker = 0;
    if (which == 1) setAudioChoice(app, i);
}

static void changeOption(App& app, Opt o, int dir) {
    switch (o) {
        case OptAudio: openPicker(app, 1); return;
        case OptSubs: openPicker(app, 2); return;
        case OptSubSize: app.settings.subSize = (app.settings.subSize + dir + 3) % 3; break;
        case OptSubDelay:
            app.subDelay = std::max(-60.0, std::min(60.0, app.subDelay + dir * 0.25));
            return;
        case OptVolume:
            s_player.setVolume(s_player.volume() + dir * 0.1f);
            app.settings.volume = s_player.volume();
            break;
        case OptPicture: app.settings.pictureMode = (app.settings.pictureMode + dir + 4) % 4; break;
        case OptFlip: app.settings.flip = (app.settings.flip + dir + 4) % 4; break;
        case OptRotate: app.settings.rotate = (app.settings.rotate + dir + 4) % 4; break;
        case OptSubBg: app.settings.subBackground = !app.settings.subBackground; break;
        case OptBrightness: app.settings.brightness = stepBrightness(app.settings.brightness, dir); break;
        case OptAmbient: app.settings.ambient = (app.settings.ambient + dir + 4) % 4; break;
        case OptInfo: app.settings.showInfo = !app.settings.showInfo; break;
        case OptApply:
            if (dir > 0) applyRestartOptions(app);
            return;
        case OptPartySource:
            if (dir > 0) s_partySplitReq = pchelper::formatOverridden() ? 1 : 2;
            return;
        case OptPartyHost:
            if (dir > 0) s_partyHostReq = true;
            return;
        case OptPartySync:
            if (dir > 0) {
                s_partySyncNow = true;
                app.optionsOpen = false;
            }
            return;
        case OptEpisodes: openPicker(app, 3); return;
        case OptQueue: openPicker(app, 4); return;
        case OptBrowse:
            if (dir > 0) bgEnter(app);
            return;
        case OptYtHeight:  // (these three: applied by Apply settings)
            stepYtHeight(app, dir);
            break;
        case OptTo3d:
            app.settings.to3d = !app.settings.to3d;
            if (app.settings.to3d && !pchelper::sbsReady()) pchelper::setup3d();
            break;
        case OptHardware:
            app.settings.hardwareDecoding = !app.settings.hardwareDecoding;
            break;
    }
    if (o == OptYtHeight || o == OptTo3d || o == OptHardware) {  // (the Apply row comes / goes above: stay on this row)
        std::vector<Opt> rows = optionRows();
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i] == o) app.optionsCursor = i;
    }
    app.settingsDirty = true;
}

static const float kOptTop = 24, kOptRow = 15;
// The options list scrolls: the rows that fit above two lines of help, the picked one kept in view. Also scrolled by
// a drag on the touch screen or a stick set to scroll: then it stays where it's put (s_optFree) until the D-pad
// moves the highlight.
static size_t s_optFirst = 0;
static float s_optScrollF = 0;  // the first row shown, as scrolled (rows)
static bool s_optFree = false;
static int optVisible() { return std::max(4, (int)((s_H - kOptTop - 30) / kOptRow)); }
static void optScroll(size_t cursor, size_t n) {
    const size_t vis = (size_t)optVisible();
    const float hi = n > vis ? (float)(n - vis) : 0;
    if (s_optFree) {
        s_optScrollF = std::max(0.0f, std::min(hi, s_optScrollF));
        s_optFirst = (size_t)lroundf(s_optScrollF);
        return;
    }
    if (cursor < s_optFirst) s_optFirst = cursor;
    if (cursor >= s_optFirst + vis) s_optFirst = cursor + 1 - vis;
    s_optFirst = n > vis ? std::min(s_optFirst, n - vis) : 0;
    s_optScrollF = (float)s_optFirst;
}
static const float kPickRow = 18;
#define kPickX (portrait() ? 6.0f : 20.0f)
#define kPickW (portrait() ? 228.0f : 280.0f)
static const int kPickRows = 9;

static int optionIndex(Opt o) {
    std::vector<Opt> rows = optionRows();
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i] == o) return (int)i;
    return 0;
}

// Where the open dropdown sits: under its row, moved up if it would run off the screen.
static void pickerGeom(App& app, float& top, int& visible) {
    int n = pickerCount(app);
    visible = std::min(n, kPickRows);
    float h = visible * kPickRow + 8;
    float rowY = kOptTop + ((float)optionIndex(app.picker == 1 ? OptAudio : app.picker == 3 ? OptEpisodes : app.picker == 4 ? OptQueue : OptSubs) - (float)s_optFirst) * kOptRow + kOptRow;
    top = std::max(22.0f, std::min(rowY, s_H - 4 - h));
    if (app.pickerCursor < app.pickerTop) app.pickerTop = app.pickerCursor;
    if (app.pickerCursor >= app.pickerTop + visible) app.pickerTop = app.pickerCursor - visible + 1;
    app.pickerTop = std::max(0, std::min(app.pickerTop, n - visible));
}

static void drawPicker(App& app) {
    int n = pickerCount(app);
    if (n <= 0) return;
    float top;
    int visible;
    pickerGeom(app, top, visible);
    float h = visible * kPickRow + 8;
    C2D_DrawRectSolid(0, 0, 0.76f, s_W, s_H, fx::alpha(kBlack, 0x70));
    fx::glow(kPickX, top, 0.77f, kPickW, h, 8, kGlow, 0.5f);
    fx::roundRect(kPickX - 1, top - 1, 0.78f, kPickW + 2, h + 2, 9, kBar);
    fx::roundRect(kPickX, top, 0.79f, kPickW, h, 8, kBg);
    int cur = app.picker == 1 ? currentAudioChoice(app) : app.picker == 3 ? currentEpisodeIndex(app) : app.picker == 4 ? -1 : currentSubChoice(app);
    for (int k = 0; k < visible; ++k) {
        int i = app.pickerTop + k;
        float y = top + 4 + k * kPickRow;
        if (i == app.pickerCursor) fx::roundRect(kPickX + 4, y, 0.8f, kPickW - 8, kPickRow - 1, 5, kSel);
        if (i == cur) fx::roundRect(kPickX + 9, y + kPickRow / 2 - 3, 0.82f, 5, 5, 2.5f, kGood);
        textZ(clip(pickerText(app, i), portrait() ? 34 : 44), kPickX + 20, y + 2, 0.45f, i == cur ? kText : kDim, 0.84f);
    }
    if (app.pickerTop > 0) textCentered("^", kPickX + kPickW - 12, top + 1, 0.4f, kDim, 0.84f);
    if (app.pickerTop + visible < n) textCentered("v", kPickX + kPickW - 12, top + h - 13, 0.4f, kDim, 0.84f);
}

// The player's Episodes: a page of its own over the whole bottom screen. A drag scrolls; a tap picks a row, a tap on
// the picked row plays it (as the sources list); a stick set to scroll (Settings > Navigation) scrolls it; the D-pad
// moves the highlight.
static const float kEpListTop = 24, kEpListRow = 44, kEpListFoot = 18;
static float s_epScroll = 0, s_epShown = 0;  // the first row shown (rows; fractional), as eased on screen
static bool s_epFree = false;                // scrolled by a stick / drag: stays put until the D-pad moves the highlight
static bool s_epListDrag = false;
static float epListArea() { return s_H - kEpListTop - kEpListFoot; }
static void epListOpen(App& app) {
    s_epFree = s_epListDrag = false;
    s_epScroll = s_epShown = (float)std::max(0, app.pickerCursor - 1);
}
static void epListClamp(App& app) {
    const float rows = epListArea() / kEpListRow;
    if (!s_epFree) {  // the highlight in view
        const float c = (float)app.pickerCursor;
        if (c < s_epScroll) s_epScroll = c;
        if (c + 1 > s_epScroll + rows) s_epScroll = c + 1 - rows;
    }
    const float hi = std::max(0.0f, (float)app.episodes.size() - rows);
    s_epScroll = std::max(0.0f, std::min(hi, s_epScroll));
}
static void drawEpisodeList(App& app) {
    const int n = (int)app.episodes.size();
    epListClamp(app);
    s_epShown = s_epListDrag ? s_epScroll : fx::ease(s_epShown, s_epScroll, 0.35f);
    const float area = epListArea();
    const int first = std::max(0, (int)floorf(s_epShown));
    const int last = std::min(n - 1, (int)ceilf(s_epShown + area / kEpListRow));
    std::vector<std::string> want;  // the thumbnails in view, and a row either side
    for (int i = std::max(0, first - 1); i <= std::min(n - 1, last + 1); ++i)
        if (!app.episodes[i].thumbnail.empty()) want.push_back(app.episodes[i].thumbnail);
    s_posters.want(want);
    const int cur = currentEpisodeIndex(app);
    const size_t chars = (size_t)((s_W - 92) / 6.2f);
    for (int i = first; i <= last; ++i) {
        const float y = kEpListTop + (i - s_epShown) * kEpListRow;
        const Episode& e = app.episodes[i];
        const bool sel = i == app.pickerCursor;
        if (sel) fx::roundRect(4, y + 1, 0.3f, s_W - 8, kEpListRow - 3, 8, kSel);
        posterTile(e.thumbnail, "", 8, y + 4, 64, 36, true, sel ? kSel : kBg);
        const std::string name = (e.episode > 0 ? std::to_string(e.episode) + ". " : "") + (e.title.empty() ? episodeLabel(e) : e.title);
        text(clip(name, chars), 80, y + 4, 0.44f, sel || i == cur ? kText : kDim);
        auto w = app.watched.find(e.id);
        const bool done = w != app.watched.end() && w->second.second > 0 && w->second.first > w->second.second - 60;
        std::string sub = "S" + std::to_string(e.season) + " E" + std::to_string(e.episode);
        if (i == cur) {
            text(sub + "  -  Playing", 80, y + 22, 0.38f, kGood);
        } else if (w != app.watched.end() && !done && w->second.first > 15 && w->second.second > 0) {
            const float f = (float)std::min(1.0, w->second.first / w->second.second), bw = portrait() ? 60 : 100;
            text(sub, 80, y + 22, 0.38f, kDim);
            fx::roundRect(130, y + 27, 0.42f, bw, 4, 2, kShade);
            fx::roundRect(130, y + 27, 0.43f, std::max(4.0f, bw * f), 4, 2, kBar);
            text(clockText(w->second.first), 136 + bw, y + 22, 0.38f, kDim);
        } else {
            text(sub + (done ? "  -  Watched" : e.released.empty() ? "" : "  -  " + e.released), 80, y + 22, 0.38f, done ? kGood : kDim);
        }
    }
    // header and footer over the rows scrolled under them
    C2D_DrawRectSolid(0, 0, 0.6f, s_W, kEpListTop - 2, kBar);
    const int hs = app.pickerCursor >= 0 && app.pickerCursor < n ? app.episodes[app.pickerCursor].season : 0;
    textZ(clip(seasonHeading(app, hs), (size_t)((s_W - 80) / 6.4f)), 6, 4, 0.48f, kText, 0.62f);
    hintRight("[B] close", s_W - 6, 5, 0.4f, kText, 0.62f);
    C2D_DrawRectSolid(0, s_H - kEpListFoot, 0.6f, s_W, kEpListFoot, kBg);
    hintFit(party::role() == party::Role::Guest ? "[A] play  [L]/[R] season" : "[A] play  [Y] add to queue  [L]/[R] season", 6,
            s_H - kEpListFoot + 2, 0.38f, kDim, 0.62f);
    const float rows = area / kEpListRow;
    if (n > rows) {  // a scroll bar
        const float barH = std::max(12.0f, area * rows / n);
        const float barY = kEpListTop + (area - barH) * (s_epShown / std::max(1.0f, n - rows));
        fx::roundRect(s_W - 4, barY, 0.61f, 3, barH, 1.5f, kDim);
    }
}
static void episodeListInput(App& app, u32 down, u32 held, u32 repeat) {
    const int n = (int)app.episodes.size();
    if (n <= 0 || (down & (KEY_B | KEY_SELECT))) {
        app.picker = 0;
        return;
    }
    const int was = app.pickerCursor;
    if (repeat & KEY_DDOWN) app.pickerCursor = (app.pickerCursor + 1) % n;
    if (repeat & KEY_DUP) app.pickerCursor = (app.pickerCursor + n - 1) % n;
    if (repeat & KEY_DRIGHT) app.pickerCursor = std::min(n - 1, app.pickerCursor + 4);
    if (repeat & KEY_DLEFT) app.pickerCursor = std::max(0, app.pickerCursor - 4);
    if ((down & (KEY_L | KEY_R)) && app.pickerCursor < n) {  // L/R: the season before / after (L first to this season's first)
        const std::vector<Episode>& es = app.episodes;
        const int c = app.pickerCursor;
        int i = c;
        if (down & KEY_R) {
            while (i < n && es[i].season == es[c].season) ++i;
            if (i >= n) i = c;
        } else {
            while (i > 0 && es[i - 1].season == es[c].season) --i;
            if (i == c && i > 0) {
                --i;
                while (i > 0 && es[i - 1].season == es[c - 1].season) --i;
            }
        }
        app.pickerCursor = i;
        if (!s_epFree) s_epScroll = (float)i;  // (the season's first at the top)
    }
    if (app.pickerCursor != was) s_epFree = false;  // (the list follows the highlight again)
    if ((down & KEY_Y) && party::role() != party::Role::Guest && app.pickerCursor < n) {
        const Episode e = app.episodes[app.pickerCursor];
        queueAdd(app, e.id, episodeLabel(e));
        return;
    }
    if (down & KEY_A) {
        pickerChoose(app);
        return;
    }
    {  // a stick set to scroll: the list moves, faster the further it's pushed
        circlePosition a, b;
        readCircle(a);
        readCstick(b);
        const int sy = abs(b.dy) > abs(a.dy) ? b.dy : a.dy;
        if (abs(sy) > 24) {
            const float v = (sy - (sy > 0 ? 24 : -24)) / 132.0f;
            s_epScroll -= v * fabsf(v) * 0.35f;
            s_epFree = true;
        }
    }
    // touch: a drag scrolls (with a fling); a tap picks a row, a tap on the picked row plays it
    static bool on = false, moved = false;
    static float ty = 0, startScroll = 0, lastY = 0, vel = 0;
    if (down & KEY_TOUCH) {
        touchPosition t;
        applog::readTouch(t);
        on = true, moved = false, ty = lastY = t.py, startScroll = s_epScroll, vel = 0;
    } else if (on && (held & KEY_TOUCH)) {
        touchPosition t;
        applog::readTouch(t);
        if (fabsf(t.py - ty) > 6) moved = true;
        if (moved) {
            s_epScroll = startScroll - (t.py - ty) / kEpListRow;
            s_epFree = s_epListDrag = true;
            vel = (lastY - t.py) / kEpListRow;
        }
        lastY = t.py;
    } else if (on) {  // let go
        on = false;
        s_epListDrag = false;
        if (moved) {
            s_epScroll += vel * 6;  // (a fling carries on a little)
        } else if (ty >= kEpListTop && ty < s_H - kEpListFoot) {
            const int row = (int)floorf(s_epShown + (ty - kEpListTop) / kEpListRow);
            if (row >= 0 && row < n) {
                if (row == app.pickerCursor) {
                    pickerChoose(app);
                    return;
                }
                app.pickerCursor = row;
            }
        }
    }
}

static void drawOptions(App& app) {
    if (app.picker == 3) {  // Episodes: the whole bottom screen
        drawEpisodeList(app);
        return;
    }
    C2D_DrawRectSolid(0, 0, 0.4f, s_W, 20, kBar);
    text("Playback options", 6, 3, 0.5f, kText);
    hintRight("[B] close", s_W - 6, 4, 0.4f, kText);
    std::vector<Opt> rows = optionRows();
    if (app.optionsCursor >= rows.size()) app.optionsCursor = 0;
    optScroll(app.optionsCursor, rows.size());
    const size_t vis = (size_t)optVisible();
    for (size_t i = s_optFirst; i < rows.size() && i < s_optFirst + vis; ++i) {
        float y = kOptTop + (i - s_optFirst) * kOptRow;
        if (i == app.optionsCursor) fx::roundRect(3, y - 1, 0.4f, s_W - 6, kOptRow - 1, 4, kSel);
        bool drop = rows[i] == OptAudio || rows[i] == OptSubs || rows[i] == OptEpisodes || rows[i] == OptQueue;
        const size_t chars = (size_t)((s_W - 12) / 5.7f);
        text(clip(optionText(app, rows[i]), drop ? chars - 6 : chars), 8, y, 0.42f, kText);
        if (drop) text("v", s_W - 16, y, 0.42f, kDim);
    }
    if (rows.size() > vis) {  // a scroll bar
        const float trackH = vis * kOptRow, barH = std::max(10.0f, trackH * vis / rows.size());
        const float barY = kOptTop + (trackH - barH) * s_optFirst / (rows.size() - vis);
        fx::roundRect(s_W - 4, barY, 0.45f, 3, barH, 1.5f, kDim);
    }
    float y = kOptTop + std::min(rows.size(), vis) * kOptRow + 3;
    std::string help = optionHelp(rows[app.optionsCursor]);
    if (help.find('[') != std::string::npos) hint(help, 6, y, 0.38f, kDim);
    else text(help, 6, y, 0.38f, kDim, s_W - 12);
    if (app.picker) drawPicker(app);
}

// TV-style ambient light: the black bars beside the picture glow with the colours at its edges,
// brightest next to the picture, fading out towards the screen's border.
static void drawAmbient(App& app) {
    const int n = 8;
    static u32 cur[4][n], want[4][n];
    static bool have[4], wantOk[4];
    // The Old 3DS reads the picture's edges 10 times a second (it read them at every refresh, ~5 % of core 0); the
    // colours glide on in between, as fast as they do at 60 redraws a second.
    static u64 readAt = 0;
    static float easedAt = 0;
    const u64 nowMs = osGetTime();
    const bool read = !applog::oldConsole() || nowMs - readAt >= 100;
    if (read) readAt = nowMs;
    const float glide = 1 - powf(0.85f, std::max(0.0f, std::min(0.25f, fx::now() - easedAt)) * 60);
    easedAt = fx::now();
    float px, py, pw, ph;
    s_player.pictureRect(px, py, pw, ph);
    if (pw <= 0 || ph <= 0) return;
    bool fh = app.settings.flip == (int)PictureFlip::Horizontal || app.settings.flip == (int)PictureFlip::Both;
    float gaps[4] = {px, s_W - (px + pw), py, s_H - (py + ph)};
    auto col = [](u32 rgb, int a) {
        int r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
        int m = std::max(r, std::max(g, b));
        if (m > 0 && m < 200) {  // lift dark colours a little so the glow shows
            float k = std::min(1.6f, 200.0f / m);
            r = std::min(255, (int)(r * k)), g = std::min(255, (int)(g * k)), b = std::min(255, (int)(b * k));
        }
        return C2D_Color32(r, g, b, a);
    };
    for (int side = 0; side < 4; ++side) {
        if (gaps[side] < 2) {
            have[side] = wantOk[side] = false;
            continue;
        }
        // The picture turned (quarter turns clockwise): which of its edges is beside this side of the screen, and
        // whether its colours run the other way (sides: left, right, top, bottom; colours top to bottom / left to right).
        static const int kTurnedSide[4][4] = {{0, 1, 2, 3}, {3, 2, 0, 1}, {1, 0, 3, 2}, {2, 3, 1, 0}};
        static const bool kTurnedBack[4][4] = {{false, false, false, false}, {false, false, true, true},
                                               {true, true, true, true}, {true, true, false, false}};
        const int rot = app.settings.rotate & 3, u = kTurnedSide[rot][side];
        bool back = kTurnedBack[rot][side];
        int src = fh && u < 2 ? 1 - u : u;
        u32 c[n];
        if (!read && wantOk[side]) {
            for (int i = 0; i < n; ++i) c[i] = want[side][i];
        } else if (!s_player.edgeColors(src, n, c)) {
            // No colours this frame (no new picture yet): the last ones, else nothing. (It used to draw nothing at
            // all then, so the glow beside a tall picture blinked off and on: the Shorts flicker, .)
            if (!have[side]) continue;
            for (int i = 0; i < n; ++i) c[i] = cur[side][i];
        } else {
            if (fh && u >= 2) back = !back;
            if (back) std::reverse(c, c + n);
            for (int i = 0; i < n; ++i) want[side][i] = c[i];
            wantOk[side] = true;
        }
        for (int i = 0; i < n; ++i) {
            if (!have[side]) {
                cur[side][i] = c[i];
                continue;
            }
            u32 o = cur[side][i], t = c[i], m = 0;  // ease each channel towards the new colour
            for (int sh = 0; sh <= 16; sh += 8) {
                int a = (o >> sh) & 255, b = (t >> sh) & 255;
                m |= (u32)(a + (b - a) * glide) << sh;
            }
            cur[side][i] = m;
        }
        have[side] = true;
        const float z = 0.12f;
        bool vert = side < 2;  // a bar left or right: colours change down it
        float len = vert ? ph : pw, start = vert ? py : px;
        float total = vert ? s_H : s_W;
        auto at = [&](int i) { return start + len * (i + 0.5f) / n; };
        for (int i = -1; i < n; ++i) {
            int i0 = std::max(i, 0), i1 = std::min(i + 1, n - 1);
            float a0 = i < 0 ? 0 : at(i), a1 = i + 1 >= n ? total : at(i + 1);
            if (a1 <= a0) continue;
            static const int kEdge[4] = {0, 0x60, 0xA0, 0xD0};  // brightness next to the picture, per strength
            const int ea = kEdge[std::max(0, std::min(3, app.settings.ambient))];
            u32 in0 = col(cur[side][i0], ea), in1 = col(cur[side][i1], ea);
            u32 out0 = col(cur[side][i0], 0x00), out1 = col(cur[side][i1], 0x00);
            switch (side) {
                case 0: C2D_DrawRectangle(0, a0, z, px, a1 - a0, out0, in0, out1, in1); break;
                case 1: C2D_DrawRectangle(px + pw, a0, z, gaps[1], a1 - a0, in0, out0, in1, out1); break;
                case 2: C2D_DrawRectangle(a0, 0, z, a1 - a0, py, out0, out1, in0, in1); break;
                case 3: C2D_DrawRectangle(a0, py + ph, z, a1 - a0, gaps[3], in0, in1, out0, out1); break;
            }
        }
    }
}

static const float kSeekX = 16;
#define kSeekW (portrait() ? 208.0f : 288.0f)

// "Buffering" as shown: the player's own flag is set whenever reading waits on the network even for a moment, and a
// stream that arrives just in time (YouTube) flipped it many times a second: the title bar along the top and the
// spinner flashed on and off over the picture. Shown once it has lasted 0.35 s, and kept 0.5 s after.
static bool shownBuffering() {
    static u64 since = 0, until = 0;
    const u64 now = osGetTime();
    const bool raw = s_player.buffering();
    if (!raw) since = 0;
    else if (!since) since = now;
    if (raw && now - since >= 350) until = now + 500;
    return now < until;
}

static bool partyOn();
static void drawPartyChatFull(App& app);
static void drawPartyChatBlack();
static bool partyLocked(const App& app);
static void drawPartyFloats(const App& app);
static void drawPartyBottom(App& app, float y0);
static bool partyTouch(App& app, float px, float py);

// The PC running low on space: a message when it drops under 3 GB free, again under 1 GB, and every 15 minutes while
// it stays low.
static void diskWarnTick(App& app) {
    static int level = 0;
    static u64 lastAt = 0;
    std::string drive;
    const int mb = app.settings.pcHelper ? pchelper::diskFreeMB(&drive) : -1;
    const int now = mb < 0 ? 0 : mb < 1024 ? 2 : mb < 3072 ? 1 : 0;
    const u64 t = osGetTime();
    if (now > level || (now > 0 && t - lastAt > 15ull * 60 * 1000)) {
        char gb[16];
        snprintf(gb, sizeof gb, "%.1f", mb / 1024.0);
        std::string where = drive.empty() ? "its drive" : drive;
        showToast(app, std::string(now == 2 ? "PC almost out of space: " : "PC low on space: ") + gb + " GB free on " + where +
                           ". Helper videos may stutter.");
        app.toastUntil = osGetTime() + 8000;  // (longer than a usual message)
        applog::log("helper: the PC has %d MB free on %s", mb, where.c_str());
        lastAt = t;
    }
    level = now;
}

// ---- a YouTube live's chat ---- While a YouTube video with no length (a live) plays: its chat is asked for every
// few seconds (YouTube says how long to wait) and shown on the bottom screen below the timeline, newest at the
// bottom; signed in, Chat sends one.
struct YtChat {
    std::string videoId;      // the live it's for ("" = none)
    std::string next, sendParams, error;
    std::vector<ytapi::ChatMessage> msgs;
    u64 nextAt = 0;
    bool on = false;          // it has a chat
};
static YtChat s_ytChat;
static const float kChatBtn = 26;

static void ytChatTick(App& app) {
    const bool live = app.view == View::Playing && s_playingYoutube && !s_ytShorts && s_player.isOpen() && s_player.duration() <= 0 &&
                      !s_shortSwitching;
    const std::string id = app.current.id.compare(0, 3, "yt:") == 0 ? app.current.id.substr(3) : "";
    if (!live || id.empty()) {
        if (!s_ytChat.videoId.empty()) s_ytChat = YtChat();
        return;
    }
    if (s_ytChat.videoId != id) s_ytChat = YtChat(), s_ytChat.videoId = id;
    if (s_ytChatJob || osGetTime() < s_ytChat.nextAt) return;
    if (!s_ytChat.msgs.empty() && s_ytChat.next.empty()) return;  // (the chat is over)
    struct R {
        ytapi::LiveChat c;
        bool ok = false;
    };
    R* r = new R();
    const std::string cont = s_ytChat.next;
    startJob(s_ytChatJob, "YouTube live chat", [r, id, cont] { r->ok = ytapi::liveChat(id, cont, r->c); },
             [r, id](bool canceled) {
                 if (!canceled && s_ytChat.videoId == id) {
                     YtChat& c = s_ytChat;
                     if (r->ok) {
                         c.on = true;
                         c.error.clear();
                         for (ytapi::ChatMessage& m : r->c.items) c.msgs.push_back(std::move(m));
                         if (c.msgs.size() > 60) c.msgs.erase(c.msgs.begin(), c.msgs.end() - 60);
                         c.next = r->c.next;
                         if (!r->c.sendParams.empty()) c.sendParams = r->c.sendParams;
                         c.nextAt = osGetTime() + r->c.waitMs;
                     } else {
                         c.error = r->c.error;
                         c.nextAt = osGetTime() + (c.on ? 10000 : 60000);  // (no chat: asked again much later)
                     }
                 }
                 delete r;
             }) || (delete r, false);
}

static void drawYtChat(App& app, float y0) {
    const float W = s_W, H = s_H, by = H - kChatBtn - 4;
    const bool canSend = ytapi::signedIn() && !s_ytChat.sendParams.empty();
    float y = by - 2;
    const float lineH = 13;
    for (size_t i = s_ytChat.msgs.size(); i-- > 0 && y - lineH >= y0;) {
        const ytapi::ChatMessage& m = s_ytChat.msgs[i];
        std::string line = m.author + (m.amount.empty() ? "" : " [" + m.amount + "]") + ": " + m.text;
        std::vector<std::string> lines = wrapLines(line, W - 12, 0.4f);
        for (size_t k = lines.size(); k-- > 0 && y - lineH >= y0;) {
            y -= lineH;
            text(lines[k], 6, y, 0.4f, !m.amount.empty() ? kGlow : k == 0 ? kText : kDim);
        }
    }
    if (s_ytChat.msgs.empty()) text(s_ytChat.error.empty() ? "Live chat: loading..." : "Live chat: " + s_ytChat.error, 6, y0, 0.4f, kDim, W - 12);
    hint(canSend ? "[A] pause  [B] stop" : "[A] pause  [B] stop  (sign in to YouTube to chat)", 6, by + 7, 0.38f, kDim);
    if (canSend) {
        fx::roundRect(W - 90, by, 0.5f, 86, kChatBtn, 8, kBar);
        textCentered("Chat", W - 47, by + 5, 0.45f, kText, 0.52f);
    }
}

// A tap on the bottom screen during a live with its chat: true if it was the Chat button.
static bool ytChatTouch(App& app, float px, float py) {
    const float W = portrait() ? 240 : 320, H = portrait() ? 320 : 240, by = H - kChatBtn - 4;
    if (!s_ytChat.on || s_ytChat.sendParams.empty() || !ytapi::signedIn() || py < by - 2 || px < W - 92) return false;
    askText("Say something in the live chat", 200, "", [=](App& app, const std::string& msg) {
        if (msg.empty()) return;
        if (s_ytShortJob) {
            showToast(app, "Still sending the last one, try again in a moment");
            return;
        }
        struct R {
            bool ok = false;
            std::string err;
        };
        R* r = new R();
        const std::string params = s_ytChat.sendParams;
        startJob(s_ytShortJob, "YouTube live chat", [r, params, msg] { r->ok = ytapi::sendChat(params, msg, r->err); },
                 [r, &app](bool canceled) {
                     if (!canceled) showToast(app, r->ok ? "Sent" : "Couldn't send it: " + r->err);
                     if (!canceled && r->ok) s_ytChat.nextAt = 0;  // (it shows with the next ones, asked at once)
                     delete r;
                 }) || (delete r, false);
        return;
    });
    return true;
}
static void partyTick(App& app);

// The player's bottom screen sheets and controls (defined with the Shorts comments, whose list they share).
enum { kPanelNone, kPanelUp, kPanelComments, kPanelAbout };
static void drawPlayerPanel(App& app);
static void drawPlayerHome(App& app, bool buffering);
static void playerPanelInput(App& app, u32& down, u32 held, u32& repeat);
static void playerHomeTouch(App& app, u32 down, u32 held, bool controls);
static bool playerPanelShown();
static bool playerPanelMoving();  // (sliding, dragged, coasting: the Old 3DS draws it every frame meanwhile)
static void panelOpen(App& app, int which);
static std::string ytNowId(const App& app);
static bool s_homeBtnShown = false;
static float s_handleY = -1;  // (the swipe tabs' row: tapping one opens it)

static void drawPlayer(App& app) {
    u64 now = osGetTime();
    double pos = s_player.position(), dur = s_player.duration();
    if (s_job && s_job->seekJob && s_seekJobAt >= 0) {  // a helper stream's jump loading: where it goes
        pos = s_seekAgain >= 0 ? s_seekAgain : s_seekJobAt;
        if (dur <= 0) dur = app.helperDuration;
    }

    bool buffering = shownBuffering();
    bool info = app.settings.showInfo || s_player.paused();
    const u64 topT0 = svcGetSystemTick();
    for (int eye = 0; eye < (s_stereoNow ? 2 : 1); ++eye) {  // 3D video: the right eye gets its own half of the frame
    C3D_RenderTarget* leftTarget = s_top;
    if (eye) s_top = s_topRight;
    s_player.setEye(eye);
        targetClear(s_top, kBlack);
        sceneBegin(s_top);
        if (s_playingYoutube && s_ytShorts) drawShortsVideo(app);  // (it slides with the finger; the next one's picture)
        else s_player.draw(0, 0, s_W, s_H, (PictureMode)app.settings.pictureMode, (PictureFlip)app.settings.flip, app.settings.rotate);
        if (app.settings.ambient) drawAmbient(app);

        // Subtitles (the delay moves them later: look up an earlier moment).
        std::string subLine;
        double subT = pos - app.subDelay;
        bool haveSub = false;
        if (app.embeddedSub >= 0) haveSub = s_player.subtitleAt(app.embeddedSub, subT, subLine);
        else if (app.subIndex >= 0) {
            const std::string* line = app.subTrack.at(subT);
            if (line) {
                subLine = *line;
                haveSub = true;
            }
        }
        if (haveSub && !subLine.empty()) {
            // In the picture's own frame, not the menus': the picture can be turned (Turn picture: quarter turns
            // clockwise) and flipped apart from the app's orientation, so the words go along the bottom of the
            // picture as it stands (upside down when it's flipped upside down; a mirror leaves them as they are).
            const bool vflip = app.settings.flip == (int)PictureFlip::Vertical || app.settings.flip == (int)PictureFlip::Both;
            const int turn = (app.settings.rotate + (vflip ? 2 : 0)) & 3;
            const float VW = turn & 1 ? s_H : s_W, VH = turn & 1 ? s_W : s_H;  // the view as the picture sees it
            C3D_Mtx keepView;
            C2D_ViewSave(&keepView);
            if (turn == 1) C2D_ViewTranslate(s_W, 0), C2D_ViewRotate((float)M_PI_2);
            else if (turn == 2) C2D_ViewTranslate(s_W, s_H), C2D_ViewRotate((float)M_PI);
            else if (turn == 3) C2D_ViewTranslate(0, s_H), C2D_ViewRotate(-(float)M_PI_2);
            struct ViewBack {
                C3D_Mtx* m;
                ~ViewBack() { C2D_ViewRestore(m); }
            } viewBack{&keepView};
            float scale = kSubScales[app.settings.subSize];
            {  // wrapped to the picture's width (Japanese and Chinese have no spaces: split between characters)
                const std::vector<std::string>& wl = wrapLines(subLine, VW - 14, scale / s_fontScale);
                std::string joined;
                for (size_t k = 0; k < wl.size(); ++k) joined += (k ? "\n" : "") + wl[k];
                subLine = joined;
            }
            C2D_Text t;
            C2D_TextParse(&t, s_buf, subLine.c_str());
            C2D_TextOptimize(&t);
            float w, h;
            C2D_TextGetDimensions(&t, scale, scale, &w, &h);
            w = std::min(w, VW - 8);
            const float cx = VW / 2, by = VH - (s_playingYoutube && s_ytShorts && !turn ? 60 : 4);  // (Shorts: above the words)
            if (app.settings.subBackground) {
                fx::roundRect(cx - w / 2 - 5, by - 3 - h, 0.45f, w + 10, h + 5, 4, kShade);
            } else {  // no box: a dark outline keeps the text readable
                static const float off[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
                for (const auto& o : off)
                    C2D_DrawText(&t, C2D_WithColor | C2D_AlignCenter, cx + o[0], by - h + o[1], 0.49f, scale, scale, kBlack);
            }
            C2D_DrawText(&t, C2D_WithColor | C2D_AlignCenter, cx, by - h, 0.5f, scale, scale, C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF));  // (white whatever the theme)
        }
        if (info && (now < app.osdUntil || s_player.paused() || buffering)) {
            C2D_DrawRectSolid(0, 0, 0.45f, s_W, 18, kShade);
            text(clip(app.current.name + "  " + app.videoLabel, (size_t)(s_W / 6.9f)), 4, 2, 0.45f, kText);
        }
        if (buffering) {  // a soft disc with a turning ring (details are on the bottom screen)
            fx::glow(s_W / 2 - 24, s_H / 2 - 24, 0.44f, 48, 48, 24, kGlow, 0.35f);
            fx::roundRect(s_W / 2 - 24, s_H / 2 - 24, 0.45f, 48, 48, 24, fx::alpha(kBlack, 0x90));
            fx::spinner(s_W / 2, s_H / 2, 13, 0.47f, kText);
        } else if (s_player.paused() && !(s_playingYoutube && s_ytShorts)) {
            textCentered("Paused", s_W / 2, s_H / 2 - 10, 0.6f, kText);
        }
        if (s_playingYoutube && s_ytShorts) drawShortsPop();
        drawPartyFloats(app);  // (watch party reactions)
        if (!partySyncing() && !partyGateWaiting()) partyDrawNotice();
        if (info && now < app.toastUntil) {
            C2D_DrawRectSolid(0, 20, 0.45f, s_W, 18, kShade);
            text(app.toast, 4, 22, 0.45f, kText);
        }
        if (!s_playerTopOnly) drawSkipTop(app, haveSub && !subLine.empty());  // (Skip intro / Next episode)

        drawJobBanner();
    s_top = leftTarget;
    }
    s_player.setEye(0);
    s_uiTopTicks += svcGetSystemTick() - topT0;
    if (s_playerTopOnly) return;  // (browsing: the app has the bottom screen)
    s_bottomDrawn = true;
    if (applog::oldConsole() && !app.optionsOpen && !app.seekDrag && !kb_active() && !playerPanelMoving() && now >= s_bottomBusyUntil) {
        if (app.bottomOff || now < s_bottomNext) {  // (screen off: nothing to see)
            s_bottomDrawn = false;
            return;
        }
        s_bottomNext = now + 250;
    }
    const u64 bottomT0 = svcGetSystemTick();
    struct BottomTime {
        u64 t0;
        ~BottomTime() { s_uiBottomTicks += svcGetSystemTick() - t0; }
    } bottomTime{bottomT0};

    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    if (kb_active()) {  // the keyboard alone
        sceneBegin(s_bottom, true);
        kb_draw_bottom();
        s_kbDrawn = true;
        return;
    }
    if (app.optionsOpen) {
        drawOptions(app);
        return;
    }
    if (partyOn() && s_chatBlack) {
        drawPartyChatBlack();
        return;
    }
    if (partyOn() && s_chatFull && !app.locked) {
        drawPartyChatFull(app);
        return;
    }
    if (s_playingYoutube && s_ytShorts) {  // Shorts: their own bottom screen (the YouTube part)
        drawShortsBottom(app);
        return;
    }
    const size_t chars = (size_t)((s_W - 12) / 6.4f);
    text(clip(app.current.name, chars), 6, 4, 0.5f, kText);
    text(clip(app.videoLabel, chars + 8), 6, 20, 0.42f, kDim);
    // Timeline: drag along it, the video jumps when the finger lifts.
    const float bx = kSeekX, bw = kSeekW, by = 62;
    double shown = app.seekDrag ? app.seekTo : pos;
    float target = dur > 0 ? (float)std::max(0.0, std::min(1.0, shown / dur)) : 0;
    app.shownPos = app.seekDrag ? target : fx::ease(app.shownPos, target, 0.25f);
    fx::roundRect(bx, by, 0.4f, bw, 6, 3, kSel);
    if (dur > 0) {
        fx::roundRect(bx, by, 0.42f, std::max(6.0f, bw * app.shownPos), 6, 3, kBar);
        float kx = bx + bw * app.shownPos, r = app.seekDrag ? 8 : 5;
        if (app.seekDrag) {
            fx::glow(kx - r, by + 3 - r, 0.43f, 2 * r, 2 * r, r, kGlow, 0.6f);
            float tx = std::max(bx + 22, std::min(bx + bw - 22, kx));
            fx::roundRect(tx - 24, by - 26, 0.44f, 48, 17, 6, kBar);
            textCentered(clockText(app.seekTo), tx, by - 24, 0.45f, kText, 0.46f);
        }
        fx::roundRect(kx - r, by + 3 - r, 0.45f, 2 * r, 2 * r, r, kText);
    }
    text(clockText(shown), bx, 74, 0.45f, kText);
    text(dur > 0 ? clockText(dur) : "--:--", bx + bw - 40, 74, 0.45f, kText);
    drawSkipBottom(app);  // (Skip intro / Next episode: tap or R)
    s_homeBtnShown = false, s_handleY = -1;  // (drawn again below when they're there)
    if (partyOn() && !app.locked) {  // a watch party: its chat and reactions below
        drawPartyBottom(app, 94);
        return;
    }
    if (!s_ytChat.videoId.empty() && !app.locked) {  // a YouTube live: its chat below
        drawYtChat(app, 94);
        drawPlayerPanel(app);
        return;
    }
    // (the buffer, the file's details, the network and the subtitles moved to the About sheet: swipe right)
    if (!app.locked) {
        drawPlayerHome(app, buffering);
        drawPlayerPanel(app);
        return;
    }
    if (app.locked) {
        const float mid = s_W / 2;
        fx::roundRect(mid - 110, s_H - 64, 0.5f, 220, 40, 10, kSel);
        textCentered("Controls locked", mid, s_H - 60, 0.5f, kText, 0.52f);
        textCentered("Hold L+R, press Down to unlock", mid, s_H - 43, 0.4f, kDim, 0.52f);
        return;
    }
    if (portrait())
        hint("[A] pause  [B] stop\nLeft/Right 10s  [L]/[R] 1 min\nUp/Down volume  [Y] subtitles\n[X] screen off  SELECT options\n[L]+[R]+Down lock  Hold START: browse",
             6, s_H - 74, 0.4f, kDim);
    else
        hint("[A] pause  [B] stop  Left/Right 10s  [L]/[R] 1 min\nUp/Down volume  [Y] subtitles  [X] screen off\nSELECT options  Hold START: browse  [L]+[R]+Up episodes",
             6, 190, 0.4f, kDim);
}

// Apply settings: the waiting changes, with one new start.
static void applyRestartOptions(App& app) {
    const OptRestart was = s_optRestart;
    const bool yt = app.settings.ytHeight != was.ytHeight && s_ytPlayingNow;
    const bool to3d = app.settings.to3d != was.to3d && s_viaHelperNow;
    const bool hw = app.settings.hardwareDecoding != was.hw;
    s_optRestart = OptRestart();
    app.optionsOpen = false;
    app.picker = 0;
    app.optionsCursor = 0;
    app.settingsDirty = true;
    saveSettingsIfChanged(app);
    s_want3d = app.settings.to3d && pchelper::sbsReady();
    if (to3d && app.settings.to3d && !s_want3d && !yt && !hw) {
        showToast(app, "2D to 3D: getting it ready on the PC; the next video comes in 3D");
        return;
    }
    if (yt) ytRestartAtHeight(app);  // (another version: a new start, which takes the others along)
    else if (to3d || hw) reopenAt(app, s_player.position(), "Applying the settings");
}

static void toggleOptions(App& app) {
    app.optionsOpen = !app.optionsOpen;
    app.picker = 0;
    if (app.optionsOpen && app.bottomOff) {
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        app.bottomOff = false;
    }
    if (app.optionsOpen) {
        if (!s_optRestart.open) s_optRestart = OptRestart{true, app.settings.ytHeight, app.settings.to3d, app.settings.hardwareDecoding};
        return;
    }
    saveSettingsIfChanged(app);
    if (optPending(app)) showToast(app, "Not applied yet: Apply settings in the options starts the video again");
}

static void toggleSubtitles(App& app) {
    int n = subChoiceCount(app);
    if (n <= 1) {
        showToast(app, "No subtitles found for this video");
        return;
    }
    int cur = currentSubChoice(app);
    if (cur != 0) {
        app.lastSubChoice = cur;
        setSubChoice(app, 0);
        showToast(app, "Subtitles off");
    } else {
        // (what was on, this series' language, Settings' language, else the first there is)
        int c = app.lastSubChoice >= 1 && app.lastSubChoice < n ? app.lastSubChoice : 0;
        if (!c) c = subChoiceIn(app, seriesChoice(app).sub);
        if (!c) c = subChoiceIn(app, app.settings.subtitleLang);
        setSubChoice(app, c ? c : 1);
    }
}

// ---- skip intro, the next episode, YouTube's next video ---- Intro and credits times: TheIntroDB, then IntroDB
// (TV, by IMDb id, season and episode), then AniSkip for anime (its MyAnimeList id from arm.haglund.dev: the IMDb
// id's season, or the Kitsu id). Without credits times the next episode is offered in the last 30 seconds. R or a
// tap on the button does it; a watch party's guests see none (the host decides: its jump and its next episode reach
// everyone).
struct SkipTimes {
    double introS = -1, introE = -1, outroS = -1;
    std::string from;
};
struct SkipState {
    std::string videoId;
    bool asked = false;
    SkipTimes t;
    bool introAuto = false;
    bool upAsked = false, upReady = false;
    ytapi::Item up;
};
static SkipState s_sk;

static bool skipJson(const std::string& url, Json& j) {
    http::Response r = http::get(url);
    return r.ok && Json::parse(r.body, j);
}

// Blocking (a job's thread).
static SkipTimes skipFetch(const std::string& videoId, int season, int ep, double dur) {
    SkipTimes t;
    std::vector<std::string> part;
    for (size_t a = 0;;) {
        size_t b = videoId.find(':', a);
        part.push_back(videoId.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    std::string imdb = part[0].compare(0, 2, "tt") == 0 ? part[0] : "";
    std::string kitsu = part.size() >= 2 && part[0] == "kitsu" ? part[1] : "";
    const std::string se = "&season=" + std::to_string(season) + "&episode=" + std::to_string(ep);
    if (!imdb.empty() && season > 0 && ep > 0) {
        Json j;
        if (skipJson("https://api.theintrodb.org/v3/media?imdb_id=" + imdb + se, j)) {
            const Json& in = j["intro"];
            if (in.size() && in[(size_t)0]["end_ms"].num(-1) > 0) {
                t.introS = in[(size_t)0]["start_ms"].num(0) / 1000, t.introE = in[(size_t)0]["end_ms"].num(-1) / 1000;
                t.from = "TheIntroDB";
            }
            const Json& cr = j["credits"];
            if (cr.size() && cr[(size_t)0]["start_ms"].num(-1) > 0) t.outroS = cr[(size_t)0]["start_ms"].num(-1) / 1000, t.from = "TheIntroDB";
        }
        if (t.introE < 0 || t.outroS < 0) {
            Json k;
            if (skipJson("https://api.introdb.app/segments?imdb_id=" + imdb + se, k)) {
                if (t.introE < 0 && k["intro"]["end_sec"].num(-1) > 0)
                    t.introS = k["intro"]["start_sec"].num(0), t.introE = k["intro"]["end_sec"].num(-1), t.from += t.from.empty() ? "IntroDB" : " + IntroDB";
                if (t.outroS < 0 && k["outro"]["start_sec"].num(-1) > 0)
                    t.outroS = k["outro"]["start_sec"].num(-1), t.from += t.from.empty() ? "IntroDB" : " + IntroDB";
            }
        }
    }
    if ((t.introE < 0 || t.outroS < 0) && ep > 0 && (!imdb.empty() || !kitsu.empty())) {  // anime: AniSkip
        long mal = 0;
        Json a;
        if (!kitsu.empty()) {
            if (skipJson("https://arm.haglund.dev/api/v2/ids?source=kitsu&id=" + kitsu, a)) mal = (long)a["myanimelist"].num(0);
        } else if (skipJson("https://arm.haglund.dev/api/v2/imdb?id=" + imdb, a) && a.isArray()) {
            for (size_t i = 0; i < a.size() && !mal; ++i)
                if ((long)a[i]["thetvdb-season"].num(-1) == season || (long)a[i]["themoviedb-season"].num(-1) == season)
                    mal = (long)a[i]["myanimelist"].num(0);
            if (!mal && a.size() == 1) mal = (long)a[(size_t)0]["myanimelist"].num(0);
        }
        Json r;
        if (mal > 0 && skipJson("https://api.aniskip.com/v2/skip-times/" + std::to_string(mal) + "/" + std::to_string(ep) +
                                    "?types%5B%5D=op&types%5B%5D=ed&episodeLength=" + std::to_string((long)dur), r)) {
            const Json& res = r["results"];
            for (size_t i = 0; i < res.size(); ++i) {
                const std::string kind = res[i]["skipType"].str();
                const Json& iv = res[i]["interval"];
                if (kind == "op" && t.introE < 0 && iv["endTime"].num(-1) > 0)
                    t.introS = iv["startTime"].num(0), t.introE = iv["endTime"].num(-1), t.from += t.from.empty() ? "AniSkip" : " + AniSkip";
                if (kind == "ed" && t.outroS < 0 && iv["startTime"].num(-1) > 0)
                    t.outroS = iv["startTime"].num(-1), t.from += t.from.empty() ? "AniSkip" : " + AniSkip";
            }
        }
    }
    // (times for another cut of the episode can fall outside this one)
    if (t.introE <= t.introS || (dur > 0 && t.introE > dur)) t.introS = t.introE = -1;
    if (dur > 0 && (t.outroS >= dur - 1 || t.outroS < dur * 0.5)) t.outroS = -1;
    return t;
}

// Season and episode of what plays: the title's list, else the id ("tt123:1:3", "kitsu:123:3").
static void videoSE(const App& app, int& season, int& ep) {
    season = ep = 0;
    for (const Episode& e : app.episodes)
        if (e.id == app.videoId) season = e.season, ep = e.episode;
    if (ep) return;
    std::vector<std::string> p;
    for (size_t a = 0;;) {
        size_t b = app.videoId.find(':', a);
        p.push_back(app.videoId.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    if (p.size() >= 3 && p[0].compare(0, 2, "tt") == 0) season = atoi(p[1].c_str()), ep = atoi(p[2].c_str());
    else if (p.size() >= 3 && p[0] == "kitsu") season = 1, ep = atoi(p[2].c_str());
}

static int nextEpisodeIndex(const App& app) {
    if (!isSeries(app.current.type)) return -1;
    for (size_t i = 0; i + 1 < app.episodes.size(); ++i)
        if (app.episodes[i].id == app.videoId) {
            if (app.episodes[i + 1].season == 0 && app.episodes[i].season != 0) return -1;  // (specials come last: not "next")
            return (int)i + 1;
        }
    return -1;
}
static bool hasNextEpisode(const App& app) { return nextEpisodeIndex(app) >= 0; }

// Every frame of a video: its times asked for once, the intro skipped by itself (if so set), YouTube's next video.
static void skipTick(App& app) {
    if (!s_player.isOpen()) return;
    if (s_sk.videoId != app.videoId) {
        s_sk = SkipState();
        s_sk.videoId = app.videoId;
    }
    const double dur = s_player.duration(), pos = s_player.position();
    if (dur <= 0) return;
    if (!s_sk.asked && !s_skipJob && !s_playingYoutube && isSeries(app.current.type) &&
        (app.settings.skipIntro != 2 || app.settings.nextEpisode != 2)) {
        s_sk.asked = true;
        int season, ep;
        videoSE(app, season, ep);
        struct R { SkipTimes t; };
        R* r = new R();
        const std::string vid = app.videoId;
        if (!startJob(s_skipJob, "Intro and credits times", [r, vid, season, ep, dur] { r->t = skipFetch(vid, season, ep, dur); },
                      [r, vid](bool canceled) {
                          if (!canceled && s_sk.videoId == vid) {
                              s_sk.t = r->t;
                              applog::log("skip times %s: intro %.1f-%.1f, credits %.1f (%s)", vid.c_str(), r->t.introS, r->t.introE,
                                          r->t.outroS, r->t.from.empty() ? "none found" : r->t.from.c_str());
                          }
                          delete r;
                      }))
            delete r;
    }
    if (app.settings.skipIntro == 1 && s_sk.t.introE > 0 && !s_sk.introAuto && !partyLocked(app) && !s_player.paused() &&
        pos >= s_sk.t.introS && pos < s_sk.t.introE - 3) {
        s_sk.introAuto = true;
        s_player.seek(s_sk.t.introE);
        showToast(app, "Skipped the intro (L: back a minute)");
    }
    // YouTube: the next video (its first related one), asked for near the end
    if (s_playingYoutube && !s_ytShorts && !s_ytPlaylistRun && app.settings.ytAutoplay && !s_sk.upAsked && !s_nextJob && dur > 20 &&
        pos > dur - 30 && app.videoId.compare(0, 3, "yt:") == 0) {
        s_sk.upAsked = true;
        struct R { ytapi::Item up; bool ok = false; };
        R* r = new R();
        const std::string id = app.videoId.substr(3), vid = app.videoId;
        if (!startJob(s_nextJob, "YouTube (the next video)", [r, id] { r->ok = ytapi::upNext(id, r->up); },
                      [r, vid](bool canceled) {
                          if (!canceled && r->ok && s_sk.videoId == vid) {
                              s_sk.up = r->up;
                              s_sk.upReady = true;
                          }
                          delete r;
                      }))
            delete r;
    }
}

// What the player offers now: 0 nothing, 1 Skip intro, 2 Next episode, 3 YouTube's next video.
static int skipPrompt(App& app) {
    if (!s_player.isOpen() || partyLocked(app) || app.videoId != s_sk.videoId) return 0;
    const double dur = s_player.duration(), pos = s_player.position();
    if (dur <= 0) return 0;
    if (s_playingYoutube)
        return !s_ytShorts && app.settings.ytAutoplay && s_sk.upReady && pos > dur - 20 ? 3 : 0;
    if (app.settings.skipIntro != 2 && s_sk.t.introE > 0 && pos >= s_sk.t.introS - 0.5 && pos < s_sk.t.introE - 2) return 1;
    const bool queued = partyQueueWaiting();  // (the queue plays before the next episode)
    if (app.settings.nextEpisode != 2 && (hasNextEpisode(app) || queued)) {
        const double from = s_sk.t.outroS > 0 ? s_sk.t.outroS : dur > 300 ? dur - 30 : -1;
        if (from > 0 && pos >= from) return queued ? 4 : 2;
    }
    return 0;
}

// The next episode's countdown: with "At the credits, then by itself", the next episode starts nextWait s after its
// button shows, as on Netflix. Pausing (A) stops it for this episode (then it starts when the episode ends).
struct NextCountdown {
    std::string videoId;
    u64 seenAt = 0;   // the last frame it ran (0: not started)
    int goneMs = 0;   // of the countdown: only while the video is there (not in the HOME Menu, nor behind the options)
    bool stopped = false;
};
static NextCountdown s_nextCd;
static int nextCountdownLeft(App& app) {  // seconds, or -1 (none)
    if (app.settings.nextEpisode != 0 || s_nextCd.videoId != app.videoId || s_nextCd.stopped || !s_nextCd.seenAt) return -1;
    return std::max(0, (app.settings.nextWait * 1000 - s_nextCd.goneMs + 999) / 1000);
}
static void skipAct(App& app, int prompt);
static void askNextSources(App& app);
static void nextCountdownTick(App& app, int prompt) {
    if (app.settings.nextEpisode != 0) return;
    if (s_nextCd.videoId != app.videoId) s_nextCd = NextCountdown{app.videoId, 0, 0, false};
    if (s_nextCd.stopped) return;
    if (prompt != 2) {  // (jumped back out of the credits: a whole countdown the next time)
        s_nextCd.seenAt = 0, s_nextCd.goneMs = 0;
        return;
    }
    if (s_player.paused()) {
        if (s_nextCd.seenAt) s_nextCd.stopped = true, showToast(app, "Next episode: not by itself this time (R: now)");
        return;
    }
    const u64 now = osGetTime();
    if (!s_nextCd.seenAt) askNextSources(app);
    else s_nextCd.goneMs += (int)std::min<u64>(now - s_nextCd.seenAt, 250);
    s_nextCd.seenAt = now;
    if (nextCountdownLeft(app) == 0) {
        applog::log("next episode: the countdown ran out");
        s_nextCd.stopped = true;
        skipAct(app, 2);
    }
}

static std::string skipPromptText(App& app, int prompt) {
    if (prompt == 1) return "Skip intro";
    if (prompt == 2) {
        const int i = nextEpisodeIndex(app);
        const int left = nextCountdownLeft(app);
        return (i < 0 ? "Next episode" : "Next episode: " + episodeLabel(app.episodes[i])) +
               (left > 0 ? "  in " + std::to_string(left) + " s (A: stay)" : "");
    }
    if (prompt == 3) return "Up next: " + s_sk.up.title;
    if (prompt == 4 && !s_queue.empty())
        return "Next in the queue: " + s_queue.front().name +
               (s_queue.front().label.empty() || s_queue.front().label == s_queue.front().name ? "" : " - " + s_queue.front().label);
    return "";
}

// Like the last source: the same torrent (a season pack), the same addon, resolution and release words.
static std::string btihOf(const std::string& url) {
    size_t p = url.find("btih:");
    if (p == std::string::npos) return "";
    std::string h = url.substr(p + 5, 40);
    for (char& c : h) c = (char)tolower((unsigned char)c);
    return h;
}
static std::set<std::string> labelWords(const std::string& s) {
    std::set<std::string> out;
    std::string w;
    for (size_t i = 0; i <= s.size(); ++i) {
        char c = i < s.size() ? s[i] : ' ';
        if (isalnum((unsigned char)c)) {
            w += (char)tolower((unsigned char)c);
            continue;
        }
        bool digits = !w.empty() && std::all_of(w.begin(), w.end(), [](char d) { return isdigit((unsigned char)d); });
        if (w.size() >= 3 && !digits) out.insert(w);
        w.clear();
    }
    return out;
}
static int pickLike(App& app, const Stream& prev) {
    const bool helper = app.settings.pcHelper && pchelper::available();
    int hidden = 0;
    std::vector<int> order = sourceOrder(app, helper, hidden);
    const std::string ph = btihOf(prev.url);
    const std::set<std::string> pw = labelWords(prev.label);
    int best = -1, bestScore = -1;
    for (int i : order) {
        const Stream& st = app.streams.accepted[i];
        if (st.needsHelper && !helper) continue;
        int score = 0;
        if (!ph.empty() && btihOf(st.url) == ph) score += 1000;
        if (st.addonName == prev.addonName) score += 100;
        if (prev.resolution && st.resolution == prev.resolution) score += 50;
        for (const std::string& w : labelWords(st.label)) score += pw.count(w) ? 5 : 0;
        if (score > bestScore) best = i, bestScore = score;  // (a tie: the earlier, as the list sorts them)
    }
    return best;
}

// Its sources asked for, one like the last picked and started (none playable: the list, to pick one).
// The next episode's sources, asked for as its countdown starts: it begins at once then (it asked every addon first,
// 2-10 s of nothing). Not on an Old 3DS: the requests' encryption would take the time its decoder needs.
struct NextSources {
    std::string videoId;
    StreamResult res;
    volatile bool done = false;
};
static std::shared_ptr<NextSources> s_nextSrc;
static void askNextSources(App& app) {
    const int i = nextEpisodeIndex(app);
    if (i < 0 || s_nextSrcJob || memwatch::tight()) return;
    const std::string id = app.episodes[i].id, type = app.current.type;
    StreamResult have;
    if ((s_nextSrc && s_nextSrc->videoId == id) || s_checker.cachedStreams(type, id, have)) return;
    auto n = std::make_shared<NextSources>();
    n->videoId = id;
    const bool strict = app.settings.requireKnownAudio;
    auto addons = app.addons.shared();
    if (startJob(s_nextSrcJob, "The next episode's sources",
                 [n, addons, type, id, strict] {
                     n->res = fetchStreams(*addons, type, id, strict);
                     __sync_synchronize();
                     n->done = true;
                 },
                 [](bool) {}))
        s_nextSrc = n;
}

static void autoPlayVideo(App& app, const std::string& videoId, const std::string& label, const Stream& prev) {
    std::shared_ptr<NextSources> ahead = s_nextSrc && s_nextSrc->videoId == videoId ? s_nextSrc : nullptr;
    s_nextSrc.reset();
    app.videoId = videoId;
    app.videoLabel = label;
    auto go = [prev](App& a) {
        int k = pickLike(a, prev);
        if (k < 0) {
            a.cursorStreams = 1;
            showStreams(a);
            a.status = "No source like the last one for " + a.videoLabel + ": pick one.";
            return;
        }
        startPlayback(a, a.streams.accepted[k]);
    };
    if (ahead && ahead->done && !ahead->res.accepted.empty()) {
        app.streams = std::move(ahead->res);
        go(app);
        return;
    }
    if (s_checker.cachedStreams(app.current.type, videoId, app.streams)) {
        go(app);
        return;
    }
    struct R { StreamResult res; };
    R* r = new R();
    const std::string type = app.current.type;
    const bool strict = app.settings.requireKnownAudio;
    auto addons = app.addons.shared();
    if (!runJob("Starting " + label,
                [r, addons, type, videoId, strict, ahead] {
                    while (ahead && !ahead->done) svcSleepThread(20000000LL);  // (being asked already: not twice)
                    if (ahead && !ahead->res.accepted.empty()) r->res = std::move(ahead->res);
                    else r->res = fetchStreams(*addons, type, videoId, strict);
                },
                [r, &app, go](bool canceled) {
                    if (!canceled) {
                        app.streams = std::move(r->res);
                        go(app);
                    }
                    delete r;
                }))
        delete r;
}

// The video stops without going to a page (another starts at once); finished: counted as watched.
static void closeForNext(App& app, bool finished) {
    const double dur = s_player.duration();
    if (finished && s_player.isOpen() && dur > 0 && app.current.id != "test" && app.current.id.compare(0, 3, "yt:") != 0) {
        storage::HistoryEntry h;
        h.metaId = app.current.id, h.type = app.current.type, h.name = app.current.name;
        h.videoId = app.videoId, h.label = app.videoLabel;
        h.position = dur, h.duration = dur;
        storage::saveProgress(h);
    } else {
        saveProgress(app);
    }
    if (s_player.isOpen()) syncProgress(app, app.current, app.videoId, finished ? dur : s_player.position(), dur);
    s_player.close();
    pchelper::setActive("");
    app.optionsOpen = false;
    app.picker = 0;
    optRestartClear();
    s_chatFull = s_chatBlack = false;
    app.locked = app.seekDrag = false;
    app.lastSubChoice = -1;
    saveSettingsIfChanged(app);
    if (app.bottomOff) {
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        app.bottomOff = false;
    }
}

// Another episode of what plays (the player's Episodes, Next episode): a source like the last one.
static void playEpisodeAt(App& app, int idx) {
    if (idx < 0 || idx >= (int)app.episodes.size()) return;
    const Stream prev = s_lastStream;
    const double dur = s_player.duration(), pos = s_player.position();
    const bool credits = idx == nextEpisodeIndex(app) && dur > 0 && (s_sk.t.outroS > 0 ? pos >= s_sk.t.outroS - 5 : pos > dur * 0.9);
    closeForNext(app, credits);
    app.episodeRef = idx;
    app.titleOnButton = false;
    app.trailerTried = true;  // (no trailer behind: the next video starts)
    showEpisodes(app);  // (its page behind while the sources come)
    const Episode e = app.episodes[idx];
    autoPlayVideo(app, e.id, episodeLabel(e), prev);
}

static void skipAct(App& app, int prompt) {
    if (prompt == 1) {
        s_sk.introAuto = true;
        s_player.seek(s_sk.t.introE);
        showToast(app, "Intro skipped (L: back a minute)");
    } else if (prompt == 2) {
        playEpisodeAt(app, nextEpisodeIndex(app));
    } else if (prompt == 3) {
        const ytapi::Item it = s_sk.up;
        stopPlayback(app, "");
        ytPlay(app, it, s_ytViaPc, false);
    } else if (prompt == 4) {
        queuePlayAt(app, 0);
    }
}

// The button: on the video (small, its corner) and on the bottom screen (tap).
static void drawSkipTop(App& app, bool subShown) {
    const int pr = skipPrompt(app);
    if (!pr) return;
    const std::string t = "R  " + skipPromptText(app, pr);
    const float w = std::min(s_W - 16, 14 + 5.4f * (float)t.size()), y = subShown ? 42 : s_H - 28;
    fx::roundRect(s_W - w - 8, y, 0.46f, w, 20, 7, fx::alpha(kBlack, 0xB8));
    fx::roundRect(s_W - w - 8, y + 19, 0.465f, w, 1.5f, 0.5f, kBar);
    text(clip(t, (size_t)((w - 10) / 5.4f)), s_W - w - 2, y + 3, 0.42f, kText);
}
static const float kSkipBtnY = 36, kSkipBtnH = 21;
static void drawSkipBottom(App& app) {
    const int pr = skipPrompt(app);
    if (!pr) return;
    fx::roundRect(6, kSkipBtnY, 0.5f, s_W - 12, kSkipBtnH, 7, kBar);
    textCentered(clip("[R] " + skipPromptText(app, pr), (size_t)((s_W - 24) / 5.8f)), s_W / 2, kSkipBtnY + 3, 0.45f, kText, 0.52f);
}

static void ytShortTitles(App& app);
static u32 s_playPrevHeld = 0;  // (handlePlayerInput and seekWhileLoading: one of them each frame)

// The jump Left/Right (10 s) and L/R (1 min, when let go so L+R combos don't jump; held, they keep jumping) ask for.
static double seekStep(App& app, u32 down, u32 held, u32 repeat, u32 up, bool lr) {
    double step = 0;
    if (repeat & KEY_DLEFT) step -= 10;
    if (repeat & KEY_DRIGHT) step += 10;
    if (!lr) {
        if ((repeat & ~down) & KEY_L) step -= 60, app.shoulderRepeated = true;
        if ((repeat & ~down) & KEY_R) step += 60, app.shoulderRepeated = true;
    }
    if ((up & (KEY_L | KEY_R)) && !app.shoulderCombo && !app.shoulderRepeated) step += (up & KEY_L) ? -60 : 60;
    if (!(held & (KEY_L | KEY_R))) app.shoulderCombo = app.shoulderRepeated = false;
    return step;
}

// While a helper stream's jump loads (restartLive): more jumps, from where the last one goes.
static void seekWhileLoading(App& app, u32 down, u32 held, u32 repeat) {
    const u32 up = s_playPrevHeld & ~held;
    s_playPrevHeld = held;
    const bool lr = (held & KEY_L) && (held & KEY_R);
    if (lr) app.shoulderCombo = true;
    if (partyLocked(app) || app.locked) return;
    const double dur = app.helperDuration;
    const double base = s_seekAgain >= 0 ? s_seekAgain : s_seekJobAt;
    double to = -1;
    const double step = seekStep(app, down, held, repeat, up, lr);
    if (step != 0) to = base + step;
    if (down & KEY_TOUCH) {
        touchPosition t;
        applog::readTouch(t);
        if (t.py >= 40 && t.py <= 92 && dur > 0) app.seekDrag = true;
    }
    if (app.seekDrag) {
        if (held & KEY_TOUCH) {
            touchPosition t;
            applog::readTouch(t);
            app.seekTo = std::max(0.0, std::min(1.0, (t.px - kSeekX) / (double)kSeekW)) * dur;
        } else {
            app.seekDrag = false;
            to = app.seekTo;
        }
    }
    if (to < 0 && step == 0) return;
    if (dur > 0) to = std::min(to, dur - 1);
    to = std::max(0.0, to);
    s_seekAgain = to;
    showToast(app, "-> " + clockText(to));
    app.osdUntil = osGetTime() + 3000;
}

static void handlePlayerInput(App& app, u32 down, u32 held, u32 repeat) {
    u32 up = s_playPrevHeld & ~held;
    s_playPrevHeld = held;
    bool lr = (held & KEY_L) && (held & KEY_R);
    if (lr) app.shoulderCombo = true;
    if (lr && (down & KEY_DDOWN)) {
        app.locked = !app.locked;
        app.seekDrag = false;
        app.picker = 0;
        showToast(app, app.locked ? "Controls locked (L+R+Down unlocks)" : "Controls unlocked");
        app.osdUntil = osGetTime() + 3000;
        return;
    }
    if (app.locked) {
        if (down & ~(KEY_L | KEY_R)) showToast(app, "Locked: hold L+R and press Down to unlock");
        if (!(held & (KEY_L | KEY_R))) app.shoulderCombo = app.shoulderRepeated = false;
        return;
    }
    if (app.picker == 3) {  // Episodes: a page of its own
        episodeListInput(app, down, held, repeat);
        return;
    }
    if (app.picker) {  // audio / subtitle / queue dropdown
        int n = pickerCount(app);
        if (n <= 0 || (down & (KEY_B | KEY_SELECT))) {
            app.picker = 0;
            return;
        }
        if (repeat & KEY_DDOWN) app.pickerCursor = (app.pickerCursor + 1) % n;
        if (repeat & KEY_DUP) app.pickerCursor = (app.pickerCursor + n - 1) % n;
        if (repeat & KEY_DRIGHT) app.pickerCursor = std::min(n - 1, app.pickerCursor + kPickRows);
        if (repeat & KEY_DLEFT) app.pickerCursor = std::max(0, app.pickerCursor - kPickRows);
        if (app.picker == 4 && (down & KEY_Y) && app.pickerCursor < n) {  // the queue: Y takes one out
            s_queue.erase(s_queue.begin() + app.pickerCursor);
            if (s_queue.empty()) app.picker = 0;
            else app.pickerCursor = std::min(app.pickerCursor, (int)s_queue.size() - 1);
            showToast(app, s_queue.empty() ? "The queue is empty" : "Taken out of the queue");
            return;
        }
        if (down & KEY_A) {
            pickerChoose(app);
            return;
        }
        if (down & KEY_TOUCH) {
            touchPosition t;
            applog::readTouch(t);
            float top;
            int visible;
            pickerGeom(app, top, visible);
            int k = (int)((t.py - top - 4) / kPickRow);
            if (t.px >= kPickX && t.px < kPickX + kPickW && t.py >= top + 4 && k >= 0 && k < visible) {
                app.pickerCursor = app.pickerTop + k;
                pickerChoose(app);
            } else {
                app.picker = 0;  // tap outside closes it
            }
        }
        return;
    }
    if (lr && (down & KEY_DUP) && !ytNowId(app).empty()) {  // L+R+Up on a YouTube video: what's next (the sheet)
        app.shoulderCombo = true;
        panelOpen(app, kPanelUp);
        return;
    }
    if (lr && (down & KEY_DUP) && s_optEpisodes) {  // L+R+Up: the episodes (seasons: L/R in the list)
        app.shoulderCombo = true;
        if (!app.optionsOpen) toggleOptions(app);
        openPicker(app, 3);
        return;
    }
    if (lr && (down & KEY_DRIGHT) && s_optEpisodes && hasNextEpisode(app)) {  // L+R+Right: the next episode now
        app.shoulderCombo = true;
        playEpisodeAt(app, nextEpisodeIndex(app));
        return;
    }
    if (down & KEY_SELECT) {
        toggleOptions(app);
        return;
    }
    if (app.optionsOpen) {
        std::vector<Opt> rows = optionRows();
        if (down & KEY_B) {
            toggleOptions(app);
            return;
        }
        if (repeat & (KEY_DDOWN | KEY_DUP)) s_optFree = false;  // (the list follows the highlight again)
        if (repeat & KEY_DDOWN) app.optionsCursor = (app.optionsCursor + 1) % rows.size();
        if (repeat & KEY_DUP) app.optionsCursor = (app.optionsCursor + rows.size() - 1) % rows.size();
        if (app.optionsCursor >= rows.size()) app.optionsCursor = 0;
        int dir = (repeat & KEY_DLEFT) ? -1 : (repeat & KEY_DRIGHT) || (down & KEY_A) ? 1 : 0;
        // a stick set to scroll (Settings > Navigation): the list moves, faster the further it's pushed
        {
            circlePosition a, b;
            readCircle(a);
            readCstick(b);
            const int sy = abs(b.dy) > abs(a.dy) ? b.dy : a.dy;
            if (abs(sy) > 24) {
                const float v = (sy - (sy > 0 ? 24 : -24)) / 132.0f;
                s_optScrollF -= v * fabsf(v) * 0.45f;
                s_optFree = true;
            }
        }
        // touch: a drag scrolls the list; a tap (no drag) picks and changes a row, as before
        static bool touchOn = false, touchMoved = false;
        static float touchX = 0, touchY = 0, touchStart = 0;
        if (down & KEY_TOUCH) {
            touchPosition t;
            applog::readTouch(t);
            touchOn = true, touchMoved = false, touchX = t.px, touchY = t.py, touchStart = s_optScrollF;
        } else if (touchOn && (held & KEY_TOUCH)) {
            touchPosition t;
            applog::readTouch(t);
            const float dy = t.py - touchY;
            if (fabsf(dy) > 6) touchMoved = true;
            if (touchMoved) {
                s_optScrollF = touchStart - dy / kOptRow;
                s_optFree = true;
            }
        } else if (touchOn) {  // let go
            touchOn = false;
            int row = (int)((touchY - kOptTop + 1) / kOptRow);
            if (row >= optVisible()) row = -1;  // (the help below the rows)
            if (row >= 0) row += (int)s_optFirst;
            if (!touchMoved && touchY >= kOptTop - 1 && row >= 0 && row < (int)rows.size()) {
                app.optionsCursor = row;
                dir = touchX < 60 ? -1 : 1;  // left edge steps back
            }
        }
        if (dir) changeOption(app, rows[app.optionsCursor], dir);
        if ((down & KEY_START) && !partyLocked(app)) s_player.togglePause();
        // L/R still jump while the page is open.
        double step = partyLocked(app) ? 0 : (repeat & KEY_L) ? -60 : (repeat & KEY_R) ? 60 : 0;
        if (step != 0) {
            s_player.seek(s_player.position() + step);
            showToast(app, (step > 0 ? "+" : "") + std::to_string((int)step) + " s  -> " + clockText(s_player.position()));
        }
        return;
    }
    // The bottom screen's sheets (a swipe opens one; they take the keys they use) and its controls.
    if (!s_ytShorts && !partyOn()) {
        if (playerPanelShown()) playerPanelInput(app, down, held, repeat);
        else playerHomeTouch(app, down, held, s_ytChat.videoId.empty());
    }
    if ((down & KEY_B) && partyOn() && (s_chatFull || s_chatBlack)) {  // (the party's chat: B closes it, not the video)
        s_chatFull = s_chatBlack = false;
        return;
    }
    if ((down & KEY_B) && !(s_playingYoutube && s_ytShorts && shortsCommentsShown())) {  // (a Short's comments: B closes them)
        stopPlayback(app, "");
        return;
    }
    if (s_playingYoutube && s_ytShorts) {  // Shorts: controls of their own (Up/Down the next / the one before)
        shortsInput(app, down, held, repeat);
        ytShortTitles(app);
        return;
    }
    if (partyGateWaiting() && (down & (KEY_A | KEY_START))) s_pty_openGate();  // (the host starts before everyone has loaded)
    if (const int pr = skipPrompt(app)) {  // Skip intro / Next episode / Up next: R (not with L: a combo)
        if ((down & (KEY_A | KEY_START)) && pr == 2 && nextCountdownLeft(app) > 0) {  // A: stay (the countdown stops)
            s_nextCd.stopped = true;
            showToast(app, "Next episode: not by itself this time (R: now)");
            return;
        }
        nextCountdownTick(app, pr);
        if (!inPlayer(app) || !skipPrompt(app)) return;  // (it ran out: the next episode is starting)
        if ((down & KEY_R) && !(held & KEY_L)) {
            app.shoulderCombo = true;  // (no minute's jump when it's let go)
            skipAct(app, pr);
            return;
        }
    } else {
        nextCountdownTick(app, 0);
    }
    const bool hostRules = partyLocked(app);  // a watch party guest: the host plays, pauses and seeks
    if (hostRules && (down & (KEY_A | KEY_START | KEY_DLEFT | KEY_DRIGHT)))
        showToast(app, "The party's host controls play, pause and seeking");
    if ((down & (KEY_A | KEY_START)) && !hostRules) {
        s_player.togglePause();
        app.osdUntil = osGetTime() + 3000;
    }
    double step = seekStep(app, down, held, repeat, up, lr);
    if (hostRules) step = 0;
    if (lr && (down & KEY_DLEFT) && !hostRules) {
        s_player.seek(0);
        showToast(app, "From the start");
    } else if (step != 0) {
        s_player.seek(s_player.position() + step);
        showToast(app, (step > 0 ? "+" : "") + std::to_string((int)step) + " s  -> " + clockText(s_player.position()));
        app.osdUntil = osGetTime() + 3000;
    }
    if (repeat & (KEY_DUP | KEY_DDOWN)) {
        s_player.setVolume(s_player.volume() + ((repeat & KEY_DUP) ? 0.1f : -0.1f));
        app.settings.volume = s_player.volume();
        app.settingsDirty = true;
        showToast(app, "Volume " + std::to_string((int)lround(s_player.volume() * 100)) + "%");
    }
    if (down & KEY_Y) toggleSubtitles(app);
    if (down & KEY_X) {
        if (partyOn() && !app.bottomOff) {  // a party: black with the chat on it (lit)
            s_chatBlack = !s_chatBlack;
        } else {
            app.bottomOff = !app.bottomOff;
            if (app.bottomOff) GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
            else GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        }
    }
    if ((down & KEY_TOUCH) && partyOn() && s_chatBlack) down &= ~KEY_TOUCH;  // (black: taps do nothing, as when off)
    if (down & KEY_TOUCH) {
        touchPosition t;
        applog::readTouch(t);
        if (const int pr = skipPrompt(app); pr && t.py >= kSkipBtnY && t.py < kSkipBtnY + kSkipBtnH) {
            skipAct(app, pr);  // (its button on the bottom screen)
            return;
        }
        if (partyTouch(app, t.px, t.py)) return;  // (a reaction, the chat)
        if (ytChatTouch(app, t.px, t.py)) return;  // (a YouTube live's chat)
        if (t.py >= 40 && t.py <= 92 && s_player.duration() > 0 && !hostRules) app.seekDrag = true;
    }
    if (app.seekDrag) {
        if (held & KEY_TOUCH) {
            touchPosition t;
            applog::readTouch(t);
            double frac = std::max(0.0, std::min(1.0, (t.px - kSeekX) / (double)kSeekW));
            app.seekTo = frac * s_player.duration();
        } else {  // lifted: now jump
            app.seekDrag = false;
            s_player.seek(app.seekTo);
            showToast(app, "-> " + clockText(app.seekTo));
            app.osdUntil = osGetTime() + 3000;
        }
    }
}

// ---- list actions ----

static void openItem(App& app, const MetaItem& item) {
    app.current = item;
    openEpisodes(app, item.resumeVideoId);  // the title page, at the episode being watched
}

static void openList(App& app, ItemsSource src, const std::string& title, std::vector<MetaItem> items) {
    app.items = std::move(items);
    app.itemsSource = src;
    app.itemsTitle = title;
    app.moreAvailable = false;
    app.itemRef = 0;
    showItems(app);
}

static void activate(App& app) {
    Screen& s = app.screen;
    if (s.rows.empty()) return;
    int ref = s.ref();
    switch (app.view) {
        case View::SignIn: {
            if (ref == 1) {
                app.authKey.clear();
                loadAddons(app);
                return;
            }
            askText("Stremio email", 120, "", [=](App& app, const std::string& email) {
                std::string password;
                if (!keyboard("Stremio password", true, password)) return;
                struct R { std::string key, err; bool ok = false; };
                R* r = new R();
                runJob("Signing in",
                    [r, email, password] { r->ok = login(email, password, r->key, r->err); },
                    [r, &app](bool canceled) {
                        if (!canceled) {
                            if (!r->ok) {
                                app.status = "Sign-in failed: " + r->err;
                            } else {
                                app.authKey = r->key;
                                storage::saveAuthKey(r->key);
                                loadAddons(app);
                            }
                        }
                        delete r;
                    });
                return;
            });
            return;
        }
        case View::Home: {
            app.cursorHome = s.cursor;
            auto row = app.homeRows[ref];
            switch (row.first) {
                case HomeRow::ContinueWatching: {
                    std::vector<MetaItem> list;
                    for (const storage::HistoryEntry& h : storage::loadHistory()) {
                        MetaItem m;
                        m.id = h.metaId;
                        m.type = h.type;
                        if (hiddenAdultTitle(app.addons, m)) continue;  // (Show NSFW content off)
                        m.name = h.label.empty() || h.label == h.name ? h.name : h.name + " - " + h.label;
                        m.description = h.label;
                        m.resumeVideoId = h.videoId;
                        m.resumeSeconds = (h.duration > 0 && h.position > h.duration - 60) ? 0 : h.position;
                        list.push_back(m);
                    }
                    openList(app, ItemsSource::History, "Continue watching", std::move(list));
                    return;
                }
                case HomeRow::Library: {
                    struct R { std::vector<MetaItem> items; bool ok = false; std::string err; };
                    R* r = new R();
                    std::string key = app.authKey;
                    runJob("Loading your library",
                        [r, key] { r->ok = fetchLibrary(key, r->items, r->err); },
                        [r, &app](bool canceled) {
                            if (!canceled) {
                                if (r->ok) {
                                    app.status.clear();
                                    openList(app, ItemsSource::Library, "Library", std::move(r->items));
                                } else {
                                    app.status = "Library failed: " + r->err;
                                }
                            }
                            delete r;
                        });
                    return;
                }
                case HomeRow::Search: {
                    askText("Search movies and series", 80, "", [=](App& app, const std::string& q) {
                        struct R { std::vector<MetaItem> items; bool ok = false; std::string err; };
                        R* r = new R();
                        auto addons = app.addons.shared();  // (the list may be replaced meanwhile)
                        runJob("Searching for \"" + clip(q, 24) + "\"",
                            [r, addons, q] { r->ok = search(*addons, q, r->items, r->err); },
                            [r, &app, q](bool canceled) {
                                if (!canceled) {
                                    if (r->ok) {
                                        app.status = r->items.empty() ? "No results." : "";
                                        openList(app, ItemsSource::Search, "Search: " + q, std::move(r->items));
                                    } else {
                                        app.status = "Search failed: " + r->err;
                                    }
                                }
                                delete r;
                            });
                        return;
                    });
                    return;
                }
                case HomeRow::Catalog:
                    app.catalogIndex = row.second;
                    app.genre.clear();
                    if (app.catalogs[row.second].genreRequired) showGenres(app);
                    else loadCatalog(app, false);
                    return;
                case HomeRow::Settings:
                    app.screen.title.clear();
                    showSettings(app);
                    return;
                case HomeRow::Tests:
                    return;
            }
            return;
        }
        case View::Genres:
            app.genre = ref == -100 ? "" : app.catalogs[app.catalogIndex].genres[ref];
            loadCatalog(app, false);
            return;
        case View::Items:
            if (ref == kRowMore) {
                loadCatalog(app, true);
                showItems(app);
            } else if (ref >= 0) {
                app.itemRef = ref;
                openItem(app, app.items[ref]);
            }
            return;
        case View::Episodes:
            if (ref >= 0) {
                app.episodeRef = ref;
                openStreams(app, app.episodes[ref].id, episodeLabel(app.episodes[ref]));
            }
            return;
        case View::Streams:
            if (ref == kRowFilter) openSourceFilters(app);
            if (ref == kRowSuggest) partySuggestCurrent(app);
            if (ref >= 0) {
                app.cursorStreams = s.cursor;
                startPlayback(app, app.streams.accepted[ref]);
            }
            return;
        case View::Settings:
        case View::Playing:
        case View::YouTube:  // (ytActivate)
            return;
    }
}

static void cycleLang(std::string& lang, int dir) {
    const int n = sizeof kSubLangs / sizeof kSubLangs[0];
    int cur = 0;
    for (int i = 0; i < n; ++i)
        if (lang == kSubLangs[i]) cur = i;
    lang = kSubLangs[(cur + dir + n) % n];
}

// ---- Settings > Addons: what's installed, sync with the account or not, adding (by link, from Stremio's lists or
// from stremio-addons.net) and removing ----

// Synced (signed in, "Keep in sync" on): the account's list; a change is made on the account (read fresh, changed,
// written, read back to check). Otherwise the 3DS's own list (console_addons.json), a copy of the account's or
// the default list to start with, changed only here.
static const char* const kConsoleAddonsFile = kConsoleAddonsPath;

static bool localAddons(const App& app) { return !app.settings.addonSync || app.authKey.empty(); }

static std::string accountTag(const std::string& authKey) {
    return "account:" + std::to_string(std::hash<std::string>()(authKey));
}

enum class BrowseSource { Official, Community, Web };
static std::vector<BrowseItem> s_browse;
static BrowseSource s_browseSource = BrowseSource::Official;
static std::string s_webQuery;
static std::string s_webCategory;  // the internet list's category ("" = all; "nsfw" = the site's adult addons)
static std::vector<std::string> s_categories;  // the category page's list (the site's, + NSFW when shown)
static bool s_browseFromCategories = false;  // the list was opened from the category page (B goes back there)
static int s_webPage = 0;
static bool s_webMore = false;
static int s_removeAsked = -1;  // the installed addon whose removal waits for a second A
static u64 s_removeAskedAt = 0;
static size_t s_addonsCursor = 0;

static const int kRowSync = 40, kRowAddLink = 41, kRowOfficial = 42, kRowCommunity = 43, kRowWebSearch = 44,
                 kRowWebPopular = 45, kRowAdult = 46, kRowWebCategories = 47, kRowCategorySearch = 48, kRowInstalled = 1000, kRowBrowse = 2000,
                 kRowBrowseMore = 2999, kRowCategory = 3000;

// What an addon is for, from its own manifest (no list kept by hand): what it provides ("resources", "catalogs")
// and its hints ("behaviorHints": p2p = torrents, adult). Each request already goes only to the addons that
// provide it (Addon::provides): sources to stream addons, details to meta ones, subtitles to subtitle ones.
enum AddonRole : unsigned { kRoleSources = 1, kRoleCatalogs = 2, kRoleSubtitles = 4, kRoleInfo = 8, kRoleAddons = 16 };
static unsigned addonRoles(const Json& manifest) {
    unsigned r = manifest["catalogs"].size() ? kRoleCatalogs : 0;
    const Json& res = manifest["resources"];
    for (size_t i = 0; i < res.size(); ++i) {
        const std::string n = res[i].isString() ? res[i].str() : res[i]["name"].str();
        if (n == "stream") r |= kRoleSources;
        else if (n == "subtitles") r |= kRoleSubtitles;
        else if (n == "meta") r |= kRoleInfo;
        else if (n == "addon_catalog") r |= kRoleAddons;
    }
    if (manifest["addonCatalogs"].size()) r |= kRoleAddons;
    return r;
}
// The group it's listed under in Settings > Addons: what it's mainly for (sources first: most addons are those).
static int addonGroup(unsigned roles) {
    if (roles & kRoleSources) return 0;
    if (roles & kRoleCatalogs) return 1;
    if (roles & kRoleSubtitles) return 2;
    if (roles & kRoleInfo) return 3;
    return 4;
}
static const char* const kAddonGroupNames[5] = {"Sources (what plays)", "Catalogs (lists of titles)", "Subtitles",
                                                 "Title info", "Other (nothing this app uses)"};

static std::string addonKinds(const Json& manifest) {
    std::vector<std::string> kinds;
    if (manifest["catalogs"].size()) kinds.push_back(std::to_string(manifest["catalogs"].size()) + (manifest["catalogs"].size() == 1 ? " catalog" : " catalogs"));
    const Json& res = manifest["resources"];
    for (size_t i = 0; i < res.size(); ++i) {
        std::string n = res[i].isString() ? res[i].str() : res[i]["name"].str();
        if (n == "stream") kinds.push_back("sources");
        else if (n == "subtitles") kinds.push_back("subtitles");
        else if (n == "meta" && !manifest["catalogs"].size()) kinds.push_back("title info");
    }
    const Json& hints = manifest["behaviorHints"];
    if (hints["p2p"].boolean(false)) kinds.push_back("torrents");
    if (hints["adult"].boolean(false)) kinds.push_back("adult");
    std::string out;
    for (size_t i = 0; i < kinds.size(); ++i) out += (i ? ", " : "") + kinds[i];
    return out.empty() ? "nothing this app uses" : out;
}

static bool addonInstalled(const App& app, const std::string& url, const Json& manifest) {
    const std::string id = manifest["id"].str();
    for (const Addon& a : app.addons)
        if ((!url.empty() && a.transportUrl == url) || (!id.empty() && a.manifest["id"].str() == id)) return true;
    return false;
}

static std::function<void(App&)> s_afterAddons;  // once the next change has gone through (e.g. its subtitles)
// Changes the addon list (edit runs on the job's thread: it may use the network; it returns false, with msg,
// when there's nothing to do). msg is shown either way.
static void changeAddons(App& app, const std::string& label, std::function<bool(std::vector<Addon>&, std::string&)> edit) {
    if (s_addonJob) {
        app.status = "Still updating your addons, try again in a moment.";
        showSettings(app);
        return;
    }
    struct R { std::vector<Addon> list; bool ok = false; std::string msg; };
    R* r = new R();
    const bool local = localAddons(app);
    const std::string key = app.authKey;
    const AddonsPtr current = app.addons.shared();
    auto work = [r, local, key, current, edit] {
        std::vector<Addon> before = *current;
        if (!local && !fetchAccountAddons(key, before, r->msg)) {
            r->msg = "Couldn't read your account's addons: " + r->msg;
            return;
        }
        r->list = before;
        if (!edit(r->list, r->msg)) return;
        std::string err;
        if (!local && !setAccountAddons(key, r->list, before, err)) {
            r->msg = "Couldn't change your account's addons: " + err;
            return;
        }
        r->ok = true;
    };
    auto finish = [r, &app, local, key](bool canceled) {
        if (!canceled) {
            if (r->ok) {
                if (local) storage::writeFile(kConsoleAddonsFile, addonsToJson(r->list));
                else if (key == app.authKey) storage::writeFile(kAddonsFile, accountTag(key) + "\n" + addonsToJson(r->list));
                applyAddons(app, r->list);
                app.board.clear();  // the home screen's rows are made again with the new catalogs
                app.boardRow = 0;
                applog::log("addons: %s (%s list, %d addons)", r->msg.c_str(), local ? "3DS" : "account", (int)r->list.size());
                if (s_afterAddons) s_afterAddons(app);
            }
            s_afterAddons = nullptr;
            app.status = r->msg;
            if (app.view == View::Settings) showSettings(app);
        }
        delete r;
    };
    if (!runJob(label, work, finish)) delete r;
}

static std::function<bool(std::vector<Addon>&, std::string&)> installEdit(const Addon& a) {
    return [a](std::vector<Addon>& list, std::string& msg) {
        for (const Addon& x : list)
            if (x.transportUrl == a.transportUrl) {
                msg = a.name + " is already installed.";
                return false;
            }
        list.push_back(a);
        msg = "Added " + a.name + ": " + addonKinds(a.manifest) + ".";
        return true;
    };
}

// Installs from a link, or (slug) from its stremio-addons.net page; the manifest is fetched fresh either way.
static void installAddon(App& app, const std::string& link, const std::string& slug, const std::string& name) {
    changeAddons(app, "Adding " + (name.empty() ? std::string("the addon") : name),
                 [link, slug](std::vector<Addon>& list, std::string& msg) {
                     std::string url = link, err;
                     if (url.empty() && !webAddonLink(slug, url, err)) {
                         msg = "Couldn't add it: " + err;
                         return false;
                     }
                     Addon a;
                     if (!fetchAddonByLink(url, a, err)) {
                         msg = "Couldn't add it: " + err;
                         return false;
                     }
                     if (needsSetup(a.manifest)) {
                         msg = a.name + " needs setting up on its website first; then add the link it gives you with Add by link.";
                         return false;
                     }
                     return installEdit(a)(list, msg);
                 });
}

// Subtitle addons for a language, for the video playing: Stremio's lists (official, community) and stremio-addons.net,
// those whose manifest says they give subtitles for this kind of video and id, not added yet; the ones naming the
// language first, then the ones for every language (e.g. OpenSubtitles).
static void subFindStart(App& app, const std::string& lang) {
    if (s_subJob) {
        showToast(app, "Still getting subtitles, try again in a moment");
        return;
    }
    int k = 0;
    for (int i = 1; i < kSubLangCount; ++i)
        if (lang == kSubLangs[i]) k = i;
    s_subFind = SubFind();
    s_subFind.lang = lang, s_subFind.videoId = app.videoId, s_subFind.busy = true;
    struct R { std::vector<BrowseItem> found; std::string err; };
    R* r = new R();
    const std::string type = app.current.type, videoId = app.videoId, name = kSubLangNames[k];
    std::vector<std::string> have;
    for (const Addon& a : app.addons) have.push_back(a.manifest["id"].str(a.transportUrl));
    applog::log("subtitles: looking for addons with %s for %s", name.c_str(), videoId.c_str());
    auto work = [r, type, videoId, name, lang, have] {
        std::vector<std::pair<int, BrowseItem>> scored;
        auto low = [](std::string s) {
            for (char& c : s) c = (char)tolower((unsigned char)c);
            return s;
        };
        const std::string lname = low(name.substr(0, name.find(' ')));
        auto consider = [&](const BrowseItem& b) {
            Addon a;
            a.manifest = b.manifest;
            if (!a.provides("subtitles", type, videoId)) return;
            const std::string id = b.manifest["id"].str();
            for (const std::string& h : have)
                if (!id.empty() && h == id) return;
            for (auto& s : scored)
                if (s.second.manifest["id"].str() == id && !id.empty()) return;
            const std::string text = low(b.manifest["name"].str() + " " + b.manifest["description"].str());
            const int score = text.find(lname) != std::string::npos || text.find(" " + lang + " ") != std::string::npos ? 2 : 1;
            scored.push_back({score, b});
        };
        std::string err;
        for (const char* list : {kOfficialAddons, kCommunityAddons}) {
            std::vector<Addon> got;
            if (fetchAddonList(list, got, err))
                for (Addon& a : got) consider({a.name, a.transportUrl, "", a.manifest});
            else r->err = err;
        }
        for (const std::string& q : {name + " subtitles", std::string("subtitles")}) {
            std::vector<WebAddon> web;
            if (searchWebAddons(q, 1, false, web, err))  // (subtitle addons: never the adult ones)
                for (WebAddon& w : web) consider({w.manifest["name"].str(w.slug), "", w.slug, w.manifest});
        }
        std::stable_sort(scored.begin(), scored.end(), [](const std::pair<int, BrowseItem>& x, const std::pair<int, BrowseItem>& y) {
            return x.first > y.first;
        });
        for (auto& s : scored) r->found.push_back(s.second);
        if (!r->found.empty()) r->err.clear();
    };
    auto finish = [r, &app, lang, videoId, name](bool canceled) {
        if (s_subFind.lang == lang && s_subFind.videoId == videoId) {
            s_subFind.busy = false, s_subFind.done = !canceled;
            s_subFind.found = std::move(r->found);
            s_subFind.err = r->err;
            applog::log("subtitles: %d addons found for %s", (int)s_subFind.found.size(), name.c_str());
            if (app.picker == 2) {  // the list is open: the first addon found under the language
                std::vector<SubRow> rows = subRows(app);
                for (size_t i = 0; i < rows.size(); ++i)
                    if (rows[i].kind == 1 && rows[i].lang == lang) app.pickerCursor = (int)i + (s_subFind.found.empty() ? 0 : 1);
            } else if (!canceled) {
                showToast(app, s_subFind.found.empty() ? "No subtitle addon found for " + name
                                                       : std::to_string(s_subFind.found.size()) + " addons have " + name +
                                                             " subtitles: Subtitles in the options to add one");
            }
        }
        delete r;
    };
    if (!startJob(s_subJob, "Subtitle addons", work, finish)) {
        s_subFind.busy = false;
        delete r;
    }
}

// Adds an addon found for a language, then asks it (and the others) for this video's subtitles again: that
// language is switched on when it comes.
static void subFindInstall(App& app, size_t i) {
    if (i >= s_subFind.found.size()) return;
    const BrowseItem b = s_subFind.found[i];
    const std::string lang = s_subFind.lang, videoId = s_subFind.videoId;
    s_afterAddons = [lang, videoId](App& a) {
        if (a.view != View::Playing || a.videoId != videoId) return;
        a.subIndex = -1, a.embeddedSub = -1;
        fetchPlaybackSubtitles(a, a.addons.shared(), a.current.type, videoId, lang);
        showToast(a, "Getting its subtitles...");
    };
    installAddon(app, b.url, b.slug, b.name);
}

static void showAddonsPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    if (s.title == "Addons") s_addonsCursor = s.cursor;
    s = Screen();
    s.title = "Addons";
    if (app.authKey.empty()) {
        s.add("Not signed in: addons are kept on this 3DS", "Sign in (Settings) to use your Stremio account's addons.", kRowInfo);
    } else {
        s.add(std::string("Keep in sync with your Stremio account: ") + (app.settings.addonSync ? "On" : "Off"),
              "On: this list is your account's; adding or removing here changes your account (and your other devices). "
              "Off: the 3DS keeps a list of its own, starting as a copy of your account's; changes here stay on this 3DS. "
              "Turning it on again shows your account's list (the 3DS's own changes are dropped).",
              kRowSync);
    }
    s.add("Add by link",
          "Type a Stremio addon's link: its manifest.json address, as the addon's website gives it (stremio:// links, "
          "and the address without https:// or /manifest.json, work too). For addons set up on their website, "
          "this is how they're added.",
          kRowAddLink);
    s.add("Browse official addons", "Stremio's own addons.", kRowOfficial);
    s.add("Browse community addons", "The addons Stremio lists from the community (about 135).", kRowCommunity);
    s.add("Search addons on the internet",
          "Searches stremio-addons.net, a directory of 500+ Stremio addons, most of them not in Stremio's own lists.",
          kRowWebSearch);
    s.add("Search addons by category",
          "stremio-addons.net's categories (anime, subtitles, live TV...): pick one to see its addons, then search within it. "
          "An addon can be in several categories and shows up in each.",
          kRowWebCategories);
    s.add("Popular addons on the internet", "stremio-addons.net's addons, most popular first.", kRowWebPopular);
    s.add(std::string("Show NSFW content: ") + (app.settings.showAdult ? "On" : "Off"),
          "Off (as in Stremio): adult addons are left out of the lists above. On: stremio-addons.net's adult addons are "
          "listed too, marked \"adult\", and \"NSFW (18+)\" is one of the categories. (Stremio's own official and "
          "community lists have none.)",
          kRowAdult);
    s.add("Installed (" + std::to_string(app.addons.size()) + (localAddons(app) ? ", on this 3DS):" : ", your account's):"),
          "", kRowInfo);
    // grouped by what each is for (its manifest says), each group in the list's own order
    for (int g = 0; g < 5; ++g) {
    std::vector<size_t> inGroup;
    for (size_t i = 0; i < app.addons.size(); ++i)
        if (addonGroup(addonRoles(app.addons[i].manifest)) == g) inGroup.push_back(i);
    std::stable_sort(inGroup.begin(), inGroup.end(),
                     [&](size_t x, size_t y) { return lowerStr(app.addons[x].name) < lowerStr(app.addons[y].name); });
    for (size_t n = 0; n < inGroup.size(); ++n) {
        const size_t i = inGroup[n];
        const Addon& a = app.addons[i];
        const unsigned roles = addonRoles(a.manifest);
        if (n == 0) s.add(std::string("  ") + kAddonGroupNames[g] + ":", "", kRowInfo);
        std::string also;  // its other roles
        if (g != 1 && (roles & kRoleCatalogs)) also += ", catalogs";
        if (g != 2 && (roles & kRoleSubtitles)) also += ", subtitles";
        if (g == 0 && (roles & kRoleInfo) && !(roles & kRoleCatalogs)) also += ", title info";
        if (adultHidden() && adultAddon(a)) {  // (Show NSFW content off: not even its name; it can still be removed)
            s.add("   An NSFW addon (hidden)", "Show NSFW content is off: this addon gives nothing and isn't shown.\n\n"
                  "Press A twice to remove it.", kRowInstalled + (int)i);
            continue;
        }
        s.add("   " + a.name + (also.empty() ? "" : "  (also" + also.substr(1) + ")") + (a.isProtected() ? "  (Stremio's own)" : ""),
              a.name + " " + a.manifest["version"].str() + "\n" + addonKinds(a.manifest) + "\n" +
                  a.manifest["description"].str() + "\n" + a.transportUrl +
                  (a.isProtected() ? "\n\nOne of Stremio's own: it can't be removed." : "\n\nPress A twice to remove it."),
              kRowInstalled + (int)i);
    }
    }
    s.cursor = std::min(s_addonsCursor, s.rows.size() - 1);
    s.hint = "[A] choose  [B] back";
}

// An addon found in a list (its manifest; the site's slug as a name when it has none) is adult.
static bool adultManifest(const Json& manifest, const std::string& slug) {
    Addon a;
    a.manifest = manifest;
    a.name = manifest["name"].str(slug) + " " + slug;
    return adultAddon(a);
}

// A category as shown ("tv shows" -> "TV shows", "nsfw" -> "NSFW (18+)")
static std::string categoryName(const std::string& c) {
    if (c == "nsfw") return "NSFW (18+)";
    if (c == "tv shows") return "TV shows";
    if (c == "live tv") return "Live TV";
    if (c == "http streams") return "HTTP streams";
    std::string n = c;
    if (!n.empty()) n[0] = (char)toupper((unsigned char)n[0]);
    return n;
}

static void showCategoriesPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title == "Addon categories" ? s.cursor : 0;
    s = Screen();
    s.title = "Addon categories";
    for (size_t i = 0; i < s_categories.size(); ++i)
        s.add(categoryName(s_categories[i]),
              s_categories[i] == "nsfw" ? "stremio-addons.net's adult addons (Show NSFW content is on)."
                                        : "stremio-addons.net's " + categoryName(s_categories[i]) + " addons, most popular first. "
                                          "Then: Search in " + categoryName(s_categories[i]) + " at the top.",
              kRowCategory + (int)i);
    if (s.rows.empty()) s.add("Nothing found.", "", kRowInfo);
    s.cursor = std::min(cursor, s.rows.size() - 1);
    s.hint = "[A] open  [B] back";
}

// Loads the category list (from the site, once a run) and shows it
static void loadCategories(App& app) {
    struct R { std::vector<std::string> list; };
    R* r = new R();
    auto work = [r] { r->list = webAddonCategories(); };
    auto finish = [r, &app](bool canceled) {
        if (!canceled && app.view == View::Settings) {
            s_categories = std::move(r->list);
            if (app.settings.showAdult) s_categories.push_back("nsfw");  // (the site lists it only with its adult toggle on)
            s_settingsPage = SettingsPage::Categories;
            app.status.clear();
            showSettings(app);
        }
        delete r;
    };
    if (!runJob("Looking on stremio-addons.net", work, finish)) delete r;
}

static void showBrowsePage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    std::string title = s_browseSource == BrowseSource::Official    ? "Official addons"
                        : s_browseSource == BrowseSource::Community ? "Community addons"
                        : !s_webCategory.empty()                    ? categoryName(s_webCategory) + (s_webQuery.empty() ? "" : ": " + s_webQuery)
                        : s_webQuery.empty()                        ? "Addons on the internet"
                                                                    : "Addons: " + s_webQuery;
    size_t cursor = s.title == title ? s.cursor : 0;
    s = Screen();
    s.title = title;
    if (s_browseSource == BrowseSource::Web && !s_webCategory.empty())
        s.add("Search in " + categoryName(s_webCategory), "Search this category's addons by name or what they do.", kRowCategorySearch);
    for (size_t i = 0; i < s_browse.size(); ++i) {
        const BrowseItem& b = s_browse[i];
        const bool have = addonInstalled(app, b.url, b.manifest), setup = needsSetup(b.manifest);
        std::string where = b.slug.empty() ? "" : "\nFrom stremio-addons.net/addons/" + b.slug;
        std::string base = b.url.size() > 14 ? b.url.substr(0, b.url.size() - 14) : b.url;  // without /manifest.json
        s.add(b.name + (have ? "  (installed)" : ""),
              b.name + " " + b.manifest["version"].str() + "\n" + addonKinds(b.manifest) + "\n" + b.manifest["description"].str() + where +
                  (setup ? "\n\nNeeds setting up on its website first" + (b.slug.empty() ? " (" + base + "/configure)" : std::string()) +
                               "; then add the link it gives you with Add by link."
                         : have ? "\n\nInstalled." : "\n\nPress A to add it."),
              kRowBrowse + (int)i);
        s.off.back() = setup;
    }
    if (s_browseSource == BrowseSource::Web && s_webMore) s.add("More...", "The next 10.", kRowBrowseMore);
    if (s.rows.empty()) s.add("Nothing found.", "", kRowInfo);
    s.cursor = std::min(cursor, s.rows.size() - 1);
    s.hint = "[A] add  [B] back";
}

// Loads a list to browse (append: the next page of the internet search).
static void loadBrowse(App& app, BrowseSource src, bool append) {
    struct R { std::vector<BrowseItem> items; bool ok = false, more = false; std::string err; };
    R* r = new R();
    const std::string query = s_webQuery;
    const int page = append ? s_webPage + 1 : 1;
    const bool adult = app.settings.showAdult;
    const std::string category = s_webCategory == "nsfw" && !adult ? std::string() : s_webCategory;
    auto work = [r, src, query, page, adult, category] {
        if (src == BrowseSource::Web) {
            std::vector<WebAddon> found;
            r->ok = searchWebAddons(query, page, adult, found, r->err, category);
            for (WebAddon& w : found)
                if (adult || !adultManifest(w.manifest, w.slug)) r->items.push_back({w.manifest["name"].str(w.slug), "", w.slug, w.manifest});
            r->more = found.size() >= 10;
        } else {
            std::vector<Addon> list;
            r->ok = fetchAddonList(src == BrowseSource::Official ? kOfficialAddons : kCommunityAddons, list, r->err);
            for (Addon& a : list)
                if (adult || !adultAddon(a)) r->items.push_back({a.name, a.transportUrl, "", a.manifest});
        }
    };
    auto finish = [r, &app, src, append, page](bool canceled) {
        if (!canceled && app.view == View::Settings) {
            if (!r->ok) {
                app.status = "Couldn't load the addons: " + r->err;
            } else {
                if (!append) s_browse.clear();
                for (BrowseItem& b : r->items) s_browse.push_back(std::move(b));
                s_browseSource = src;
                s_webPage = page;
                s_webMore = r->more;
                s_settingsPage = SettingsPage::Browse;
                app.status.clear();
            }
            showSettings(app);
        }
        delete r;
    };
    if (!runJob(src == BrowseSource::Web ? "Looking on stremio-addons.net" : "Loading Stremio's addon list", work, finish)) delete r;
}

static void toggleAddonSync(App& app) {
    if (s_addonJob) {
        app.status = "Still updating your addons, try again in a moment.";
        showSettings(app);
        return;
    }
    if (app.settings.addonSync) {  // to the 3DS's own list: a copy of the account's to start with
        app.settings.addonSync = false;
        storage::saveSettings(app.settings);
        storage::writeFile(kConsoleAddonsFile, addonsToJson(app.addons));
        app.status = "Addons are now kept on this 3DS (a copy of your account's): changes here stay here.";
        showSettings(app);
        return;
    }
    struct R { std::vector<Addon> list; bool ok = false; std::string err; };
    R* r = new R();
    const std::string key = app.authKey;
    auto work = [r, key] { r->ok = fetchAccountAddons(key, r->list, r->err); };
    auto finish = [r, &app, key](bool canceled) {
        if (!canceled) {
            if (r->ok && key == app.authKey) {
                app.settings.addonSync = true;
                storage::saveSettings(app.settings);
                storage::writeFile(kAddonsFile, accountTag(key) + "\n" + addonsToJson(r->list));
                applyAddons(app, r->list);
                app.board.clear();
                app.boardRow = 0;
                app.status = "In sync: these are your account's addons; changes here go to your account.";
            } else {
                app.status = "Couldn't read your account's addons: " + r->err;
            }
            if (app.view == View::Settings) showSettings(app);
        }
        delete r;
    };
    if (!runJob("Reading your account's addons", work, finish)) delete r;
}

static void addonsInput(App& app, u32 down) {
    const int ref = app.screen.ref();
    if (ref == kRowSync && (down & (KEY_A | KEY_DLEFT | KEY_DRIGHT))) {
        toggleAddonSync(app);
        return;
    }
    if (ref == kRowAdult && (down & (KEY_A | KEY_DLEFT | KEY_DRIGHT))) {
        app.settings.showAdult = !app.settings.showAdult;
        storage::saveSettings(app.settings);
        setShowAdult(app.settings.showAdult);
        addonsChanged(app);  // (adult addons' catalogs come and go)
        app.board.clear();
        app.boardRow = 0;
        app.catalogCache.clear();
        app.status = app.settings.showAdult ? "NSFW content is shown in the addon lists." : "NSFW content is hidden.";
        showSettings(app);
        return;
    }
    if (!(down & KEY_A)) return;
    if (ref == kRowAddLink) {
        askText("Addon link (.../manifest.json)", 900, "", [](App& app, const std::string& link) { installAddon(app, link, "", ""); });
    } else if (ref == kRowOfficial || ref == kRowCommunity) {
        loadBrowse(app, ref == kRowOfficial ? BrowseSource::Official : BrowseSource::Community, false);
    } else if (ref == kRowWebSearch) {
        askText("Search addons (e.g. anime, subtitles, YouTube)", 80, "", [](App& app, const std::string& q) {
            s_webQuery = q;
            s_webCategory.clear();
            s_browseFromCategories = false;
            loadBrowse(app, BrowseSource::Web, false);
        });
    } else if (ref == kRowWebPopular) {
        s_webQuery.clear();
        s_webCategory.clear();
        s_browseFromCategories = false;
        loadBrowse(app, BrowseSource::Web, false);
    } else if (ref == kRowWebCategories) {
        loadCategories(app);
    } else if (ref >= kRowCategory && ref < kRowCategory + (int)s_categories.size()) {
        s_webQuery.clear();
        s_webCategory = s_categories[(size_t)(ref - kRowCategory)];
        s_browseFromCategories = true;
        loadBrowse(app, BrowseSource::Web, false);
    } else if (ref == kRowCategorySearch) {
        askText(("Search in " + categoryName(s_webCategory)).c_str(), 80, s_webQuery, [](App& app, const std::string& q) {
            s_webQuery = q;
            loadBrowse(app, BrowseSource::Web, false);
        });
    } else if (ref == kRowBrowseMore) {
        loadBrowse(app, BrowseSource::Web, true);
    } else if (ref >= kRowBrowse && ref < kRowBrowseMore) {
        size_t i = (size_t)(ref - kRowBrowse);
        if (i >= s_browse.size()) return;
        const BrowseItem b = s_browse[i];
        if (needsSetup(b.manifest)) {
            app.status = b.name + " needs setting up on its website first; then add the link it gives you with Add by link.";
            showSettings(app);
        } else if (addonInstalled(app, b.url, b.manifest)) {
            app.status = b.name + " is already installed.";
            showSettings(app);
        } else {
            installAddon(app, b.url, b.slug, b.name);
        }
    } else if (ref >= kRowInstalled && ref < kRowBrowse) {  // A twice (within 5 s) removes it
        size_t i = (size_t)(ref - kRowInstalled);
        if (i >= app.addons.size()) return;
        const Addon a = app.addons[i];
        if (a.isProtected()) {
            app.status = a.name + " is one of Stremio's own: it can't be removed.";
        } else if (s_removeAsked == (int)i && osGetTime() - s_removeAskedAt < 5000) {
            s_removeAsked = -1;
            const std::string url = a.transportUrl, name = a.name;
            changeAddons(app, "Removing " + name, [url, name](std::vector<Addon>& list, std::string& msg) {
                for (size_t k = 0; k < list.size(); ++k)
                    if (list[k].transportUrl == url) {
                        list.erase(list.begin() + k);
                        msg = "Removed " + name + ".";
                        return true;
                    }
                msg = name + " was already removed.";
                return false;
            });
            return;
        } else {
            s_removeAsked = (int)i;
            s_removeAskedAt = osGetTime();
            app.status = "Press A again to remove " + a.name + ".";
        }
        showSettings(app);
    }
}

// ---- Offline: downloaded videos (offline.h) ----

static std::vector<offline::Entry> s_offlineShown;  // the rows of the Offline page
static int s_offlineSeen = -1;                       // offline::version() when it was shown
static int s_deleteAsked = -1;                       // the row whose deletion waits for a second X
static u64 s_deleteAskedAt = 0;

static void showOfflinePage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title == "Offline" ? s.cursor : 0;
    s = Screen();
    s.title = "Offline";
    s_offlineShown = offline::list();
    s_offlineSeen = offline::version();
    long long total = 0;
    for (const offline::Entry& e : s_offlineShown) total += e.state == "done" ? (e.got > 0 ? e.got : e.size) : e.got;
    FS_ArchiveResource res;
    long long freeMb = R_SUCCEEDED(FSUSER_GetArchiveResource(&res, SYSTEM_MEDIATYPE_SD))
                           ? ((long long)res.freeClusters * res.clusterSize) >> 20 : -1;
    std::string head = std::to_string(s_offlineShown.size()) + (s_offlineShown.size() == 1 ? " video, " : " videos, ") +
                       std::to_string((total + (1 << 19)) >> 20) + " MB" +
                       (freeMb >= 0 ? " (" + std::to_string(freeMb) + " MB free on the SD card)" : std::string());
    s.add(head,
          "Videos downloaded to the SD card play here without Wi-Fi.\nTo download one: in a title's sources, press Y "
          "on a source. Sources the 3DS can't play by itself are converted by the PC helper first (it must be "
          "running until the download is done).\nX twice on a video deletes it from the SD card.",
          kRowInfo);
    for (size_t i = 0; i < s_offlineShown.size(); ++i) {
        const offline::Entry& e = s_offlineShown[i];
        std::string title = e.name + (e.label.empty() ? "" : " - " + e.label);
        s.add(title,
              title + "\n" + offline::statusText(e) + "\n\n" + e.addonName + ": " + e.sourceLabel +
                  (e.viaHelper ? "\nConverted by the PC helper." : "") +
                  (e.state == "done" ? "\n\n[A] play  [X] twice: delete from the SD card" : "\n\n[X] twice: cancel and delete"),
              (int)i);
        s.off.back() = e.state != "done";
    }
    if (s_offlineShown.empty())
        s.add("Nothing downloaded yet.", "In a title's sources, press Y on a source to download it for offline.", kRowInfo);
    s.cursor = std::min(cursor, s.rows.size() - 1);
    s.hint = "[A] play  [X] delete  [B] back";
}

// Y on a source: downloads it for offline (sbs: converted to 3D by the PC helper).
static void queueOffline(App& app, const Stream& st, bool sbs);
static void downloadForOffline(App& app, const Stream& st) {
    const bool helper = app.settings.pcHelper && pchelper::available();
    if (!helper || !pchelper::canOffline3d()) return queueOffline(app, st, false);
    Stream copy = st;
    std::string three = pchelper::sbsReady() ? "3D (the PC converts it, then the 3D slider shows it)"
                                             : "3D (after 2D to 3D is set up on the PC: Settings)";
    openDropdown(app, "Download for offline", {"2D", three}, 0, [copy](App& a, size_t i) { queueOffline(a, copy, i == 1); });
}

static void queueOffline(App& app, const Stream& st, bool sbs) {
    offline::Entry e;
    e.metaId = app.current.id;
    e.type = app.current.type;
    e.name = app.current.name;
    e.poster = app.current.poster;
    e.videoId = app.videoId;
    e.label = isSeries(app.current.type) ? app.videoLabel : "";
    e.source = st.url;
    e.addonName = st.addonName;
    e.sourceLabel = st.format + "  " + st.label;
    const bool helper = app.settings.pcHelper && pchelper::available();
    e.viaHelper = sbs || st.needsHelper || (st.torrent && helper);
    e.sbs = sbs;
    if (sbs) e.sourceLabel = "3D  " + e.sourceLabel;
    e.softwareOnly = !e.viaHelper && (youtube::isSource(st.url) || hls::looksLikeUrl(st.url));
    std::string msg;
    offline::add(e, msg);
    if (sbs && !pchelper::sbsReady()) msg += " Set up 2D to 3D videos in Settings: the PC converts it after that.";
    if (e.viaHelper && !helper) msg += " It's converted once the PC helper is running.";
    else if (e.viaHelper && !pchelper::canOffline()) msg += " Update the PC helper on your PC: this one can't convert for offline.";
    app.status = msg;
}

static void playOffline(App& app, const offline::Entry& e) {
    app.current = MetaItem();
    app.current.id = e.metaId;
    app.current.type = e.type;
    app.current.name = e.name;
    app.current.poster = e.poster;
    app.videoId = e.videoId.empty() ? e.metaId : e.videoId;
    app.videoLabel = e.label.empty() ? e.name : e.label;
    Stream st;
    st.url = e.file;
    st.addonName = "Offline";
    st.label = e.sourceLabel;
    s_playingOffline = true;
    startPlayback(app, st);
    if (app.view != View::Playing && !s_job) s_playingOffline = false;  // didn't start
}

// ======================================================================= the YouTube tab ==
// YouTube's own pages (ytapi.h): Home and Subscriptions (with the account), Shorts, Search, the account; a video's
// page (play, download, like, subscribe, its channel, related videos), a channel's videos and Shorts, a playlist.
// Videos play straight from YouTube (youtube.h: up to 480p, 360p on an Old 3DS) or through the PC helper (any
// height, 3D). The pages are a stack: A opens, B goes back.

enum class YtKind { Home, Subs, Shorts, Search, Account, Channel, Playlist, Video, Channels, Comments, Playlists, SaveTo, History };
enum YtAction { YtItem, YtInfo, YtPlay, YtPlayPc, YtDownload, YtLike, YtDislike, YtSubscribe, YtOpenChannel,
                YtChannelTab, YtSignIn, YtSignOut, YtSearchRow, YtSearchKind, YtChannelsRow, YtAccountRow,
                YtComment, YtComments, YtPostComment, YtSaveTo, YtSaveTarget, YtNewPlaylist, YtMyPlaylists, YtPlayAll,
                YtGuestSub, YtHistory, YtHistoryClear };
static const int kYtCommentKeyboard = 5, kYtPlaylistKeyboard = 6;  // the keyboard's owners: a comment, a new playlist's name
static const char* kYtSections[kYtSectionCount] = {"Home", "Subscriptions", "Shorts", "Search", "Account"};
static const char* kYtFilters[] = {"Everything", "Videos", "Channels", "Playlists", "Shorts"};
static const int kYtKeyboard = 2;  // the keyboard's owner number for a YouTube search

struct YtRow {
    int action = YtItem;
    std::string label;
    ytapi::Item item;
    ytapi::Comment comment;           // YtComment
    std::vector<std::string> lines;   // ... its text, wrapped (made with the row)
    bool full = false;                // ... all of it (the one replies are shown for), else 3 lines at most
    ytapi::SaveTarget target;         // YtSaveTarget
};

struct YtList {
    YtKind kind = YtKind::Home;
    std::string arg, title;   // channel / playlist / video id; the title bar
    int tab = 0;              // a channel: 0 videos, 1 Shorts
    bool fromYoutube = false;  // watch history: the account's (else this 3DS's)
    ytapi::Item video;        // a video's page: the video
    ytapi::Details det;       // ... and its page (after loading)
    std::vector<YtRow> rows;
    std::string next, error;  // where more continues ("" = the end)
    bool loading = false, loaded = false;
    float target = 0;         // where the scroll is going (as a page: kept, the stick / a drag moves it)
    bool free = false;        // scrolled by the stick or a finger: the cursor follows the page, not the page it
    bool feedTail = false;    // Shorts played from it ran past its end: more come from the Shorts feed (never ends)
    std::string replies;      // comments: a comment's replies (its token; "" = the video's comments)
    ytapi::Comment parent;    // ... that comment
    std::string createParams; // ... signed in: what posting one needs
    size_t cursor = 0;
    float scroll = 0;
};

static std::vector<YtList> s_yt;    // the pages open; [0] = the section's
static std::string s_ytQuery;
static int s_ytFilter = 1;          // the search shows: 0 everything, 1 videos, 2 channels, 3 playlists, 4 Shorts
static unsigned s_ytGen = 0;        // pages opened / closed: answers for pages gone meanwhile are dropped
static std::string s_ytCode, s_ytVerify;  // signing in: the code shown and where to enter it
static u64 s_ytPollAt = 0;
static int s_ytInterval = 5;

static bool ytTopLevel() { return s_yt.size() <= 1; }
static size_t ytCursor() { return s_yt.empty() ? 0 : s_yt.back().cursor; }
static std::vector<std::string> ytChipLabels() { return std::vector<std::string>(kYtSections, kYtSections + kYtSectionCount); }
static bool ytHelper(const App& app) { return app.settings.pcHelper && pchelper::available(); }

static void ytRow(YtList& l, int action, const std::string& label) {
    YtRow r;
    r.action = action;
    r.label = label;
    l.rows.push_back(std::move(r));
}

// A comment's text is wrapped this wide (made with its row).
static float ytCommentW() { return portrait() ? 214.0f : 300.0f; }

static void ytCommentRow(YtList& l, const ytapi::Comment& c) {
    YtRow r;
    r.action = YtComment;
    r.comment = c;
    r.lines = wrapLines(c.text, ytCommentW(), 0.42f);
    r.full = !l.replies.empty();  // (replies: whole, as A there replies)
    l.rows.push_back(std::move(r));
}

// The rows a page starts with (above what it loads); sets loaded when there's nothing to load.
static void ytHeadRows(const App& app, YtList& l) {
    l.rows.clear();
    bool in = ytapi::signedIn();
    switch (l.kind) {
        case YtKind::Home:
            break;  // (signed out: the feed YouTube shows anyone)
        case YtKind::Subs:
            if (!in) {
                ytRow(l, YtChannelsRow, "Your channels  (kept on this 3DS)");
                if (ytapi::guestChannels().empty()) {
                    ytRow(l, YtInfo, "Signed out, channels you subscribe to are kept on this 3DS.");
                    ytRow(l, YtInfo, "Subscribe from a video's page or a channel's.");
                    ytRow(l, YtSignIn, "Or sign in to YouTube");
                    l.loaded = true;
                }
            } else {
                ytRow(l, YtChannelsRow, "Your channels");
            }
            break;
        case YtKind::Search:
            ytRow(l, YtSearchRow, s_ytQuery.empty() ? "Search YouTube..." : "Search: " + s_ytQuery);
            ytRow(l, YtSearchKind, std::string("Show: ") + kYtFilters[s_ytFilter]);
            if (s_ytQuery.empty()) l.loaded = true;
            break;
        case YtKind::History:
            if (!in || !l.fromYoutube) ytRow(l, YtHistoryClear, "Clear this 3DS's watch history");
            if (in && !l.fromYoutube && l.loaded) ytRow(l, YtInfo, "(YouTube gave no history: the videos played on this 3DS)");
            break;
        case YtKind::Account:
            l.loaded = true;
            ytRow(l, YtHistory, "Watch history");
            if (in) {
                std::string name = ytapi::accountName();
                ytRow(l, YtInfo, "Signed in to YouTube" + (name.empty() ? std::string() : " as " + name));
                ytRow(l, YtMyPlaylists, "Your playlists");
                ytRow(l, YtSignOut, "Sign out");
            } else if (!s_ytCode.empty()) {
                ytRow(l, YtInfo, "On a phone or PC, go to:  " + s_ytVerify);
                ytRow(l, YtInfo, "and enter this code:  " + s_ytCode);
                ytRow(l, YtInfo, "Waiting for you to allow it there...");
                ytRow(l, YtSignIn, "Get a new code");
            } else {
                ytRow(l, YtSignIn, "Sign in to YouTube");
                ytRow(l, YtInfo, "You get a code to enter on a phone or PC. Likes, commenting and your");
                ytRow(l, YtInfo, "playlists need it; the rest works without (subscriptions are kept on this 3DS).");
            }
            break;
        case YtKind::Channel:
            ytRow(l, YtChannelTab, l.tab == 0 ? "Showing: Videos   (A: Shorts)" : "Showing: Shorts   (A: Videos)");
            if (!in)
                ytRow(l, YtGuestSub, ytapi::guestSubscribed(l.arg) ? "Subscribed on this 3DS   (A: unsubscribe)"
                                                                   : "Subscribe  (kept on this 3DS)");
            break;
        case YtKind::Playlist:
            ytRow(l, YtPlayAll, "Play all  (one after another)");
            break;
        case YtKind::Comments:
            if (!l.replies.empty()) {  // the comment itself, whole, above its replies
                YtRow r;
                r.action = YtComment;
                r.comment = l.parent;
                r.full = true;
                r.lines = wrapLines(r.comment.text, ytCommentW(), 0.42f);
                l.rows.push_back(std::move(r));
                ytRow(l, YtInfo, l.parent.replyCount > 0 ? std::to_string(l.parent.replyCount) + " replies" : "Replies");
            } else if (in && !l.createParams.empty()) {
                ytRow(l, YtPostComment, "Add a comment...");
            } else if (!in) {
                ytRow(l, YtAccountRow, "Sign in to comment");
            }
            break;
        case YtKind::Video: {
            const ytapi::Details& d = l.det;
            ytRow(l, YtPlay, "Play  (up to " + std::to_string(ytDirectHeight(app)) + "p)");
            if (ytHelper(app)) ytRow(l, YtPlayPc, "Play through the PC helper  (any quality, 3D)");
            ytRow(l, YtDownload, "Download for offline");
            if (!l.loaded) break;
            ytRow(l, YtComments, "Comments");
            if (in) {
                ytRow(l, YtLike, d.likeStatus > 0 ? "Liked   (A: take it back)" : "Like" + (d.likes.empty() ? "" : "   " + d.likes));
                ytRow(l, YtDislike, d.likeStatus < 0 ? "Disliked   (A: take it back)" : "Dislike");
                if (!d.channelId.empty())
                    ytRow(l, YtSubscribe, d.subscribed == 1 ? "Subscribed   (A: unsubscribe)" : "Subscribe to " + d.channel);
                ytRow(l, YtSaveTo, "Save to a playlist...");
            } else {
                if (!d.channelId.empty())
                    ytRow(l, YtGuestSub, ytapi::guestSubscribed(d.channelId) ? "Subscribed on this 3DS   (A: unsubscribe)"
                                                                            : "Subscribe to " + d.channel + "  (kept on this 3DS)");
                ytRow(l, YtAccountRow, "Sign in to like, comment and save to playlists");
            }
            if (!d.channelId.empty()) ytRow(l, YtOpenChannel, "Channel: " + d.channel + (d.subs.empty() ? "" : "   " + d.subs));
            if (!d.related.empty()) ytRow(l, YtInfo, "Related videos");
            for (const ytapi::Item& it : d.related) {
                YtRow r;
                r.item = it;
                l.rows.push_back(std::move(r));
            }
            break;
        }
        default:
            break;
    }
}

static void ytPush(App& app, YtList l) {
    ++s_ytGen;
    if (!s_yt.empty()) s_yt.back().loading = false;  // (its answer, if one was coming, is dropped: asked again later)
    ytHeadRows(app, l);
    s_yt.push_back(std::move(l));
    app.chip = -1;
}

static void ytOpenSection(App& app, int i) {
    s_ytSection = i;
    ++s_ytGen;
    s_yt.clear();
    YtList l;
    static const YtKind kinds[kYtSectionCount] = {YtKind::Home, YtKind::Subs, YtKind::Shorts, YtKind::Search, YtKind::Account};
    l.kind = kinds[i];
    l.title = kYtSections[i];
    ytPush(app, std::move(l));
}

static void showYouTube(App& app) {
    app.view = View::YouTube;
    app.tab = Tab::YouTube;
    app.dropdown.open = false;
    app.screen = Screen();  // (nothing of the last list's: no grid, no 3D)
    s_checker.setWanted({});
    if (s_yt.empty()) ytOpenSection(app, 0);
}

static void ytActivateChip(App& app) {
    int i = app.chip;
    app.chip = -1;
    ytOpenSection(app, i);
    // (no keyboard on its own: it cut into moving along the chips.)
}

static void ytSearch(App& app, const std::string& q) {
    s_ytQuery = q;
    if (app.view != View::YouTube) showYouTube(app);
    ytOpenSection(app, 3);
    if (!s_yt.empty()) s_yt.back().cursor = 2;  // the first result
}

// Loads the page on top (more: its next part).
static void ytLoad(App& app, bool more) {
    if (s_yt.empty() || s_ytJob) return;
    YtList& l = s_yt.back();
    if (l.loading || (more && l.next.empty())) return;
    struct R {
        ytapi::Page page;
        ytapi::Details det;
        ytapi::Comments cm;
        bool fromYoutube = false;
        std::vector<ytapi::SaveTarget> targets;
        bool ok = false;
    };
    R* r = new R();
    YtKind kind = more && l.feedTail ? YtKind::Shorts : l.kind;
    std::string arg = l.arg, cont = more ? l.next : l.replies, query = s_ytQuery;
    if (cont == "*") cont.clear();  // (the Shorts feed afresh)
    int tab = l.tab, filter = s_ytFilter;
    unsigned gen = s_ytGen;
    size_t depth = s_yt.size() - 1;
    l.loading = true;
    auto work = [r, kind, arg, cont, query, tab, filter] {
        switch (kind) {
            case YtKind::Home: r->ok = ytapi::home(r->page, cont); break;
            case YtKind::Subs:
                r->ok = ytapi::signedIn() ? ytapi::subscriptions(r->page, cont) : ytapi::guestFeed(r->page);
                break;
            case YtKind::Comments:
                r->ok = ytapi::comments(arg, r->cm, cont);
                r->page.error = r->cm.error;
                r->page.next = r->cm.next;
                break;
            case YtKind::Playlists: r->ok = ytapi::myPlaylists(r->page); break;
            case YtKind::History: r->ok = ytapi::history(r->page, cont, r->fromYoutube); break;
            case YtKind::SaveTo: r->ok = ytapi::saveTargets(arg, r->targets, r->page.error); break;
            case YtKind::Shorts: r->ok = ytapi::shorts(r->page, cont); break;
            case YtKind::Search: r->ok = ytapi::search(query, filter, r->page, cont); break;
            case YtKind::Channel: r->ok = ytapi::channel(arg, tab, r->page, cont); break;
            case YtKind::Playlist: r->ok = ytapi::playlist(arg, r->page, cont); break;
            case YtKind::Channels:
                if (ytapi::signedIn()) r->ok = ytapi::subscribedChannels(r->page);
                else r->page.items = ytapi::guestChannels(), r->ok = true;
                break;
            case YtKind::Video:
                r->ok = ytapi::details(arg, r->det);
                r->page.error = r->det.error;
                break;
            default: break;
        }
    };
    auto finish = [r, &app, gen, depth, more](bool canceled) {
        if (!canceled && gen == s_ytGen && depth < s_yt.size()) {
            YtList& l = s_yt[depth];
            l.loading = false;
            l.loaded = true;
            if (app.status == "Refreshing...") app.status.clear();
            if (!r->ok) {
                l.error = r->page.error.empty() ? "YouTube didn't answer" : r->page.error;
                if (app.view != View::Playing) app.status = l.error;
            } else if (l.kind == YtKind::Video) {
                l.det = std::move(r->det);
                if (!l.det.title.empty()) l.title = l.det.title;
                ytHeadRows(app, l);
            } else if (l.kind == YtKind::Comments) {
                if (!more) {
                    l.createParams = r->cm.createParams;
                    ytHeadRows(app, l);
                }
                for (const ytapi::Comment& c : r->cm.items) ytCommentRow(l, c);
                l.next = r->cm.next;
                if (!more && r->cm.items.empty()) ytRow(l, YtInfo, l.replies.empty() ? "No comments yet." : "No replies.");
            } else if (l.kind == YtKind::SaveTo) {
                ytHeadRows(app, l);
                ytRow(l, YtNewPlaylist, "New playlist...");
                for (const ytapi::SaveTarget& t : r->targets) {
                    YtRow row;
                    row.action = YtSaveTarget;
                    row.target = t;
                    row.label = (t.contains ? "[x]  " : "[  ]  ") + t.title;
                    l.rows.push_back(std::move(row));
                }
                l.next.clear();
            } else {
                if (l.kind == YtKind::History && !more) l.fromYoutube = r->fromYoutube;
                if (!more) ytHeadRows(app, l);
                for (ytapi::Item& it : r->page.items) {
                    YtRow row;
                    row.item = std::move(it);
                    ytapi::Item& i = row.item;
                    if (i.title.empty()) i.title = i.kind == ytapi::Kind::Short ? "Short" : "(no title)";  // (the Shorts feed has none)
                    if (l.kind == YtKind::Channel && i.channelId.empty()) i.channel = l.title, i.channelId = l.arg;
                    l.rows.push_back(std::move(row));
                }
                l.next = l.kind == YtKind::Channels ? "" : r->page.next;
                // the Shorts feed never ends: no continuation = a fresh start of it ("*")
                if (l.next.empty() && (l.kind == YtKind::Shorts || l.feedTail)) l.next = "*";
                if (!more && r->page.items.empty()) app.status = "Nothing here.";
            }
            if (l.cursor >= l.rows.size()) l.cursor = l.rows.empty() ? 0 : l.rows.size() - 1;
        }
        delete r;
    };
    if (!startJob(s_ytJob, "YouTube", work, finish)) {
        l.loading = false;
        delete r;
    }
}

// Every frame on the YouTube tab: the page loads, and its next part once the cursor nears the end.
static void ytTick(App& app) {
    if (s_yt.empty()) return;
    YtList& l = s_yt.back();
    if (!l.loaded && !l.loading && l.error.empty()) ytLoad(app, false);
    else if (l.loaded && !l.loading && !l.next.empty() && l.cursor + 6 >= l.rows.size()) ytLoad(app, true);
}

// ---- signing in (the code, then asking every few seconds whether it was entered) ----

static void ytStartSignIn(App& app) {
    if (s_ytJob) return;
    struct R {
        bool ok = false;
        std::string code, url, err;
        int interval = 5;
    };
    R* r = new R();
    auto work = [r] { r->ok = ytapi::signInStart(r->code, r->url, r->interval, r->err); };
    auto finish = [r, &app](bool canceled) {
        if (!canceled) {
            if (r->ok) {
                s_ytCode = r->code;
                s_ytVerify = r->url;
                s_ytInterval = std::max(2, r->interval);
                s_ytPollAt = osGetTime() + s_ytInterval * 1000ull;
                app.status.clear();
            } else {
                app.status = r->err;
            }
            if (app.view == View::YouTube) ytOpenSection(app, 4);
        }
        delete r;
    };
    if (!startJob(s_ytJob, "YouTube sign-in", work, finish)) delete r;
}

static void ytPollSignIn(App& app) {
    if (s_ytCode.empty() || s_ytPollJob || osGetTime() < s_ytPollAt) return;
    struct R {
        int result = 0;
        std::string err;
    };
    R* r = new R();
    auto work = [r] { r->result = ytapi::signInPoll(r->err); };
    auto finish = [r, &app](bool canceled) {
        if (!canceled) {
            if (r->result == 0) {
                s_ytPollAt = osGetTime() + s_ytInterval * 1000ull;
            } else {
                s_ytCode.clear();
                app.status = r->result > 0 ? "Signed in to YouTube" + (ytapi::accountName().empty() ? std::string(".")
                                                                                                       : " as " + ytapi::accountName() + ".")
                                           : "YouTube sign-in: " + r->err;
                if (app.view == View::YouTube) ytOpenSection(app, r->result > 0 ? 0 : 4);
                else s_yt.clear();  // (opened afresh next time)
            }
        }
        delete r;
    };
    if (!startJob(s_ytPollJob, "YouTube sign-in check", work, finish)) delete r;
}

// ---- playing ----

// ---- YouTube's resolution ---- Settings > Video and audio, and the player's options. Played by the 3DS itself: up
// to what it decodes (480p, the Old 3DS 360p); through the PC helper any height (it shrinks to the screen: a larger
// version comes out sharper).
static void stopPlayback(App& app, const std::string& why);
// The YouTube video playing, again at the resolution now chosen, from where it is.
static void ytRestartAtHeight(App& app) {
    const std::string& u = s_lastStream.url;
    Stream st = s_lastStream;
    if (u.compare(0, 5, "ytdl:") == 0) {
        std::string id = u.substr(5, u.find('@') == std::string::npos ? std::string::npos : u.find('@') - 5);
        st.url = "ytdl:" + id + "@" + std::to_string(ytPcHeight(app));
    } else if (youtube::isSource(u)) {
        st.url = ytDirectSource(app, u.substr(3, u.rfind(':') - 3));
    } else {
        return;
    }
    if (st.url == u) {
        showToast(app, "Already playing that version (the 3DS itself plays up to " + std::to_string(ytDirectMax()) + "p)");
        return;
    }
    s_helperRetry = st;
    s_helperRetryAt = s_player.position();
    stopPlayback(app, "");
    s_helperRetryPending = true;  // (started once the player has closed)
    app.status = "Restarting at " + std::to_string(st.url[0] == 'y' && st.url[1] == 't' && st.url[2] == 'd' ? ytPcHeight(app) : ytDirectHeight(app)) + "p";
}

// A video the 3DS decodes itself that it can't keep up with (a 480p YouTube video: 224 stutters in its first
// minute): the next version down, from the same spot, told to the user; none left: through the PC helper, if it's
// there. Never up; the setting stays as it is. Each version is left once: picked again by hand, it stays.
static std::string s_slowVideo;            // (the video these are of)
static std::set<std::string> s_slowLeft;   // the sources left for being too heavy

static void restartWith(App& app, const Stream& st, const std::string& told) {
    s_helperRetry = st;
    s_helperRetryAt = s_player.position();
    stopPlayback(app, "");
    s_helperRetryPending = true;  // (started once the player has closed)
    s_ytFellBack = told;          // (shown over the new one)
    app.status = told;
}

// YouTube: its next version down.
static void ytStepDown(App& app) {
    const std::string& u = s_lastStream.url;
    const int h = youtube::versionLines(s_player.videoWidth(), s_player.videoHeight());
    const std::string id = u.substr(3, u.rfind(':') - 3);
    const bool viaPc = app.settings.pcHelper && pchelper::available();
    // (nothing below: it doesn't stop for one that isn't there. 144p only where the PC helper can't take over)
    int lower = h > 240 || (!viaPc && h > 144) ? youtube::nextBelow(id, h) : 0;
    if (lower < 0) lower = h > 240 ? ytLowerHeight(h) : 0;
    Stream st = s_lastStream;
    if (lower < (viaPc ? 200 : 60)) {
        // Already the smallest (an Old 3DS: ~80 ms a 240p picture, 24 a second need < 42): through the PC helper,
        // which sends an Old 3DS a lighter format, if it's there. This video only.
        if (!viaPc) return;
        st.url = "ytdl:" + id + "@" + std::to_string(ytPcHeight(app));
        st.needsHelper = true;
        st.format = "YouTube via PC";
        s_ytViaPc = true;
        s_slowLeft.insert(u);
        applog::log("youtube: %dp too heavy to decode here: through the PC helper", h);
        restartWith(app, st, std::to_string(h) + "p was too heavy for the 3DS: playing through the PC helper");
        return;
    }
    st.url = youtube::sourceUrl(id, -lower);
    s_slowLeft.insert(u);
    applog::log("youtube: %dp too heavy to decode here: restarting at %dp", h, lower);
    restartWith(app, st, std::to_string(h) + "p was too heavy for the 3DS: playing " + std::to_string(lower) + "p");
}

// An addon's source: the next resolution down among the others found for this title, as much like it as there is.
// -1: none.
static int pickLower(App& app, int height) {
    const std::vector<Stream>& all = app.streams.accepted;
    bool mine = false;  // (the list is of what plays: browsing meanwhile may have loaded another title's)
    for (const Stream& st : all) mine = mine || st.url == s_lastStream.url;
    if (!mine) return -1;
    int hidden = 0, res = 0;
    const std::vector<int> order = sourceOrder(app, false, hidden);
    auto fits = [&](const Stream& st) {
        return !st.needsHelper && st.resolution >= 240 && st.resolution < height && (!st.torrent || s_lastStream.torrent) &&
               sourceKind(st) != 5 && !s_slowLeft.count(st.url);
    };
    for (int i : order)
        if (fits(all[i])) res = std::max(res, all[i].resolution);
    const std::set<std::string> words = labelWords(s_lastStream.label);
    int best = -1, bestScore = -1;
    for (int i : order) {
        const Stream& st = all[i];
        if (!fits(st) || st.resolution != res) continue;
        int score = st.addonName == s_lastStream.addonName ? 100 : 0;
        for (const std::string& w : labelWords(st.label)) score += words.count(w) ? 5 : 0;
        if (score > bestScore) best = i, bestScore = score;
    }
    return best;
}

// ---- "This video lags at 360p. Play it in 240p?" ---- The Old 3DS playing YouTube at 360p itself: when that lags
// (Player::tooSlow) it asks on the bottom screen instead of stepping down by itself. Yes: this video goes on at 240p
// (the setting stays). No: not asked again for 30 minutes, nor for this playback session.
static bool asks240(const std::string& url) {
    return applog::oldConsole() && youtube::isSource(url) && s_player.videoWidth() * s_player.videoHeight() > 432 * 240;
}
static void ask240Close(App& app, bool darkAgain) {
    s_ask240.open = false;
    if (s_ask240.lit && darkAgain && !app.bottomOff) {
        app.bottomOff = true;
        GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    }
    s_ask240.lit = false;
    s_bottomNext = 0;  // (the bottom screen drawn at once)
}
static void ask240Answer(App& app, bool yes) {
    applog::log("youtube: 240p instead of a lagging 360p: %s", yes ? "yes" : "no");
    ask240Close(app, !yes);
    if (!yes) {
        s_ask240.declined = true;
        s_ask240.quietUntil = osGetTime() + 30 * 60 * 1000;
        return;
    }
    const std::string u = s_lastStream.url;
    Stream st = s_lastStream;
    st.url = youtube::sourceUrl(u.substr(3, u.rfind(':') - 3), -s_ask240.lower);
    s_slowLeft.insert(u);
    restartWith(app, st, "Playing " + std::to_string(s_ask240.lower) + "p");
}
// Every frame: it goes away with the video it's about.
static void ask240Tick(App& app) {
    if (s_ask240.open && (app.view != View::Playing || s_job || !s_player.isOpen() || s_player.ended() || s_lastStream.url != s_ask240.url))
        ask240Close(app, false);
}
// The video lags: the question, unless it was answered with No, or something else has the bottom screen. False: there is
// no 240p to offer.
static bool ask240(App& app) {
    if (s_ask240.open || s_ask240.declined || osGetTime() < s_ask240.quietUntil) return true;
    const std::string u = s_lastStream.url;
    const int lower = youtube::nextBelow(u.substr(3, u.rfind(':') - 3), 241);
    if (lower == 0) return false;
    if (app.view != View::Playing || app.locked || app.optionsOpen || app.seekDrag || kb_active() || s_player.paused() || s_player.ended())
        return true;  // (asked when that's over)
    s_ask240.open = true, s_ask240.lit = app.bottomOff, s_ask240.lower = lower < 0 ? 240 : lower;
    s_ask240.url = u, s_ask240.since = osGetTime();
    if (app.bottomOff) {
        app.bottomOff = false;
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    }
    s_bottomNext = 0;
    applog::log("youtube: 360p lags: asking about %dp", s_ask240.lower);
    return true;
}
static void ask240Rects(float& x, float& y, float& w, float& bw) {
    w = std::min(296.0f, s_W - 12.0f), x = (s_W - w) / 2, y = (s_H - 150) / 2, bw = (w - 36) / 2;
}
static void drawAsk240() {
    if (!s_bottomDrawn) return;  // (this frame leaves the bottom screen as it is, the question on it)
    sceneBegin(s_bottom);
    const float z = 0.93f;
    float x, y, w, bw;
    ask240Rects(x, y, w, bw);
    C2D_DrawRectSolid(0, 0, z, s_W, s_H, fx::alpha(kBlack, 170));
    fx::roundRect(x, y, z + 0.01f, w, 150, 10, kBg);
    textZ("This video lags at 360p.", x + 12, y + 12, 0.52f, kText, z + 0.02f);
    textZ("Play it in " + std::to_string(s_ask240.lower) + "p?", x + 12, y + 32, 0.52f, kText, z + 0.02f);
    fx::roundRect(x + 12, y + 60, z + 0.02f, bw, 44, 8, kBar);
    fx::roundRect(x + 24 + bw, y + 60, z + 0.02f, bw, 44, 8, fx::alpha(kBar, 90));
    textZ("A  Yes", x + 12 + bw / 2 - 20, y + 74, 0.5f, kText, z + 0.03f);
    textZ("B  No", x + 24 + bw * 1.5f - 18, y + 74, 0.5f, kText, z + 0.03f);
    textZ("No: not asked again for this video,", x + 12, y + 112, 0.4f, kDim, z + 0.02f);
    textZ("and not for 30 minutes.", x + 12, y + 126, 0.4f, kDim, z + 0.02f);
}
// (A, B and the touch screen are the question's while it's open; the other buttons stay the player's)
static void ask240Input(App& app, u32& down, u32& held, u32& repeat) {
    const u32 mine = KEY_A | KEY_B | KEY_TOUCH;
    int pick = -1;
    if (osGetTime() - s_ask240.since > 500) {  // (a press meant for the player, just as it came up, answers nothing)
        if (down & KEY_A) pick = 1;
        else if (down & KEY_B) pick = 0;
        else if (down & KEY_TOUCH) {
            touchPosition t = {};
            applog::readTouch(t);
            float x, y, w, bw;
            ask240Rects(x, y, w, bw);
            if (t.py >= y + 56 && t.py < y + 108) {
                if (t.px >= x + 8 && t.px < x + 16 + bw) pick = 1;
                else if (t.px >= x + 20 + bw && t.px < x + 30 + 2 * bw) pick = 0;
            }
        }
    }
    down &= ~mine, held &= ~mine, repeat &= ~mine;
    if (pick >= 0) ask240Answer(app, pick == 1);
}

static void stepDownIfSlow(App& app) {
    if (!inPlayer(app) || s_job || s_helperRetryPending || !s_player.tooSlow()) return;
    const std::string u = s_lastStream.url;
    if (s_slowVideo != app.videoId) s_slowVideo = app.videoId, s_slowLeft.clear();
    if (s_slowLeft.count(u)) return;
    if (asks240(u) && ask240(app)) return;
    if (youtube::isSource(u)) return ytStepDown(app);
    // (the helper's streams, downloads, test videos: nothing to change to by itself. A watch party: the host's pick
    // counts for everyone)
    if (s_lastViaHelper || s_player.isLive() || s_playingOffline || app.current.id == "test" || partyOn() || u.empty()) return;
    s_slowLeft.insert(u);
    const int h = s_player.videoHeight();
    const std::string was = std::to_string(h) + "p was too heavy for the 3DS: ";
    const int k = pickLower(app, h);
    if (k >= 0) {
        const Stream st = app.streams.accepted[k];
        applog::log("source: %dp too heavy to decode here: %dp instead (%s)", h, st.resolution, st.addonName.c_str());
        restartWith(app, st, was + "playing " + std::to_string(st.resolution) + "p");
        return;
    }
    if (app.settings.pcHelper && pchelper::available()) {
        Stream st = s_lastStream;
        st.needsHelper = true;
        applog::log("source: %dp too heavy to decode here, no lower one: through the PC helper", h);
        restartWith(app, st, was + "playing through the PC helper");
        return;
    }
    applog::log("source: %dp too heavy to decode here, nothing lower to play", h);
    showToast(app, "This video is too heavy for the 3DS to play smoothly, and no lower version was found");
    app.toastUntil = osGetTime() + 5000;
}

static void ytPlay(App& app, const ytapi::Item& it, bool viaPc, bool shorts) {
    size_t n = s_yt.size();
    s_ytPlaylistRun = !shorts && n && (s_yt[n - 1].kind == YtKind::Playlist ||
                                       (s_yt[n - 1].kind == YtKind::Video && n > 1 && s_yt[n - 2].kind == YtKind::Playlist));
    s_ytViaPc = viaPc;
    app.current = MetaItem();
    app.current.id = "yt:" + it.id;
    app.current.type = "youtube";
    app.current.name = it.title;
    app.current.poster = it.thumb;
    app.videoId = "yt:" + it.id;
    app.videoLabel = it.title;
    Stream st;
    st.addonName = "YouTube";
    st.label = it.title;
    if (viaPc) {
        st.url = "ytdl:" + it.id + "@" + std::to_string(ytPcHeight(app));  // ("@height": a YouTube video, no bars cut on the PC)
        st.needsHelper = true;
        st.format = "YouTube via PC";
    } else {
        st.url = ytDirectSource(app, it.id);
        st.format = "YouTube";
    }
    s_ytShorts = shorts;
    ytapi::Item seen = it;  // (watch history: on this 3DS)
    if (shorts) seen.kind = ytapi::Kind::Short;
    ytapi::historyAdd(seen);
    startPlayback(app, st);
}

static Stream ytDownloadStream(const ytapi::Item& it) {
    Stream st;
    st.addonName = "YouTube";
    st.label = it.title;
    st.url = youtube::sourceUrl(it.id, applog::oldConsole() ? youtube::kOldAuto : -480);
    st.format = "YouTube";
    return st;
}

static bool ytPlayable(const YtRow& r);

// A playlist's next video (after one played from it ended). False: none (the end, or not from a playlist).
static bool ytPlaylistNext(App& app) {
    if (s_yt.empty()) return false;
    if (s_yt.back().kind == YtKind::Video && s_yt.size() > 1 && s_yt[s_yt.size() - 2].kind == YtKind::Playlist) {
        ++s_ytGen;
        s_yt.pop_back();  // (back to the playlist: its page follows the one playing)
        s_yt.back().loading = false;
    }
    YtList& l = s_yt.back();
    if (l.kind != YtKind::Playlist) return false;
    for (size_t i = l.cursor + 1; i < l.rows.size(); ++i)
        if (ytPlayable(l.rows[i])) {
            l.cursor = i;
            l.free = false;
            ytPlay(app, l.rows[i].item, s_ytViaPc, false);
            return true;
        }
    return false;
}

// Shorts without a title (the Shorts feed sends only their ids): YouTube's oEmbed answer (~1 KB) gives the title
// and the channel; the ones near the cursor first, 4 at a time, on the YouTube tab and while Shorts play.
static void ytShortTitles(App& app) {
    if (s_ytTitleJob || s_yt.empty()) return;
    const YtList& l = s_yt.back();
    std::vector<std::string> ids;
    size_t from = l.cursor > 2 ? l.cursor - 2 : 0;
    for (size_t i = from; i < l.rows.size() && i < from + 12 && ids.size() < 4; ++i) {
        const ytapi::Item& it = l.rows[i].item;
        if (l.rows[i].action == YtItem && it.kind == ytapi::Kind::Short && it.title == "Short" && !it.id.empty())
            ids.push_back(it.id);
    }
    if (ids.empty()) return;
    struct R {
        std::vector<std::string> ids, titles, channels;
    };
    R* r = new R();
    r->ids = ids;
    if (!startJob(s_ytTitleJob, "YouTube (Shorts' titles)",
            [r] {
                for (const std::string& id : r->ids) {
                    std::string t, c;
                    ytapi::shortInfo(id, t, c);
                    r->titles.push_back(t);
                    r->channels.push_back(c);
                }
            },
            [r, &app](bool canceled) {
                if (!canceled)
                    for (size_t k = 0; k < r->ids.size(); ++k) {
                        // (none had: "Short (no title)" stops asking again)
                        std::string t = r->titles[k].empty() ? "Short (no title)" : r->titles[k];
                        for (YtList& l : s_yt)
                            for (YtRow& row : l.rows)
                                if (row.item.id == r->ids[k] && row.item.title == "Short") {
                                    row.item.title = t;
                                    if (row.item.channel.empty()) row.item.channel = r->channels[k];
                                }
                        if (s_shortNext.id == r->ids[k] && s_shortNext.title == "Short") s_shortNext.title = t;
                        if (app.current.id == "yt:" + r->ids[k] && (app.current.name == "Short" || app.current.name.empty()))
                            app.current.name = app.videoLabel = t;
                    }
                delete r;
            }))
        delete r;
}

static void ytAfterPlayback(App& app, bool finished) {
    app.view = View::YouTube;
    app.tab = Tab::YouTube;
    app.screen = Screen();
    if (finished && s_ytShorts) ytShortStep(app, 1);
    else if (finished && s_ytPlaylistRun && !ytPlaylistNext(app)) s_ytPlaylistRun = false;
    else if (finished && !s_ytPlaylistRun && app.settings.ytAutoplay && s_sk.upReady) {  // autoplay: the next video
        const ytapi::Item it = s_sk.up;
        s_sk.upReady = false;
        ytPlay(app, it, s_ytViaPc, false);
    }
}

static bool ytPlayable(const YtRow& r) {
    return r.action == YtItem && (r.item.kind == ytapi::Kind::Video || r.item.kind == ytapi::Kind::Short);
}

// ---- Shorts: one after another without leaving the player (as in the YouTube apps) ----
// Next / previous (or a Short ending) closes the video and starts the other one while the player stays on screen:
// the coming Short's picture shows with a small spinner meanwhile (a quiet job; B goes back to the list). One that
// won't play is skipped (3 at most in a row). The next one's links are asked for ahead (youtube::fetch keeps
// answers 30 minutes, so starting it asks YouTube nothing more).
static int s_shortDir = 1, s_shortFails = 0;
static int s_shortLike = 0;            // this Short liked here (1) or not (0): X / a double tap switch it

// More Shorts after the list's end: its own next part, or (a channel's, a search's run out) the Shorts feed.
static bool s_shortWantNext = false;  // the next one asked for past the end: it starts once more have come
static void shortsMore(App& app, YtList& l) {
    if (l.loading) return;
    if (l.next.empty()) l.feedTail = true, l.next = "*";
    l.error.clear();
    ytLoad(app, true);
}

// The Short dir away from the one playing (1 next, -1 the one before), if the list has one.
static bool shortsNeighbor(int dir, ytapi::Item& out) {
    if (s_yt.empty()) return false;
    const YtList& l = s_yt.back();
    for (size_t i = l.cursor;;) {
        if (dir > 0 ? i + 1 >= l.rows.size() : i == 0) return false;
        i += dir;
        if (ytPlayable(l.rows[i])) {
            out = l.rows[i].item;
            return true;
        }
    }
}

static void shortsPrefetch(const YtList& l, size_t from, int dir) {
    if (s_ytPreJob) return;
    std::vector<std::string> ids;
    for (size_t i = from; ids.size() < 1;) {
        if (dir > 0 ? i + 1 >= l.rows.size() : i == 0) break;
        i += dir;
        if (ytPlayable(l.rows[i])) ids.push_back(l.rows[i].item.id), s_posters.want({PosterCache::big(l.rows[i].item.thumb)});
    }
    if (ids.empty()) return;
    std::string id = ids[0];
    startJob(s_ytPreJob, "YouTube (next Short)", [id] {
        youtube::Video v;
        youtube::fetch(id, v);
    }, [](bool) {});
}

static void shortsLeave(App& app) {  // back to the list the Shorts were played from
    s_shortSwitching = false;
    s_shortFails = 0;
    s_ytShorts = false;
    ytAfterPlayback(app, false);
}

// A Short's start finished (or failed / was refused).
static void shortsSwitchDone(App& app) {
    s_shortSwitching = false;
    if (s_player.isOpen()) {
        s_shortFails = 0;
        return;
    }
    if (++s_shortFails <= 3) {  // that one won't play: the one after it
        ytShortStep(app, s_shortDir);
        return;
    }
    shortsLeave(app);  // (the status says why)
}

static void shortsStartAt(App& app, YtList& l, size_t i, int dir);
// A skip while a Short loads: the load is canceled and this one starts once the canceled load has let go of the
// player (s_canceled empty: both would use it at once); its picture is shown meanwhile and more skips go on from it.
static bool s_shortSkipPending = false;

// Shorts: the next (dir 1) or the one before (-1) in the list it was played from.
static void ytShortStep(App& app, int dir) {
    const bool inPlayer = app.view == View::Playing;
    if (s_yt.empty()) {
        if (inPlayer) stopPlayback(app, "");
        return;
    }
    YtList& l = s_yt.back();
    size_t i = l.cursor;
    bool found = false;
    for (;;) {
        if (dir > 0 ? i + 1 >= l.rows.size() : i == 0) break;
        i += dir;
        if (ytPlayable(l.rows[i])) {
            found = true;
            break;
        }
    }
    if (!found && dir > 0) {  // past the end: more Shorts come (the feed never ends), then on to the next by itself
        shortsMore(app, l);
        s_shortWantNext = true;
        if (inPlayer) showToast(app, "More Shorts coming...");
        return;
    }
    if (!found) {
        std::string msg = dir > 0 ? (l.next.empty() ? "That was the last one." : "Loading more Shorts, try again in a moment.")
                                  : "That was the first one.";
        if (dir > 0 && !l.next.empty()) ytLoad(app, true);
        if (inPlayer && s_player.isOpen() && !s_player.ended()) {
            showToast(app, msg);
            return;
        }
        if (inPlayer) {
            s_ytShorts = false;
            stopPlayback(app, msg);
            return;
        }
        app.status = msg;
        s_ytShorts = false;
        return;
    }
    shortsStartAt(app, l, i, dir);
}

// Start the Short at row i (the player stays on screen with its picture while it loads).
static void shortsStartAt(App& app, YtList& l, size_t i, int dir) {
    const bool inPlayer = app.view == View::Playing;
    s_shortSkipPending = false;
    l.cursor = i;
    s_shortWantNext = false;
    if (l.cursor + 4 >= l.rows.size()) shortsMore(app, l);  // more before the end comes
    if (inPlayer) {
        saveSettingsIfChanged(app);
        s_player.close();
        pchelper::setActive("");
        app.optionsOpen = app.seekDrag = false;
        app.picker = 0;
        app.lastSubChoice = -1;
        s_shortSwitching = true;
        s_shortDir = dir;
        s_shortNext = l.rows[i].item;
    }
    s_shortLike = 0;
    ytPlay(app, l.rows[i].item, false, true);
    if (inPlayer) {
        if (s_job) s_job->quiet = true;  // just the spinner over the coming Short's picture
        else shortsLeave(app);           // refused (the status says why)
    }
    shortsPrefetch(l, i, dir >= 0 ? 1 : -1);
}

static void shortsLike(App& app) {
    if (!ytapi::signedIn()) {
        showToast(app, "Sign in to like (YouTube > Account)");
        return;
    }
    if (s_ytShortJob) return;
    std::string id = app.current.id.compare(0, 3, "yt:") == 0 ? app.current.id.substr(3) : app.current.id;
    int how = s_shortLike > 0 ? 0 : 1;
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    s_shortLike = how;  // shown at once; put back if it fails
    if (how) s_popKind = 1, s_popAt = osGetTime(), s_popX = s_popY = -1;  // (a heart pops up on the video)
    std::string cur = app.current.id;
    startJob(s_ytShortJob, "YouTube like", [r, id, how] { r->ok = ytapi::like(id, how, r->err); },
             [r, &app, how, cur](bool canceled) {
                 if (!canceled && app.current.id == cur) {
                     if (!r->ok) s_shortLike = how ? 0 : 1, showToast(app, "Couldn't like: " + r->err);
                     else showToast(app, how ? "Liked" : "Like taken back");
                 }
                 delete r;
             }) || (delete r, s_shortLike = how ? 0 : 1, false);
}

// ---- Shorts touch gestures (Settings > Shorts touch gestures, on unless turned off) ----
// On the bottom screen: swipe up = next, swipe down = the one before, tap = pause / play, double tap = like; a drag
// along the bar at the bottom moves through the Short. The help card shows the ones not used yet, until each has
// been used once (kept on the SD card; Settings can show it again).
static int s_gestureLearned = -1;  // bits: 1 swipe up, 2 swipe down, 4 tap, 8 double tap; -1 = not read yet
static const char* kGestureFile = "/gestures.txt";
static int gestureLearned() {
    if (s_gestureLearned < 0) s_gestureLearned = atoi(storage::readFile(std::string(storage::kDir) + kGestureFile).c_str()) & 15;
    return s_gestureLearned;
}
static void gestureUsed(int bit) {
    if (gestureLearned() & bit) return;
    s_gestureLearned |= bit;
    storage::writeFile(std::string(storage::kDir) + kGestureFile, std::to_string(s_gestureLearned) + "\n");
}
static void gestureHelpReset() {
    s_gestureLearned = 0;
    storage::writeFile(std::string(storage::kDir) + kGestureFile, "0\n");
}

struct ShortsTouch {
    bool on = false, scrub = false;
    float sx = 0, sy = 0, lx = 0, ly = 0;
    u64 t0 = 0;
    u64 tapAt = 0;  // a tap waiting to see whether a second one comes (a double tap)
    float tapX = 0, tapY = 0;
    float vy = 0;   // the finger's speed up/down (pixels a frame, smoothed): a quick flick goes on even if short
};
static ShortsTouch s_st;
static const float kShortsBarH = 34;  // the bar at the bottom of the Shorts bottom screen

// The swipe on the video: the Short follows the finger up or down with the next one (or the one before) coming in
// behind it, as on the phone. Let go past a quarter of the screen (or flicked) and it slides on; else it slides
// back (cancelled). off: how far the top screen's picture is moved (negative: up, the next one coming).
struct ShortsSlide {
    float off = 0;
    bool drag = false, anim = false;
    int commit = 0;  // sliding on to the next (1) or the one before (-1); 0 = back
};
static ShortsSlide s_slide;
static float topHeight() { return portrait() ? 400.0f : 240.0f; }
static float topWidth() { return portrait() ? 240.0f : 400.0f; }
static float bottomHeight() { return portrait() ? 320.0f : 240.0f; }
static float bottomWidth() { return portrait() ? 240.0f : 320.0f; }

// ---- the cursor ---- A stick set to "cursor" (Settings > Navigation) moves a pointer over the bottom screen; while
// it shows, A is a tap where it points (held: a held finger, so dragging works too: the touch handlers see an
// ordinary touch). The D-pad, L/R/ZL/ZR, the touch screen or a scrolling stick hide it; moving it shows it again.
static bool s_cursorOn = false, s_cursorPress = false;
static int s_pressKind = 0;  // A held under the cursor: 1 a finger (fake touch), 2 a click when let go (top screen)
static float s_pressX = 0, s_pressY = 0;
struct YtList;
static bool ytPagedNow();  // YouTube's page runs across both screens (its touches take the top one's too)
static bool pageAcrossScreens(App& app) {
    if (app.dropdown.open || kb_active()) return false;
    if (app.view == View::YouTube) return ytPagedNow();
    return (app.view == View::Home || (tabView(app) && app.screen.grid)) && pageOnBottom();
}

// D-pad repeat that speeds up the longer a direction is held: the first repeat after 350 ms, then every 110 ms,
// halving every 0.7 s held, down to every frame.
static void dpadRepeat(u32 down, u32 held, u32& repeat) {
    static const u32 bits[4] = {KEY_DUP, KEY_DDOWN, KEY_DLEFT, KEY_DRIGHT};
    static u64 since[4], next[4];
    const u64 now = osGetTime();
    repeat &= ~(KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT);
    for (int k = 0; k < 4; ++k) {
        const u32 b = bits[k];
        if (down & b) {
            repeat |= b;
            since[k] = now, next[k] = now + 350;
        } else if ((held & b) && now >= next[k]) {
            repeat |= b;
            const float heldFor = (float)(now - since[k]);
            const float every = std::max(16.0f, 110.0f * powf(0.5f, std::max(0.0f, heldFor - 350) / 700.0f));
            next[k] = now + (u64)every;
        }
    }
}
static float s_cursorX = 160, s_cursorY = 120;

// Where the two screens are, side by side as they're held (the cursor's own frame): x, y of each one's top left.
static void screenOrigins(float& tx, float& ty, float& bx, float& by) {
    if (portrait()) {  // the top screen left of the bottom one (turned left), or right of it (turned right)
        const bool topRight = s_rot == 3;
        tx = topRight ? 240 : 0, ty = 0;
        bx = topRight ? 0 : 240, by = 40;
    } else if (s_rot == 2) {  // upside down: the bottom screen is above
        bx = 40, by = 0, tx = 0, ty = 240;
    } else {
        tx = 0, ty = 0, bx = 40, by = 240;
    }
}
static bool cursorOnTop() {
    float tx, ty, bx, by;
    screenOrigins(tx, ty, bx, by);
    return !(s_cursorX >= bx && s_cursorX < bx + bottomWidth() && s_cursorY >= by && s_cursorY < by + bottomHeight());
}

// A click on the page (the Board or a poster grid) drawn on the top screen, at the page's (cx, cy): the title
// there is picked and opened.
static bool pageClick(App& app, float cx, float cy, u32& down) {
    if (app.view == View::Home) {
        int r = rowAt(app, cy);
        if (r < 0 || (size_t)r >= app.board.size()) return false;
        BoardRow& row = app.board[r];
        if (!row.loaded || row.items.empty()) return false;
        app.chip = -1;
        if (row.banner) {
            if (bannerPair() && cx - kBoardX >= kBannerSlot - 8) row.col = (row.col + 1) % std::min(row.items.size(), kBannerMax);
            app.boardRow = r;
            s_selHidden = false;
            down |= KEY_A;
            return true;
        }
        float py = cy - rowTop(app, r) - 18;
        if (py < 0 || py > kBoardPosterH + 14) return false;
        int i = (int)floorf((cx - kBoardX) / kBoardColW + row.scroll);
        float within = cx - (kBoardX + (i - row.scroll) * kBoardColW);
        if (i < 0 || (size_t)i >= row.items.size() || within > kBoardPosterW) return false;
        if ((size_t)r == app.boardRow && (size_t)i == row.col && !s_selHidden) {  // (picked already: opened)
            down |= KEY_A;
            return true;
        }
        s_selHidden = false;
        app.boardRow = r;
        row.col = i, row.lastCol = i;
        s_page.lastSel = std::to_string(app.boardRow) + ":" + std::to_string(row.col);
        return true;
    }
    if (!(tabView(app) && app.screen.grid)) return false;
    Screen& sc = app.screen;
    int r = (int)floorf((cy - kGridY) / kCellH), c = (int)floorf((cx - kGridX) / kCellW);
    float py = cy - (kGridY + r * kCellH);
    if (r < 0 || c < 0 || c >= kGridCols || py > kPosterH + 14) return false;
    size_t idx = (size_t)r * kGridCols + c;
    if (idx >= sc.rows.size()) return false;
    app.chip = -1;
    if (idx == sc.cursor && !s_selHidden) {
        down |= KEY_A;
        return true;
    }
    s_selHidden = false;
    sc.cursor = idx;
    s_page.lastSel = std::to_string(idx);
    return true;
}

// A click on the top screen at (x, y) as it's seen: what's drawn there (TopHit), else the page under it; while
// playing, A as usual (pause).
static void topClick(App& app, float x, float y, u32& down) {
    for (size_t i = s_topHits.size(); i-- > 0;) {
        const TopHit& h = s_topHits[i];
        if (x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h) {
            std::function<bool(App&)> act = h.act;  // (it may change what's drawn)
            if (act(app)) down |= KEY_A;
            return;
        }
    }
    if (app.view == View::Playing) {
        down |= KEY_A;
        return;
    }
    pageClick(app, x + topPageX(), y + s_page.scroll, down);
}

static void cursorInput(App& app, u32& down, u32& held, u32& repeat) {
    s_cal[0][0] = 0;  // (from the settings, each frame: the calibration page may have changed them)
    for (int k = 0; k < 2; ++k) {
        const std::string& c = k ? app.settings.calCstick : app.settings.calCircle;
        int* v = s_cal[k];
        if (c.empty() || sscanf(c.c_str(), "%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
            for (int i = 0; i < 6; ++i) v[i] = 0;
    }
    const bool old = applog::oldConsole();
    const int cp = old ? 0 : app.settings.circlePad % 3, cs = old ? 0 : app.settings.cStick % 3;
    s_circleScrolls = cp == 0, s_cstickScrolls = cs == 0;
    const u32 cpadBits = KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT;
    const u32 cstickBits = KEY_CSTICK_UP | KEY_CSTICK_DOWN | KEY_CSTICK_LEFT | KEY_CSTICK_RIGHT;
    const u32 off = (cp ? cpadBits : 0) | (cs ? cstickBits : 0);
    down &= ~off, held &= ~off, repeat &= ~off;
    // the cursor's sticks (read as the screens are turned)
    float mx = 0, my = 0;
    for (int k = 0; k < 2; ++k) {
        if ((k == 0 ? cp : cs) != 1) continue;
        circlePosition c;
        stickRead(k, c);
        turnStick(c);
        float d = sqrtf((float)c.dx * c.dx + (float)c.dy * c.dy);
        if (d < 18) continue;
        float v = std::min(1.0f, (d - 18) / 130.0f);
        float speed = (0.6f + 7.5f * v * v) * (app.settings.cursorSpeed / 5.0f);  // (slow near the middle for small moves)
        mx += c.dx / d * speed, my -= c.dy / d * speed;
    }
    float tx, ty, bx, by;
    screenOrigins(tx, ty, bx, by);
    const float tw = topWidth(), th = topHeight(), bw = bottomWidth(), bh = bottomHeight();
    auto inTop = [&](float x, float y) { return x >= tx && x < tx + tw && y >= ty && y < ty + th; };
    auto inBottom = [&](float x, float y) { return x >= bx && x < bx + bw && y >= by && y < by + bh; };
    if (!inTop(s_cursorX, s_cursorY) && !inBottom(s_cursorX, s_cursorY))  // (screens turned: back on the bottom one)
        s_cursorX = bx + bw / 2, s_cursorY = by + bh / 2;
    if (mx != 0 || my != 0) {
        float nx = s_cursorX + mx, ny = s_cursorY + my;
        if (!inTop(nx, ny) && !inBottom(nx, ny)) {  // past an edge: kept on the screen it's on
            const bool top = inTop(s_cursorX, s_cursorY);
            const float x0 = top ? tx : bx, y0 = top ? ty : by, w = top ? tw : bw, h = top ? th : bh;
            nx = std::max(x0, std::min(x0 + w - 1, nx));
            ny = std::max(y0, std::min(y0 + h - 1, ny));
        }
        s_cursorX = nx, s_cursorY = ny;
        s_cursorOn = true;
        s_bottomBusyUntil = osGetTime() + 600;  // (the Old 3DS redraws the bottom screen at once while it moves)
    }
    if (!s_cursorPress) {  // other ways of moving about hide it
        circlePosition c;
        bool scrolled = false;
        if (cp == 0) stickRead(0, c), scrolled = scrolled || abs(c.dx) > 40 || abs(c.dy) > 40;
        if (cs == 0) stickRead(1, c), scrolled = scrolled || abs(c.dx) > 40 || abs(c.dy) > 40;
        if (scrolled || (down & (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT | KEY_L | KEY_R | KEY_ZL | KEY_ZR | KEY_TOUCH)))
            s_cursorOn = false;
    }
    if (cp != 1 && cs != 1) s_cursorOn = false;
    // A: as a finger. On the bottom screen, and on a page that runs across both screens (the Board, a poster grid,
    // YouTube's lists), a held finger where it points: a drag scrolls, letting go picks (it may lie on the top
    // screen, and the drag carries over the edge). On what the top screen alone has (tabs, chips, a dropdown, a
    // list), the click comes when A is let go over the same spot. While playing: A as usual.
    if (s_pressKind == 0 && s_cursorOn && (down & KEY_A) && !(held & KEY_TOUCH)) {
        const bool top = cursorOnTop();
        const float x = s_cursorX - tx, y = s_cursorY - ty;
        const TopHit* hit = nullptr;
        if (top)
            for (size_t i = s_topHits.size(); i-- > 0 && !hit;)
                if (x >= s_topHits[i].x && x < s_topHits[i].x + s_topHits[i].w && y >= s_topHits[i].y && y < s_topHits[i].y + s_topHits[i].h)
                    hit = &s_topHits[i];
        if (!top || (!(hit && hit->button) && pageAcrossScreens(app))) s_pressKind = 1;
        else if (app.view == View::Playing && !hit) s_pressKind = 0;  // (A: pause, as usual)
        else s_pressKind = 2;
        s_pressX = s_cursorX, s_pressY = s_cursorY;
    }
    s_cursorPress = s_pressKind != 0;
    if (s_pressKind == 1) {
        if (held & KEY_A) {
            applog::fakeTouch(true, s_cursorX - bx, s_cursorY - by);  // (off the bottom screen too: exact)
            if (down & KEY_A) down = (down & ~KEY_A) | KEY_TOUCH;
            held = (held & ~KEY_A) | KEY_TOUCH;
            repeat &= ~KEY_A;
        } else {  // lifted
            s_pressKind = 0;
            applog::fakeTouch(false);
        }
    } else if (s_pressKind == 2) {
        down &= ~KEY_A, repeat &= ~KEY_A;
        if (held & KEY_A) {
            held &= ~KEY_A;
        } else {  // let go: a click, if still about where it was pressed
            s_pressKind = 0;
            if (fabsf(s_cursorX - s_pressX) < 10 && fabsf(s_cursorY - s_pressY) < 10) topClick(app, s_pressX - tx, s_pressY - ty, down);
        }
    }
    s_cursorPress = s_pressKind != 0;
}

// ---- Calibrate the sticks: 1 let go (the centre is measured while they rest), A; 2 round the edges (the reach each
// way), A saves. Readings as the system gives them, before any calibration. B: back; X (step 1): clear the
// calibration.
struct CalTool {
    bool open = false;
    int step = 0;
    float mid[2][2] = {{0, 0}, {0, 0}};
    int lo[2][2], hi[2][2];  // [stick][x, y]
    std::string msg;
};
static CalTool s_calTool;
static void calOpen() {
    s_calTool = CalTool();
    s_calTool.open = true;
    circlePosition c;
    for (int k = 0; k < 2; ++k) {
        if (k == 0) hidCircleRead(&c);
        else hidCstickRead(&c);
        s_calTool.mid[k][0] = c.dx, s_calTool.mid[k][1] = c.dy;
    }
}

static void calInput(App& app, u32 down) {
    CalTool& t = s_calTool;
    circlePosition c[2];
    hidCircleRead(&c[0]);
    hidCstickRead(&c[1]);
    if (t.step == 0) {
        for (int k = 0; k < 2; ++k)  // (the centre: an average while they rest)
            t.mid[k][0] += (c[k].dx - t.mid[k][0]) * 0.1f, t.mid[k][1] += (c[k].dy - t.mid[k][1]) * 0.1f;
        if (down & KEY_B) t.open = false;
        if (down & KEY_X) {
            app.settings.calCircle.clear(), app.settings.calCstick.clear();
            app.settingsDirty = true;
            t.msg = "Calibration cleared: the sticks read as the system gives them.";
        }
        if (down & KEY_A) {
            t.step = 1;
            t.msg.clear();
            for (int k = 0; k < 2; ++k)
                for (int a = 0; a < 2; ++a) t.lo[k][a] = t.hi[k][a] = (int)lroundf(t.mid[k][a]);
        }
        return;
    }
    for (int k = 0; k < 2; ++k) {
        t.lo[k][0] = std::min(t.lo[k][0], (int)c[k].dx), t.hi[k][0] = std::max(t.hi[k][0], (int)c[k].dx);
        t.lo[k][1] = std::min(t.lo[k][1], (int)c[k].dy), t.hi[k][1] = std::max(t.hi[k][1], (int)c[k].dy);
    }
    if (down & KEY_B) {
        t.step = 0;
        return;
    }
    if (down & KEY_A) {
        int saved = 0;
        for (int k = 0; k < 2; ++k) {
            const int mx = (int)lroundf(t.mid[k][0]), my = (int)lroundf(t.mid[k][1]);
            // (a stick not turned round, or none: the C-stick on an Old 3DS: left as it was)
            if (t.hi[k][0] - mx < 50 || mx - t.lo[k][0] < 50 || t.hi[k][1] - my < 50 || my - t.lo[k][1] < 50) continue;
            char buf[96];
            snprintf(buf, sizeof buf, "%d,%d,%d,%d,%d,%d", mx, my, t.lo[k][0], t.hi[k][0], t.lo[k][1], t.hi[k][1]);
            (k ? app.settings.calCstick : app.settings.calCircle) = buf;
            ++saved;
            applog::log("sticks: %s calibrated: %s", k ? "C-stick" : "Circle Pad", buf);
        }
        app.settingsDirty = true;
        t.open = false;
        showToast(app, saved ? "Sticks calibrated" : "Nothing saved: turn each stick all the way round its edge");
        showSettings(app);
    }
}

static void drawCalTool() {
    const CalTool& t = s_calTool;
    sceneBegin(s_bottom);
    const float W = bottomWidth(), H = bottomHeight(), z = 0.99f;
    C2D_DrawRectSolid(0, 0, z, W, H, kBg);
    textZ("Calibrate the sticks", 8, 4, 0.5f, kText, z + 0.001f);
    const char* say = t.step == 0 ? "1. Let go of the sticks. Then press A.\n[B] back   [X] clear the calibration"
                                  : "2. Turn each stick all the way round its edge, two or three times. Then press A to save.\n[B] back";
    textZ(say, 8, 22, 0.42f, kDim, z + 0.001f, W - 16);
    const bool two = !applog::oldConsole();
    circlePosition c[2];
    hidCircleRead(&c[0]);
    hidCstickRead(&c[1]);
    for (int k = 0; k < (two ? 2 : 1); ++k) {
        const float r = 44, cx = two ? (k ? W * 0.75f : W * 0.25f) : W / 2, cy = H - r - 34;
        C2D_DrawCircleSolid(cx, cy, z + 0.001f, r + 2, kDim);
        C2D_DrawCircleSolid(cx, cy, z + 0.002f, r, kSel);
        textCentered(k ? "C-stick" : "Circle Pad", cx, cy + r + 6, 0.42f, kText, z + 0.003f);
        // as read (dim), and as calibrated now (lit)
        const float sc = r / 156.0f;
        C2D_DrawCircleSolid(cx + c[k].dx * sc, cy - c[k].dy * sc, z + 0.003f, 4, kDim);
        circlePosition m = c[k];
        calibrate(m, s_cal[k]);
        C2D_DrawCircleSolid(cx + m.dx * sc, cy - m.dy * sc, z + 0.004f, 4, kGlow);
        if (t.step == 1) {  // the reach found so far
            const float x0 = cx + t.lo[k][0] * sc, x1 = cx + t.hi[k][0] * sc, y0 = cy - t.hi[k][1] * sc, y1 = cy - t.lo[k][1] * sc;
            C2D_DrawRectSolid(x0, y0, z + 0.0025f, x1 - x0, 1, kGood);
            C2D_DrawRectSolid(x0, y1, z + 0.0025f, x1 - x0, 1, kGood);
            C2D_DrawRectSolid(x0, y0, z + 0.0025f, 1, y1 - y0, kGood);
            C2D_DrawRectSolid(x1, y0, z + 0.0025f, 1, y1 - y0, kGood);
        }
        char v[40];
        snprintf(v, sizeof v, "%d, %d", c[k].dx, c[k].dy);
        textCentered(v, cx, cy - r - 16, 0.38f, kDim, z + 0.003f);
    }
    if (!t.msg.empty()) textZ(t.msg, 8, 62, 0.4f, kGood, z + 0.001f, W - 16);
}

static void drawArrow(float x, float y) {
    const float z = 0.998f;
    const u32 edge = C2D_Color32(0, 0, 0, 0xFF), fill = s_cursorPress ? C2D_Color32(0xC8, 0xC8, 0xC8, 0xFF) : C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF);
    C2D_DrawTriangle(x - 1.5f, y - 2.5f, edge, x - 1.5f, y + 17.5f, edge, x + 13, y + 12.5f, edge, z);
    C2D_DrawLine(x + 3, y + 10, edge, x + 8, y + 20, edge, 4.5f, z);
    C2D_DrawTriangle(x, y, fill, x, y + 14, fill, x + 10, y + 11, fill, z + 0.001f);
    C2D_DrawLine(x + 3, y + 10, fill, x + 7.5f, y + 19, fill, 2.2f, z + 0.001f);
}

// The arrow (its tip at the cursor) on each screen it reaches: crossing between them, part on each.
static void drawCursor(bool bottomToo) {
    if (!s_cursorOn) return;
    float tx, ty, bx, by;
    screenOrigins(tx, ty, bx, by);
    const float x0 = s_cursorX - 3, x1 = s_cursorX + 15, y0 = s_cursorY - 4, y1 = s_cursorY + 23;  // its size
    auto reaches = [&](float ox, float oy, float w, float h) { return x1 > ox && x0 < ox + w && y1 > oy && y0 < oy + h; };
    if (reaches(tx, ty, topWidth(), topHeight())) {
        sceneBegin(s_top);
        drawArrow(s_cursorX - tx, s_cursorY - ty);
        if (s_stereoNow) {  // (3D: the right eye too)
            sceneBegin(s_topRight);
            drawArrow(s_cursorX - tx, s_cursorY - ty);
        }
    }
    if (bottomToo && reaches(bx, by, bottomWidth(), bottomHeight())) {
        sceneBegin(s_bottom);
        drawArrow(s_cursorX - bx, s_cursorY - by);
    }
}

static void shortsPop(int kind, float x = -1, float y = -1) { s_popKind = kind, s_popAt = osGetTime(), s_popX = x, s_popY = y; }

// Up/Down and swipes: slide on to it (the list has it) or straight to ytShortStep (past the end: more come).
static void shortsGo(App& app, int dir) {
    ytapi::Item n;
    if (s_shortSwitching || s_slide.anim || !shortsNeighbor(dir, n)) {
        if (!s_slide.anim) ytShortStep(app, dir);
        return;
    }
    s_slide.anim = true, s_slide.commit = dir;
}

// Every frame: the slide moves on; the next Short asked for past the end starts once more have come.
static void shortsTick(App& app) {
    if (s_slide.anim && !s_slide.drag) {
        float target = s_slide.commit ? -s_slide.commit * topHeight() : 0;
        s_slide.off += (target - s_slide.off) * 0.32f;
        if (fabsf(target - s_slide.off) < 3) {
            int d = s_slide.commit;
            s_slide = ShortsSlide();
            if (d) ytShortStep(app, d);  // (its picture is where the slide left it: full screen)
        }
    }
    if (s_shortWantNext && !s_yt.empty() && !s_shortSwitching) {
        YtList& l = s_yt.back();
        ytapi::Item n;
        static u64 retryAt = 0;
        if (shortsNeighbor(1, n)) {
            s_shortWantNext = false;
            shortsGo(app, 1);
        } else if (!l.loading && !s_ytJob && osGetTime() >= retryAt) {
            if (!l.error.empty()) showToast(app, "Couldn't get more Shorts (" + l.error + "), trying again");
            retryAt = osGetTime() + 4000;
            shortsMore(app, l);
        }
    }
}

static void shortsPause(App& app) {
    s_player.togglePause();
    app.osdUntil = osGetTime() + 3000;
    shortsPop(s_player.paused() ? 2 : 3);
}

static void shortsSkip(App& app, int dir) {
    if (s_yt.empty()) return;
    YtList& l = s_yt.back();
    size_t i = l.cursor;
    bool found = false;
    while (!(dir > 0 ? i + 1 >= l.rows.size() : i == 0)) {
        i += dir;
        if (ytPlayable(l.rows[i])) {
            found = true;
            break;
        }
    }
    if (!found) {
        if (dir > 0) shortsMore(app, l), showToast(app, "More Shorts coming...");
        else showToast(app, "That was the first one.");
        return;
    }
    cancelJob();  // (doesn't wait: the canceled load ends in the background, its result unused)
    l.cursor = i;
    s_shortSwitching = true;
    s_shortDir = dir;
    s_shortNext = l.rows[i].item;
    app.current.name = s_shortNext.title;
    s_shortLike = 0;
    s_shortSkipPending = true;
    if (l.cursor + 4 >= l.rows.size()) shortsMore(app, l);
}

// While a Short loads: Up/Down and swipes skip on (the rest waits for it).
static void shortsLoadingInput(App& app, u32 down, u32 held) {
    if (down & (KEY_UP | KEY_CSTICK_UP)) return shortsSkip(app, -1);
    if (down & (KEY_DOWN | KEY_CSTICK_DOWN)) return shortsSkip(app, 1);
    if (!app.settings.gestures) return;
    ShortsTouch& g = s_st;
    touchPosition t = {};
    if (down & KEY_TOUCH) {
        applog::readTouch(t);
        g = ShortsTouch{true, false, (float)t.px, (float)t.py, (float)t.px, (float)t.py, osGetTime(), 0, 0, 0, 0};
        s_slide = ShortsSlide();
    } else if (g.on && (held & KEY_TOUCH)) {
        applog::readTouch(t);
        g.vy = g.vy * 0.5f + ((float)t.py - g.ly) * 0.5f;
        g.lx = t.px, g.ly = t.py;
        const float dy = g.ly - g.sy;
        if (fabsf(dy) > 8) s_slide.drag = true;
        if (s_slide.drag) s_slide.off = std::max(-topHeight(), std::min(topHeight(), dy * topHeight() / bottomHeight()));
    } else if (g.on) {
        g.on = false;
        const float off = s_slide.off;
        s_slide = ShortsSlide();
        if (off == 0) return;
        const int dir = off < 0 ? 1 : -1;
        const bool flick = fabsf(g.vy) > 5 && (g.vy < 0) == (dir > 0);
        if (fabsf(off) > topHeight() * 0.25f || flick) shortsSkip(app, dir);
    }
}

// The Shorts controls (all keys but B, SELECT and the lock, handled before). Turned or not, Up/Down are as seen.
// ---- a Short's comments: a panel over the Shorts bottom screen, the Short playing on above. The bubble under the
// like mark opens it; Up/Down / the sticks scroll, B or x closes it; signed in, Write posts one. Its loads use
// s_ytChatJob (a live's chat never runs in Shorts).
struct ShortsComments {
    bool open = false, loading = false;
    std::string videoId, next, createParams, error;
    std::vector<ytapi::Comment> items;
    float scroll = 0;  // pixels down the list
    // A comment's replies (the video's comments panel, A on a comment: user): items[0] is the comment itself, its
    // replies after it; B goes back to the comments as they were.
    std::string repliesTok;  // "" = the video's comments
    struct Back {
        std::vector<ytapi::Comment> items;
        std::string next;
        float scroll = 0;
        int cursor = -1;
    } back;
};
static ShortsComments s_sc;
static bool shortsCommentsShown() { return s_sc.open; }
static float s_scBubbleX = -1, s_scBubbleY = -1;  // the comments' bubble as last drawn (its top left)
static float s_scListH = 0;  // the list's drawn height (scroll limit)

static void shortsCommentsLoad(App& app, bool more) {
    if (s_ytChatJob || (more && s_sc.next.empty())) return;
    struct R {
        ytapi::Comments c;
        bool ok = false;
    };
    R* r = new R();
    const std::string id = s_sc.videoId, tok = s_sc.repliesTok, cont = more ? s_sc.next : tok;
    s_sc.loading = true;
    startJob(s_ytChatJob, "YouTube comments", [r, id, cont] { r->ok = ytapi::comments(id, r->c, cont); },
             [r, id, tok, more](bool canceled) {
                 if (!canceled && s_sc.videoId == id && s_sc.repliesTok != tok) s_sc.loading = false;  // (left meanwhile)
                 else if (!canceled && s_sc.videoId == id) {
                     s_sc.loading = false;
                     if (r->ok) {
                         if (!more) s_sc.items.resize(tok.empty() ? 0 : std::min<size_t>(1, s_sc.items.size()));  // (replies: the comment stays)
                         for (ytapi::Comment& c : r->c.items) s_sc.items.push_back(std::move(c));
                         s_sc.next = r->c.next;
                         if (!r->c.createParams.empty()) s_sc.createParams = r->c.createParams;
                         s_sc.error.clear();
                     } else {
                         s_sc.error = r->c.error;
                     }
                 }
                 delete r;
             }) || (delete r, s_sc.loading = false, false);
}

static void shortsCommentsOpen(App& app) {
    const std::string id = app.current.id.compare(0, 3, "yt:") == 0 ? app.current.id.substr(3) : "";
    if (id.empty()) return;
    if (s_sc.videoId != id) s_sc = ShortsComments(), s_sc.videoId = id;
    s_sc.open = true;
    if (s_sc.items.empty() && !s_sc.loading) shortsCommentsLoad(app, false);
}

static void shortsCommentsWrite(App& app) {
    askText("Your comment", 300, "", [=](App& app, const std::string& msg) {
        if (msg.empty()) return;
        if (s_ytShortJob) {
            showToast(app, "Still busy, try again in a moment");
            return;
        }
        struct R {
            bool ok = false;
            std::string err;
        };
        R* r = new R();
        const std::string params = s_sc.createParams, id = s_sc.videoId;
        startJob(s_ytShortJob, "YouTube comment", [r, params, msg] { r->ok = ytapi::postComment(params, msg, r->err); },
                 [r, &app, id](bool canceled) {
                     if (!canceled) showToast(app, r->ok ? "Comment posted" : "Couldn't post it: " + r->err);
                     if (!canceled && r->ok && s_sc.videoId == id) shortsCommentsLoad(app, false);
                     delete r;
                 }) || (delete r, false);
    });
}

// The panel's buttons (bottom-screen coordinates as seen): x at the top right, Write at the bottom.
static const float kScHead = 24, kScFoot = 28;
static bool shortsCommentsTouch(App& app, float px, float py) {
    const float W = s_W, H = s_H;
    if (py < kScHead && px > W - 40) {
        s_sc.open = false;
        return true;
    }
    if (py > H - kScFoot && !s_sc.createParams.empty() && ytapi::signedIn()) {
        shortsCommentsWrite(app);
        return true;
    }
    return true;  // (over the panel: no tap reaches the Short)
}

static void shortsCommentsInput(App& app, u32 down, u32 held) {
    if (down & KEY_B) {
        s_sc.open = false;
        return;
    }
    float step = 0;
    if (held & (KEY_DUP | KEY_CSTICK_UP)) step -= 6;
    if (held & (KEY_DDOWN | KEY_CSTICK_DOWN)) step += 6;
    circlePosition cp;
    hidCircleRead(&cp);
    if (abs(cp.dy) > 20) step -= cp.dy / 16.0f;
    s_sc.scroll = std::max(0.0f, std::min(std::max(0.0f, s_scListH - (s_H - kScHead - kScFoot)), s_sc.scroll + step));
    if (down & KEY_TOUCH) {
        touchPosition t;
        applog::readTouch(t);
        shortsCommentsTouch(app, t.px, t.py);
    }
}

static void drawShortsComments(App& app) {
    const float W = s_W, H = s_H;
    C2D_DrawRectSolid(0, 0, 0.7f, W, H, kBg);
    std::string head = "Comments" + std::string(s_sc.loading ? "  (loading...)" : "");
    textZ(head, 8, 4, 0.48f, kText, 0.72f);
    textZ("x", W - 22, 2, 0.6f, kDim, 0.72f);
    // the list, scrolled; drawn inside the space between the head and the foot
    float y = kScHead - s_sc.scroll;
    const float top = kScHead, bottom = H - kScFoot;
    for (const ytapi::Comment& c : s_sc.items) {
        std::vector<std::string> lines = wrapLines(c.text, W - 16, 0.42f);
        const float h = 14 + lines.size() * 13 + 6;
        if (y + h > top && y < bottom) {
            std::string who = c.author + (c.age.empty() ? "" : "  " + c.age) + (c.likes.empty() ? "" : "  " + c.likes + " likes");
            if (y >= top) textZ(clip(who, (size_t)(W / 6)), 8, y, 0.38f, kGlow, 0.72f);
            for (size_t k = 0; k < lines.size(); ++k) {
                const float ly = y + 14 + k * 13;
                if (ly >= top && ly + 12 <= bottom) textZ(lines[k], 8, ly, 0.42f, kText, 0.72f);
            }
        }
        y += h;
    }
    s_scListH = y + s_sc.scroll - kScHead;
    if (s_sc.items.empty() && !s_sc.loading)
        textZ(s_sc.error.empty() ? "No comments." : s_sc.error, 8, kScHead + 4, 0.42f, kDim, 0.72f);
    // near the end: the next ones
    if (!s_sc.next.empty() && !s_sc.loading && s_sc.scroll + (bottom - top) > s_scListH - 60) shortsCommentsLoad(app, true);
    C2D_DrawRectSolid(0, 0, 0.71f, W, top, kBg);  // (rows scrolled up out of the list stay under the head)
    textZ(head, 8, 4, 0.48f, kText, 0.73f);
    textZ("x", W - 22, 2, 0.6f, kDim, 0.73f);
    C2D_DrawRectSolid(0, bottom, 0.71f, W, H - bottom, kBg);
    const bool canWrite = !s_sc.createParams.empty() && ytapi::signedIn();
    if (canWrite) {
        fx::roundRect(8, bottom + 3, 0.72f, W - 16, kScFoot - 6, 8, kBar);
        textCentered("Write a comment", W / 2, bottom + 6, 0.45f, kText, 0.73f);
    } else {
        hintFit("Up/Down scroll  [B] close" + std::string(ytapi::signedIn() ? "" : "  (sign in to write one)"), 8, bottom + 8, 0.38f, kDim);
    }
}

static void shortsInput(App& app, u32 down, u32 held, u32 repeat) {
    shortsTick(app);
    if (s_sc.open) {
        const std::string id = app.current.id.compare(0, 3, "yt:") == 0 ? app.current.id.substr(3) : "";
        if (s_sc.videoId != id || s_shortSwitching) s_sc.open = false;  // (another Short: closed)
        else {
            if (down & KEY_A) shortsPause(app);
            shortsCommentsInput(app, down, held);
            return;
        }
    }
    if ((down & KEY_TOUCH) && s_scBubbleY >= 0) {
        touchPosition t;
        applog::readTouch(t);
        if (t.px >= s_scBubbleX - 4 && t.px <= s_scBubbleX + 38 && t.py >= s_scBubbleY - 4 && t.py <= s_scBubbleY + 34) {
            shortsCommentsOpen(app);
            return;
        }
    }
    if (down & (KEY_UP | KEY_CSTICK_UP)) {
        shortsGo(app, -1);
        return;
    }
    if (down & (KEY_DOWN | KEY_CSTICK_DOWN)) {
        shortsGo(app, 1);
        return;
    }
    if (down & KEY_A) shortsPause(app);
    if (down & KEY_START) shortsLike(app);  // (like / take it back)
    if (down & KEY_X) {  // the bottom screen off / on, as for other videos
        app.bottomOff = !app.bottomOff;
        if (app.bottomOff) GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
        else GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    }
    if (down & KEY_Y) toggleSubtitles(app);
    double step = (repeat & KEY_LEFT) ? -5 : (repeat & KEY_RIGHT) ? 5 : 0;
    if (step != 0 && s_player.duration() > 0) {
        s_player.seek(std::max(0.0, s_player.position() + step));
        showToast(app, (step > 0 ? "+5 s  -> " : "-5 s  -> ") + clockText(s_player.position()));
    }
    if (repeat & (KEY_L | KEY_R)) {  // volume (Up/Down change the Short)
        s_player.setVolume(s_player.volume() + ((repeat & KEY_R) ? 0.1f : -0.1f));
        app.settings.volume = s_player.volume();
        app.settingsDirty = true;
        showToast(app, "Volume " + std::to_string((int)lround(s_player.volume() * 100)) + "%");
    }
    // touch: the bar at the bottom scrubs; elsewhere the gestures (when on)
    ShortsTouch& g = s_st;
    const u64 now = osGetTime();
    if (g.tapAt && now - g.tapAt > 280) {  // no second tap came: it was one tap
        g.tapAt = 0;
        shortsPause(app);
        gestureUsed(4);
    }
    touchPosition t = {};
    if (down & KEY_TOUCH) {
        applog::readTouch(t);
        ShortsTouch keep = g;
        g = ShortsTouch{true, false, (float)t.px, (float)t.py, (float)t.px, (float)t.py, now, keep.tapAt, keep.tapX, keep.tapY, 0};
        g.scrub = t.py >= bottomHeight() - kShortsBarH && s_player.duration() > 0;
        if (g.scrub) app.seekDrag = true;
        else if (s_slide.anim && app.settings.gestures) {  // caught while sliding: the finger takes it from there
            s_slide.drag = true;
            s_slide.commit = 0;
            g.sy = t.py - s_slide.off * bottomHeight() / topHeight();
        }
    } else if (g.on && (held & KEY_TOUCH)) {
        applog::readTouch(t);
        g.vy = g.vy * 0.5f + ((float)t.py - g.ly) * 0.5f;
        g.lx = t.px, g.ly = t.py;
        float dx = g.lx - g.sx, dy = g.ly - g.sy;
        if (!g.scrub && app.settings.gestures && !s_slide.drag && fabsf(dy) > 8 && fabsf(dy) > fabsf(dx) * 1.3f) {
            s_slide.drag = true, s_slide.anim = false, s_slide.commit = 0;
            g.tapAt = 0;
        }
        if (s_slide.drag) {  // the picture follows the finger (held back where there's nothing to come)
            float off = dy * topHeight() / bottomHeight();
            ytapi::Item n;
            if (!shortsNeighbor(off < 0 ? 1 : -1, n) || s_shortSwitching) off *= 0.3f;
            s_slide.off = std::max(-topHeight(), std::min(topHeight(), off));
        }
    } else if (g.on) {  // lifted
        g.on = false;
        if (g.scrub) return;  // (the player's code below jumps)
        if (!app.settings.gestures) return;
        float dx = g.lx - g.sx, dy = g.ly - g.sy;
        if (s_slide.drag) {
            s_slide.drag = false;
            s_slide.anim = true;
            const int dir = s_slide.off < 0 ? 1 : -1;
            const bool flick = fabsf(g.vy) > 5 && (g.vy < 0) == (dir > 0);
            const bool far = fabsf(s_slide.off) > topHeight() * 0.25f;
            ytapi::Item n;
            if ((far || flick) && !s_shortSwitching) {
                gestureUsed(dir > 0 ? 1 : 2);
                if (shortsNeighbor(dir, n)) s_slide.commit = dir;  // slides on
                else s_slide.commit = 0, ytShortStep(app, dir);    // (past the end: more come / the first one)
            } else {
                s_slide.commit = 0;  // not far enough: back where it was
            }
            return;
        }
        if (fabsf(dx) < 10 && fabsf(dy) < 10 && now - g.t0 < 400) {
            // where it was touched, on the video (the bottom screen's spot taken to the top screen's)
            float px = g.lx * topWidth() / bottomWidth(), py = g.ly * topHeight() / bottomHeight();
            if (g.tapAt && now - g.tapAt <= 280) {  // the second tap: a double tap
                g.tapAt = 0;
                gestureUsed(8);
                if (s_shortLike == 0) shortsLike(app);
                shortsPop(1, px, py);  // the heart where it was tapped (liked already: it just pops)
            } else {
                g.tapAt = now, g.tapX = px, g.tapY = py;
            }
        }
    }
    if (app.seekDrag) {
        if (held & KEY_TOUCH) {
            double frac = std::max(0.0, std::min(1.0, (g.lx - 12) / (double)(s_W - 24)));
            app.seekTo = frac * s_player.duration();
        } else {
            app.seekDrag = false;
            s_player.seek(app.seekTo);
        }
    }
}

// The Short on the top screen: moved by the slide, with the next one (or the one before) coming in behind it.
static void drawShortsVideo(App& app) {
    const float W = s_W, H = s_H, off = s_slide.off;
    auto picture = [&](const ytapi::Item& it, float y) {
        std::string th = PosterCache::big(it.thumb);
        s_posters.want({th});
        if (!s_posters.drawCover(th, 0, y, W, H, 0.1f)) s_posters.draw(it.thumb, 0, y, W, H, 0.1f);
    };
    if (s_shortSwitching) picture(s_shortNext, off);  // the next Short starting: its picture meanwhile
    else s_player.draw(0, off, W, H, (PictureMode)app.settings.pictureMode, (PictureFlip)app.settings.flip, app.settings.rotate);
    if (fabsf(off) > 0.5f) {
        ytapi::Item n;
        if (shortsNeighbor(off < 0 ? 1 : -1, n)) picture(n, off < 0 ? off + H : off - H);
        C2D_DrawRectSolid(0, off < 0 ? off + H - 1 : off - 1, 0.12f, W, 2, kBlack);  // (the seam)
    }
}

// The mark popping up on the Short: a heart (liked: where it was double-tapped), pause or play (a tap). It springs
// up, settles, and fades.
static void drawShortsPop() {
    if (!s_popKind) return;
    const float t = (osGetTime() - s_popAt) / 1000.0f;
    if (t > 0.8f) {
        s_popKind = 0;
        return;
    }
    const float s = t < 0.12f ? 0.5f + t / 0.12f * 0.75f : t < 0.22f ? 1.25f - (t - 0.12f) / 0.1f * 0.25f : 1.0f;
    const float a = t < 0.5f ? 1.0f : std::max(0.0f, 1 - (t - 0.5f) / 0.3f);
    float cx = s_popX < 0 ? s_W / 2 : std::max(30.0f, std::min(s_W - 30, s_popX));
    float cy = s_popY < 0 ? s_H / 2 : std::max(30.0f, std::min(s_H - 30, s_popY));
    const float z = 0.56f;
    if (s_popKind == 1) {  // a heart, rising a little as it fades
        cy -= t * 24;
        const u32 red = C2D_Color32(0xFF, 0x2D, 0x55, (u8)(255 * a)), shade = C2D_Color32(0, 0, 0, (u8)(90 * a));
        for (int k = 0; k < 2; ++k) {  // (a soft shadow, then the heart)
            const float r = 15 * s * (k ? 1 : 1.12f), ox = k ? 0 : 1.5f, oy = k ? 0 : 2.5f;
            const u32 c = k ? red : shade;
            C2D_DrawCircleSolid(cx - r * 0.55f + ox, cy - r * 0.25f + oy, z + k * 0.01f, r * 0.62f, c);
            C2D_DrawCircleSolid(cx + r * 0.55f + ox, cy - r * 0.25f + oy, z + k * 0.01f, r * 0.62f, c);
            C2D_DrawTriangle(cx - r * 1.13f + ox, cy + oy, c, cx + r * 1.13f + ox, cy + oy, c, cx + ox, cy + r * 1.3f + oy, c,
                             z + k * 0.01f);
        }
        return;
    }
    const float r = 26 * s;
    C2D_DrawCircleSolid(cx, cy, z, r, C2D_Color32(0, 0, 0, (u8)(140 * a)));
    const u32 w = C2D_Color32(0xFF, 0xFF, 0xFF, (u8)(240 * a));
    if (s_popKind == 2) {  // pause: two bars
        C2D_DrawRectSolid(cx - r * 0.38f, cy - r * 0.42f, z + 0.01f, r * 0.24f, r * 0.84f, w);
        C2D_DrawRectSolid(cx + r * 0.14f, cy - r * 0.42f, z + 0.01f, r * 0.24f, r * 0.84f, w);
    } else {  // play: a triangle
        C2D_DrawTriangle(cx - r * 0.3f, cy - r * 0.45f, w, cx - r * 0.3f, cy + r * 0.45f, w, cx + r * 0.5f, cy, w, z + 0.01f);
    }
}

// The Shorts bottom screen: its title and channel, a like mark, the bar along the bottom; the gesture help.
static void drawShortsBottom(App& app) {
    const float W = s_W, H = s_H, mid = W / 2;
    const ytapi::Item& it = s_shortSwitching ? s_shortNext : ytapi::Item();
    std::string title = s_shortSwitching ? it.title : app.current.name;
    std::string channel;
    if (!s_yt.empty() && s_yt.back().cursor < s_yt.back().rows.size()) channel = s_yt.back().rows[s_yt.back().cursor].item.channel;
    float y = 8;
    if (!channel.empty()) text(clip("@" + channel, (size_t)(W / 6.5f)), 8, y, 0.45f, kGlow), y += 18;
    std::vector<std::string> tl = wrapLines(title.empty() || title == "Short" ? "Short" : title, W - 16, 0.5f);
    for (size_t k = 0; k < tl.size() && k < 4; ++k, y += 16) text(tl[k], 8, y, 0.5f, kText);
    // like mark
    const float hx = W - 26, hy = y + 10;
    fx::roundRect(hx - 14, hy - 12, 0.4f, 34, 30, 8, s_shortLike ? kBar : kSel);
    C2D_DrawCircleSolid(hx - 3, hy - 1, 0.45f, 5, kText);
    C2D_DrawCircleSolid(hx + 5, hy - 1, 0.45f, 5, kText);
    C2D_DrawTriangle(hx - 8, hy + 1, kText, hx + 10, hy + 1, kText, hx + 1, hy + 11, kText, 0.45f);
    // the comments' bubble below it (a tap opens them)
    const float cy = hy + 24;
    s_scBubbleX = hx - 14, s_scBubbleY = cy;
    fx::roundRect(hx - 14, cy, 0.4f, 34, 30, 8, kSel);
    fx::roundRect(hx - 8, cy + 6, 0.45f, 22, 14, 4, kText);
    C2D_DrawTriangle(hx - 4, cy + 19, kText, hx + 4, cy + 19, kText, hx - 6, cy + 25, kText, 0.45f);
    // the bar
    double pos = s_player.position(), dur = s_player.duration();
    double shown = app.seekDrag ? app.seekTo : pos;
    float f = dur > 0 ? (float)std::max(0.0, std::min(1.0, shown / dur)) : 0;
    const float by = H - kShortsBarH + 14;
    fx::roundRect(12, by, 0.4f, W - 24, app.seekDrag ? 6 : 4, 2, kSel);
    if (dur > 0) fx::roundRect(12, by, 0.42f, std::max(4.0f, (W - 24) * f), app.seekDrag ? 6 : 4, 2, kBar);
    if (app.seekDrag) textCentered(clockText(app.seekTo), mid, by - 18, 0.45f, kText);
    // what the buttons do (the gestures have their card)
    hintFit("Up/Down next  [A] pause  [START] like  [X] screen off  [L]/[R] volume  [B] back", 6, by - 18 - (app.seekDrag ? 14 : 0), 0.38f, kDim);
    if (s_player.paused()) textCentered("Paused", mid, H / 2 + 10, 0.5f, kDim);
    // the gesture help: until each has been used once
    if (app.settings.gestures && gestureLearned() != 15) {
        static const char* const kHelp[4] = {"Swipe up: next Short", "Swipe down: the one before", "Tap: pause / play",
                                             "Double tap: like"};
        const float cw = W - 24, ch = 4 * 18 + 30, cx = 12, cy = std::max(y + 26, H / 2 - ch / 2);
        fx::glow(cx, cy, 0.6f, cw, ch, 10, kGlow, 0.4f);
        fx::roundRect(cx, cy, 0.62f, cw, ch, 10, fx::alpha(kSel, 0xF0));
        textZ("Touch gestures", cx + 10, cy + 6, 0.45f, kGlow, 0.64f);
        for (int k = 0; k < 4; ++k) {
            bool done = gestureLearned() & (1 << k);
            float ly = cy + 26 + k * 18;
            if (done) textZ("ok", cx + 10, ly, 0.4f, kGood, 0.64f);
            else C2D_DrawCircleSolid(cx + 16, ly + 7, 0.64f, 3, kText);
            textZ(kHelp[k], cx + 30, ly, 0.42f, done ? kDim : kText, 0.64f);
        }
    }
    if (s_sc.open && s_sc.videoId == (app.current.id.compare(0, 3, "yt:") == 0 ? app.current.id.substr(3) : "") && !s_shortSwitching)
        drawShortsComments(app);
}

// ---- input ----

static void ytOpenItem(App& app, const ytapi::Item& it) {
    YtList l;
    switch (it.kind) {
        case ytapi::Kind::Short:
            return ytPlay(app, it, false, true);
        case ytapi::Kind::Channel:
            l.kind = YtKind::Channel;
            l.title = it.title;
            break;
        case ytapi::Kind::Playlist:
            l.kind = YtKind::Playlist;
            l.title = it.title;
            break;
        default:
            l.kind = YtKind::Video;
            l.video = it;
            l.title = it.title;
            break;
    }
    l.arg = it.id;
    ytPush(app, std::move(l));
}

static void ytLikeOrSubscribe(App& app, int action) {
    if (s_yt.empty() || s_ytJob) return;
    YtList& l = s_yt.back();
    int how = action == YtLike ? (l.det.likeStatus > 0 ? 0 : 1) : action == YtDislike ? (l.det.likeStatus < 0 ? 0 : -1) : 0;
    bool on = l.det.subscribed != 1;
    std::string video = l.arg, channel = l.det.channelId;
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    unsigned gen = s_ytGen;
    auto work = [r, action, how, on, video, channel] {
        r->ok = action == YtSubscribe ? ytapi::subscribe(channel, on, r->err) : ytapi::like(video, how, r->err);
    };
    auto finish = [r, &app, gen, action, how, on](bool canceled) {
        if (!canceled) {
            if (!r->ok) {
                app.status = r->err;
            } else {
                app.status = action == YtSubscribe ? (on ? "Subscribed." : "Unsubscribed.")
                           : how > 0 ? "Liked." : how < 0 ? "Disliked." : "Taken back.";
                if (gen == s_ytGen && !s_yt.empty() && s_yt.back().kind == YtKind::Video) {
                    YtList& l = s_yt.back();
                    if (action == YtSubscribe) l.det.subscribed = on ? 1 : 0;
                    else l.det.likeStatus = how;
                    size_t keep = l.cursor;
                    ytHeadRows(app, l);
                    l.cursor = std::min(keep, l.rows.size() - 1);
                }
            }
        }
        delete r;
    };
    if (!startJob(s_ytJob, "YouTube", work, finish)) delete r;
}

// A small YouTube request in the background; done(ok, err) on the main thread (not when canceled).
static void ytQuick(std::function<bool(std::string&)> work, std::function<void(bool, const std::string&)> done) {
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    if (!startJob(s_ytJob, "YouTube", [r, work] { r->ok = work(r->err); },
                  [r, done](bool canceled) {
                      if (!canceled) done(r->ok, r->err);
                      delete r;
                  }))
        delete r;
}

// ---- the player's bottom screen: controls under the timeline, and sheets that slide in with a swipe while the
// video plays on above. Swipe up: what's next (a series' episodes; YouTube: the video's related videos and
// recommended for you, as on YouTube's own watch page; also L+R+Up). Swipe left: the comments (YouTube: read, like,
// dislike, write). Swipe right: about the video (YouTube: its description, like, subscribe; any video: how it's
// playing).
struct PanelRow {
    float y, h;  // in the sheet's content (scrolled)
    int kind;    // 1 related video, 2 recommended video, 3 comment, 4 like, 5 dislike, 6 subscribe, 7 save to a
                 // playlist (opens the list), 8 one of the account's playlists (idx: in save), 9 a new playlist
    int idx;
};
struct PlayerPanel {
    int open = kPanelNone;
    bool closing = false;
    float slide = 0;               // 0 off screen .. 1 in place
    float scroll = 0, vel = 0, contentH = 0;
    int cursor = -1;               // the highlighted row (D-pad), an index into rows
    std::vector<PanelRow> rows;    // as last drawn (taps and the D-pad use them)
    // the YouTube video it's about
    std::string videoId;
    ytapi::Details det;
    bool detLoading = false, detDone = false;
    std::vector<ytapi::Item> forYou;
    bool forYouLoading = false, forYouDone = false;
    // About: "Save to a playlist": the account's playlists, ticked where the video is
    std::vector<ytapi::SaveTarget> save;
    bool saveOpen = false, saveLoading = false;
    std::string saveErr;
    std::string forVideo;          // app.videoId it was opened on
    // the finger
    bool touch = false, moved = false;
    float sx = 0, sy = 0, lx = 0, ly = 0, scroll0 = 0;
};
static PlayerPanel s_pp;

static std::string ytNowId(const App& app) {  // the ordinary YouTube video playing ("" = none)
    if (!s_playingYoutube || s_ytShorts || app.videoId.compare(0, 3, "yt:") != 0) return "";
    return app.videoId.substr(3);
}

static bool playerPanelShown() { return s_pp.open != kPanelNone; }
static bool playerPanelMoving() {
    return s_pp.open != kPanelNone && (s_pp.closing || s_pp.slide < 0.98f || s_pp.touch || s_pp.vel != 0);
}

static void panelFetch(App& app, bool forYou) {
    const std::string id = ytNowId(app);
    if (id.empty()) return;
    if (s_pp.videoId != id) {
        PlayerPanel keep = s_pp;
        s_pp = PlayerPanel();
        s_pp.open = keep.open, s_pp.slide = keep.slide, s_pp.closing = keep.closing;
        s_pp.forVideo = keep.forVideo;
        s_pp.videoId = id;
    }
    const bool wantDet = !s_pp.detDone && !s_pp.detLoading, wantFy = forYou && !s_pp.forYouDone && !s_pp.forYouLoading;
    if ((!wantDet && !wantFy) || s_panelJob) return;
    struct R {
        ytapi::Details d;
        ytapi::Page p;
        bool okD = false, okP = false;
    };
    R* r = new R();
    s_pp.detLoading |= wantDet, s_pp.forYouLoading |= wantFy;
    startJob(s_panelJob, "YouTube (the video's page)",
             [r, id, wantDet, wantFy] {
                 if (wantDet) r->okD = ytapi::details(id, r->d);
                 if (wantFy) r->okP = ytapi::home(r->p);
             },
             [r, id, wantDet, wantFy](bool canceled) {
                 if (s_pp.videoId == id) {
                     if (wantDet) {
                         s_pp.detLoading = false, s_pp.detDone = !canceled;
                         if (!canceled) s_pp.det = std::move(r->d);
                         if (!canceled && !r->okD && s_pp.det.error.empty()) s_pp.det.error = "YouTube didn't answer";
                     }
                     if (wantFy) {
                         s_pp.forYouLoading = false, s_pp.forYouDone = !canceled;
                         if (!canceled && r->okP)
                             for (ytapi::Item& it : r->p.items)
                                 if (it.kind == ytapi::Kind::Video && it.id != id) s_pp.forYou.push_back(std::move(it));
                     }
                 }
                 delete r;
             }) ||
        (delete r, s_pp.detLoading = s_pp.forYouLoading = false, false);
}

static bool commentRepliesBack();
static void commentsFor(App& app, const std::string& id) {
    if (s_sc.videoId != id) s_sc = ShortsComments(), s_sc.videoId = id;
    if (s_sc.items.empty() && !s_sc.loading) shortsCommentsLoad(app, false);
}

static void panelOpen(App& app, int which) {
    const std::string yt = ytNowId(app);
    if (which == kPanelUp && yt.empty()) {
        if (s_optEpisodes) {  // a series: its episodes (the page L+R+Up opens)
            if (!app.optionsOpen) toggleOptions(app);
            openPicker(app, 3);
        } else {
            showToast(app, "No recommended videos or episodes for this video");
        }
        return;
    }
    if (which == kPanelComments && yt.empty()) {
        showToast(app, "Comments are there for YouTube videos");
        return;
    }
    if (app.bottomOff) {  // (the screen was off: on again to show it)
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
        app.bottomOff = false;
    }
    if (s_pp.open != which || s_pp.closing) s_pp.slide = s_pp.open == which ? s_pp.slide : 0;
    s_pp.open = which, s_pp.closing = false, s_pp.forVideo = app.videoId;
    s_pp.scroll = 0, s_pp.vel = 0, s_pp.cursor = -1, s_pp.touch = false;
    if (!yt.empty()) {
        if (which == kPanelComments) commentRepliesBack(), commentsFor(app, yt);  // (opened again: the comments, not replies)
        else panelFetch(app, which == kPanelUp);
    }
}

static void panelClose() {
    if (s_pp.open != kPanelNone) s_pp.closing = true;
    s_pp.touch = false;
}

// -- drawing --

static void likeMark(float cx, float cy, float s, bool on, float z) {  // a heart (as Shorts' like mark)
    const u32 c = on ? kGlow : kText;
    C2D_DrawCircleSolid(cx - s * 0.45f, cy - s * 0.15f, z, s * 0.5f, c);
    C2D_DrawCircleSolid(cx + s * 0.45f, cy - s * 0.15f, z, s * 0.5f, c);
    C2D_DrawTriangle(cx - s * 0.92f, cy + s * 0.02f, c, cx + s * 0.92f, cy + s * 0.02f, c, cx, cy + s, c, z);
}
static void dislikeMark(float cx, float cy, float s, bool on, float z) {  // a heart turned over, smaller
    const u32 c = on ? kGlow : kDim;
    C2D_DrawCircleSolid(cx - s * 0.45f, cy + s * 0.15f, z, s * 0.5f, c);
    C2D_DrawCircleSolid(cx + s * 0.45f, cy + s * 0.15f, z, s * 0.5f, c);
    C2D_DrawTriangle(cx - s * 0.92f, cy - s * 0.02f, c, cx + s * 0.92f, cy - s * 0.02f, c, cx, cy - s, c, z);
}

static const float kSheetHead = 28;
static float kSheetFoot = 26;  // (as tall as the footer's help, measured when drawn)

static void drawVideoRow(const ytapi::Item& it, float x, float y, float w, bool sel, std::vector<std::string>& want) {
    const float tw = 80, th = 45, h = 51;
    if (sel) fx::roundRect(x - 2, y - 2, 0.71f, w + 4, h, 6, kSel);
    float rc[4];
    if (!it.thumb.empty()) want.push_back(it.thumb);
    if (!it.thumb.empty() && s_posters.draw(it.thumb, x, y + 1, tw, th, 0.72f, rc))
        fx::roundCorners(rc[0], rc[1], 0.73f, rc[2], rc[3], 4, sel ? kSel : kBg);
    else
        fx::roundRect(x, y + 1, 0.72f, tw, th, 4, fx::shimmer(kSel, x + y));
    const float seen = it.kind == ytapi::Kind::Video ? ytSeenPart(it.id) : 0, up = seen > 0 ? 4 : 0;
    if (seen > 0) {  // (how far it was watched)
        fx::roundRect(x + 2, y + th - 3, 0.74f, tw - 4, 3, 1.5f, fx::alpha(kBlack, 0xC0));
        fx::roundRect(x + 2, y + th - 3, 0.75f, std::max(3.0f, (tw - 4) * seen), 3, 1.5f, kBar);
    }
    if (!it.length.empty()) {
        const float lw = 5.2f * it.length.size() + 4;
        fx::roundRect(x + tw - lw - 2, y + th - 11 - up, 0.74f, lw, 11, 3, fx::alpha(kBlack, 0xC0));
        textZ(it.length, x + tw - lw, y + th - 12 - up, 0.34f, C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF), 0.75f);
    }
    const float tx = x + tw + 6, ww = w - tw - 8;
    std::vector<std::string> l = wrapLines(it.title, ww, 0.42f);
    for (size_t k = 0; k < l.size() && k < 2; ++k)
        textZ(k == 1 && l.size() > 2 ? clip(l[k], l[k].size() > 3 ? l[k].size() - 3 : 0) + "..." : l[k], tx, y + k * 12, 0.42f, kText, 0.74f);
    std::string sub = it.channel;
    if (!it.views.empty()) sub += (sub.empty() ? "" : "  ") + it.views;
    textZ(clip(sub, (size_t)(ww / 5.0f)), tx, y + 26, 0.36f, kDim, 0.74f);
    if (!it.age.empty()) textZ(clip(it.age, (size_t)(ww / 5.0f)), tx, y + 36, 0.36f, kDim, 0.74f);
}

static void sheetHeader(const std::string& title, const std::string& right) {
    const float W = s_W;
    C2D_DrawRectSolid(0, 0, 0.80f, W, kSheetHead, kBg);
    fx::roundRect(W / 2 - 16, 3, 0.81f, 32, 3, 1.5f, kDim);  // (the grab handle)
    textZ(title, 10, 8, 0.48f, kText, 0.82f);
    if (!right.empty()) {
        s_hintMeasure = true;
        const float w = hint(right, 0, 0, 0.38f, kDim);
        s_hintMeasure = false;
        hint(right, W - w - 8, 10, 0.38f, kDim, 0.82f);
    }
    C2D_DrawRectSolid(0, kSheetHead - 1, 0.81f, W, 1, kSel);
}

static void sheetFooter(const std::string& help, bool button, const std::string& label) {
    const float W = s_W, H = s_H;
    if (button) {
        kSheetFoot = 26;
        C2D_DrawRectSolid(0, H - kSheetFoot, 0.80f, W, kSheetFoot, kBg);  // (first: see below)
        C2D_DrawRectSolid(0, H - kSheetFoot, 0.81f, W, 1, kSel);
        fx::roundRect(8, H - kSheetFoot + 4, 0.81f, W - 16, kSheetFoot - 8, 7, kBar);
        textCentered(label, W / 2, H - kSheetFoot + 6, 0.42f, kText, 0.82f);
    } else {
        // The background first, then the help: text drawn first marks its glyphs' whole boxes as nearer, and the
        // background then left the list showing through them. Its height: the help laid out once off the screen (it
        // wraps upward).
        const float off = -2000, offTop = hintFit(help, 8, off, 0.36f, kDim, 0.82f);
        kSheetFoot = std::max(26.0f, 18 + (off - offTop) + 6);
        C2D_DrawRectSolid(0, H - kSheetFoot, 0.80f, W, kSheetFoot, kBg);
        C2D_DrawRectSolid(0, H - kSheetFoot, 0.81f, W, 1, kSel);
        hintFit(help, 8, H - 18, 0.36f, kDim, 0.82f);
    }
}

static void loadingRow(float y, const std::string& what) {
    fx::spinner(22, y + 10, 7, 0.74f, kDim);
    textZ(what, 36, y + 3, 0.42f, kDim, 0.74f);
}

static void drawPanelUp(App& app, std::vector<std::string>& want) {
    const float W = s_W, top = kSheetHead + 4;
    float y = top - s_pp.scroll;
    s_pp.rows.clear();
    auto section = [&](const std::string& t) {
        textZ(t, 10, y + 2, 0.44f, kGlow, 0.74f);
        y += 20;
    };
    section("For this video");
    if (s_pp.detLoading) loadingRow(y, "Loading..."), y += 24;
    else if (!s_pp.det.error.empty() && s_pp.det.related.empty()) textZ(s_pp.det.error, 10, y, 0.4f, kDim, 0.74f, W - 20), y += 24;
    int n = 0;
    for (size_t i = 0; i < s_pp.det.related.size(); ++i) {
        const ytapi::Item& it = s_pp.det.related[i];
        if (it.kind != ytapi::Kind::Video) continue;
        s_pp.rows.push_back({y + s_pp.scroll, 54, 1, (int)i});
        if (y > -60 && y < s_H) drawVideoRow(it, 8, y, W - 16, s_pp.cursor == (int)s_pp.rows.size() - 1, want);
        y += 54, ++n;
    }
    y += 6;
    section(ytapi::signedIn() ? "Recommended for you" : "Recommended");
    if (s_pp.forYouLoading) loadingRow(y, "Loading..."), y += 24;
    else if (s_pp.forYouDone && s_pp.forYou.empty()) textZ("Nothing came", 10, y, 0.4f, kDim, 0.74f), y += 20;
    for (size_t i = 0; i < s_pp.forYou.size(); ++i) {
        s_pp.rows.push_back({y + s_pp.scroll, 54, 2, (int)i});
        if (y > -60 && y < s_H) drawVideoRow(s_pp.forYou[i], 8, y, W - 16, s_pp.cursor == (int)s_pp.rows.size() - 1, want);
        y += 54;
    }
    s_pp.contentH = y + s_pp.scroll - top + 8;
    sheetHeader("Recommended", "[A] play  [B] close");
    sheetFooter("Up/Down pick  [A] play  Swipe down or [B]: back", false, "");
}

static void drawPanelComments(App& app) {
    const float W = s_W, top = kSheetHead + 4;
    float y = top - s_pp.scroll;
    s_pp.rows.clear();
    for (size_t i = 0; i < s_sc.items.size(); ++i) {
        const ytapi::Comment& c = s_sc.items[i];
        const std::vector<std::string> lines = wrapLines(c.text, W - 24, 0.42f);
        const float h = 16 + lines.size() * 13 + 20;
        const bool sel = s_pp.cursor == (int)s_pp.rows.size();
        s_pp.rows.push_back({y + s_pp.scroll, h, 3, (int)i});
        const bool parent = !s_sc.repliesTok.empty() && i == 0;  // (replies: the comment they answer, on top)
        if (y + h > 0 && y < s_H) {
            if (sel) fx::roundRect(4, y - 2, 0.71f, W - 8, h, 6, kSel);
            else if (parent) fx::roundRect(4, y - 2, 0.705f, W - 8, h, 6, fx::alpha(kSel, 110));
            textZ(clip(c.author, (size_t)(W / 7)), 10, y, 0.38f, kGlow, 0.74f);
            if (!c.age.empty()) {
                s_hintMeasure = true;
                const float aw = hint(c.author, 0, 0, 0.38f, kGlow);  // (its width)
                s_hintMeasure = false;
                textZ(c.age, std::min(W - 70, 16 + aw), y, 0.36f, kDim, 0.74f);
            }
            for (size_t k = 0; k < lines.size(); ++k) textZ(lines[k], 10, y + 14 + k * 13, 0.42f, kText, 0.74f);
            const float by = y + 16 + lines.size() * 13 + 2;
            likeMark(18, by + 6, 5, c.myVote > 0, 0.75f);
            textZ(c.likes.empty() ? "0" : c.likes, 28, by, 0.36f, c.myVote > 0 ? kGlow : kDim, 0.75f);
            dislikeMark(76, by + 6, 4.5f, c.myVote < 0, 0.75f);
            if (c.replyCount > 0 && !parent)
                textZ(std::to_string(c.replyCount) + (c.replyCount == 1 ? " reply  [A]" : " replies  [A]"), 100, by, 0.36f, kDim, 0.75f);
        }
        y += h + 4;
        if (parent) {  // a line under it: the replies follow
            if (y > 0 && y < s_H) textZ("Replies", 10, y, 0.38f, kDim, 0.74f);
            y += 16;
        }
    }
    s_pp.contentH = y + s_pp.scroll - top + 8;
    const bool replies = !s_sc.repliesTok.empty();
    if (s_sc.loading && s_sc.items.empty()) loadingRow(top + 4, "Loading the comments...");
    else if (s_sc.items.empty()) textZ(s_sc.error.empty() ? "No comments." : s_sc.error, 10, top + 6, 0.42f, kDim, 0.74f, W - 20);
    else if (s_sc.loading) loadingRow(y, replies && s_sc.items.size() == 1 ? "Loading the replies..." : "More...");
    else if (replies && s_sc.items.size() == 1 && !s_sc.error.empty()) textZ(s_sc.error, 10, y, 0.4f, kDim, 0.74f, W - 20);
    // near the end: the next ones
    if (!s_sc.next.empty() && !s_sc.loading && s_pp.scroll + s_H > s_pp.contentH - 80) shortsCommentsLoad(app, true);
    sheetHeader(replies && !s_sc.items.empty() ? "Replies to " + clip(s_sc.items[0].author, 18) : std::string("Comments"),
                replies ? "[A] reply  [Y] like  [X] dislike" : "[A] replies / reply  [Y] like  [X] dislike");
    const bool canWrite = !replies && !s_sc.createParams.empty() && ytapi::signedIn();
    sheetFooter(!ytapi::signedIn() ? "Sign in on the YouTube tab to like and write  [B] " + std::string(replies ? "back" : "close")
                : replies          ? std::string("Up/Down pick  [B] back to the comments")
                                   : std::string("Up/Down pick  [B] close"),
                canWrite, "Write a comment (tap)");
}

static void drawPanelAbout(App& app) {
    const float W = s_W, top = kSheetHead + 6;
    float y = top - s_pp.scroll;
    s_pp.rows.clear();
    const bool yt = !ytNowId(app).empty();
    const ytapi::Details& d = s_pp.det;
    // the title
    const std::string title = yt && !d.title.empty() ? d.title : app.current.name;
    for (const std::string& l : wrapLines(title, W - 20, 0.52f)) textZ(l, 10, y, 0.52f, kText, 0.74f), y += 16;
    if (!yt && !app.videoLabel.empty() && app.videoLabel != title)
        for (const std::string& l : wrapLines(app.videoLabel, W - 20, 0.42f)) textZ(l, 10, y, 0.42f, kDim, 0.74f), y += 13;
    y += 4;
    std::string desc = !yt ? (app.current.description.empty() ? app.details.description : app.current.description) : d.description;
    if (yt) {
        if (s_pp.detLoading) loadingRow(y, "Loading..."), y += 24;
        if (!d.channel.empty()) {
            textZ(d.channel, 10, y, 0.45f, kGlow, 0.74f);
            if (!d.subs.empty()) textZ(d.subs, 10, y + 14, 0.36f, kDim, 0.74f);
            y += d.subs.empty() ? 16 : 28;
        }
        std::string meta = d.views;
        if (!d.age.empty()) meta += (meta.empty() ? "" : "  ") + d.age;
        if (!meta.empty()) textZ(clip(meta, (size_t)(W / 5.5f)), 10, y, 0.38f, kDim, 0.74f), y += 16;
        // like / dislike / subscribe
        const float bh = 24, gap = 6, bw = (W - 20 - 2 * gap) / 3;
        struct B { int kind; bool on; std::string label; };
        const B bs[3] = {{4, d.likeStatus > 0, d.likes.empty() ? "Like" : d.likes},
                         {5, d.likeStatus < 0, "Dislike"},
                         {6, d.subscribed > 0, d.subscribed > 0 ? "Subscribed" : "Subscribe"}};
        for (int k = 0; k < 3; ++k) {
            const float bx = 10 + k * (bw + gap);
            const bool sel = s_pp.cursor == (int)s_pp.rows.size();
            s_pp.rows.push_back({y + s_pp.scroll, bh, bs[k].kind, (int)(bx)});
            if (sel) fx::glow(bx, y, 0.72f, bw, bh, 8, kGlow, 0.5f);
            fx::roundRect(bx, y, 0.73f, bw, bh, 8, bs[k].on ? kBar : kSel);
            const float ix = bx + 14;
            if (k == 0) likeMark(ix, y + bh / 2 - 1, 5, bs[k].on, 0.74f);
            if (k == 1) dislikeMark(ix, y + bh / 2, 4.5f, bs[k].on, 0.74f);
            if (k == 2) C2D_DrawCircleSolid(ix, y + bh / 2, 0.74f, 4, bs[k].on ? kText : kGlow);
            textZ(clip(bs[k].label, (size_t)((bw - 26) / 5.5f)), bx + 24, y + 6, 0.4f, kText, 0.75f);
        }
        y += bh + 6;
        // Save to a playlist: a button the sheet's width, the playlists under it once opened
        {
            const bool sel = s_pp.cursor == (int)s_pp.rows.size();
            s_pp.rows.push_back({y + s_pp.scroll, bh, 7, 0});
            if (sel) fx::glow(10, y, 0.72f, W - 20, bh, 8, kGlow, 0.5f);
            fx::roundRect(10, y, 0.73f, W - 20, bh, 8, s_pp.saveOpen ? kBar : kSel);
            C2D_DrawRectSolid(20, y + 7, 0.74f, 10, 2, kGlow);  // (a list mark)
            C2D_DrawRectSolid(20, y + 11, 0.74f, 10, 2, kGlow);
            C2D_DrawRectSolid(20, y + 15, 0.74f, 7, 2, kGlow);
            textZ(s_pp.saveOpen ? "Save to a playlist  (A: close)" : "Save to a playlist", 38, y + 6, 0.4f, kText, 0.75f);
            y += bh + 6;
        }
        if (s_pp.saveOpen) {
            if (s_pp.saveLoading) {
                loadingRow(y, "Loading your playlists..."), y += 24;
            } else if (!s_pp.saveErr.empty()) {
                for (const std::string& l : wrapLines(s_pp.saveErr, W - 30, 0.4f)) textZ(l, 18, y, 0.4f, kDim, 0.74f), y += 13;
                y += 6;
            }
            if (!s_pp.saveLoading) {
                const float rh = 20;
                for (size_t i = 0; i <= s_pp.save.size(); ++i) {
                    const bool isNew = i == s_pp.save.size();
                    const bool sel = s_pp.cursor == (int)s_pp.rows.size();
                    s_pp.rows.push_back({y + s_pp.scroll, rh, isNew ? 9 : 8, (int)i});
                    if (y + rh > 0 && y < s_H) {
                        if (sel) fx::roundRect(14, y - 1, 0.72f, W - 28, rh, 6, kSel);
                        if (isNew) {
                            textZ("+  New playlist...", 22, y + 3, 0.4f, kGlow, 0.74f);
                        } else {
                            const ytapi::SaveTarget& t = s_pp.save[i];
                            fx::roundRect(22, y + 4, 0.73f, 11, 11, 2.5f, t.contains ? kGlow : kDim);
                            if (!t.contains) fx::roundRect(23.5f, y + 5.5f, 0.735f, 8, 8, 1.5f, sel ? kSel : kBg);
                            textZ(clip(t.title, (size_t)((W - 70) / 5.5f)), 40, y + 3, 0.4f, kText, 0.74f);
                        }
                    }
                    y += rh + 2;
                }
                y += 6;
            }
        }
        y += 4;
    }
    if (!desc.empty()) {
        C2D_DrawRectSolid(10, y, 0.73f, W - 20, 1, kSel);
        y += 6;
        // (paragraphs kept; long links stay as they are, wrapped by character)
        size_t p = 0;
        while (p <= desc.size()) {
            size_t e = desc.find('\n', p);
            std::string para = desc.substr(p, e == std::string::npos ? std::string::npos : e - p);
            if (para.empty()) y += 7;
            for (const std::string& l : wrapLines(para, W - 20, 0.42f)) {
                if (y > -14 && y < s_H) textZ(l, 10, y, 0.42f, kText, 0.74f);
                y += 13;
            }
            if (e == std::string::npos) break;
            p = e + 1;
        }
        y += 8;
    } else if (!yt || s_pp.detDone) {
        textZ("No description.", 10, y, 0.42f, kDim, 0.74f), y += 20;
    }
    // how it's playing (what the bottom screen used to list)
    C2D_DrawRectSolid(10, y, 0.73f, W - 20, 1, kSel);
    y += 6;
    textZ("Playback", 10, y, 0.44f, kGlow, 0.74f), y += 18;
    auto line = [&](const std::string& s) {
        for (const std::string& l : wrapLines(s, W - 20, 0.38f)) {
            if (y > -14 && y < s_H) textZ(l, 10, y, 0.38f, kDim, 0.74f);
            y += 12;
        }
    };
    line(s_player.info());
    line(netLine());
    line("Buffer " + std::to_string(s_player.bufferedKB()) + " KB   Volume " + std::to_string((int)lround(s_player.volume() * 100)) + "%");
    const int subChoices = subChoiceCount(app);
    line(subChoices <= 1 ? "Subtitles: none found"
         : currentSubChoice(app) == 0 ? "Subtitles: off (" + std::to_string(subChoices - 1) + " available)"
                                      : "Subtitles: " + subChoiceText(app, currentSubChoice(app)));
    s_pp.contentH = y + s_pp.scroll - top + 10;
    sheetHeader("About", "[B] close");
    sheetFooter(yt ? "Up/Down scroll  [A] on a button  Swipe left or [B]: back" : "Up/Down scroll  Swipe left or [B]: back", false, "");
}

// The sheet over the bottom screen, sliding in from where the swipe came (up: from below; left: from the right;
// right: from the left).
static void drawPlayerPanel(App& app) {
    if (s_pp.open == kPanelNone) return;
    // (another video: the sheet goes, its pages are of the one before)
    if (s_pp.forVideo != app.videoId) {
        s_pp = PlayerPanel();
        return;
    }
    const float target = s_pp.closing ? 0 : 1;
    s_pp.slide += (target - s_pp.slide) * 0.28f;
    if (s_pp.closing && s_pp.slide < 0.02f) {
        s_pp.open = kPanelNone, s_pp.closing = false, s_pp.slide = 0;
        return;
    }
    // scrolling: momentum after a flick, kept inside the content
    if (!s_pp.touch && s_pp.vel != 0) {
        s_pp.scroll += s_pp.vel;
        s_pp.vel *= 0.9f;
        if (fabsf(s_pp.vel) < 0.3f) s_pp.vel = 0;
    }
    const float view = s_H - kSheetHead - kSheetFoot - 8;
    const float maxScroll = std::max(0.0f, s_pp.contentH - view);
    if (!s_pp.touch) s_pp.scroll = std::max(0.0f, std::min(maxScroll, s_pp.scroll));
    const float k = 1 - s_pp.slide, ease = k * k;  // (eased in)
    float ox = 0, oy = 0;
    if (s_pp.open == kPanelUp) oy = s_H * ease;
    else if (s_pp.open == kPanelComments) ox = s_W * ease;
    else ox = -s_W * ease;
    C3D_Mtx keep;
    C2D_ViewSave(&keep);
    C2D_ViewTranslate(ox, oy);
    C2D_DrawRectSolid(0, 0, 0.70f, s_W, s_H, kBg);
    std::vector<std::string> want;
    if (s_pp.open == kPanelUp) drawPanelUp(app, want);
    else if (s_pp.open == kPanelComments) drawPanelComments(app);
    else drawPanelAbout(app);
    // the scroll bar
    if (s_pp.contentH > view + 1) {
        const float trackH = view, barH = std::max(16.0f, trackH * view / s_pp.contentH);
        const float by = kSheetHead + 4 + (trackH - barH) * (s_pp.scroll / std::max(1.0f, s_pp.contentH - view));
        fx::roundRect(s_W - 4, by, 0.79f, 2.5f, barH, 1.25f, kDim);
    }
    C2D_ViewRestore(&keep);
    if (!want.empty()) s_posters.want(want);
}

// -- input --

// About's "Save to a playlist": loads the account's playlists (ticked where the video is already)
static void panelSaveLoad(App& app) {
    const std::string id = s_pp.videoId;
    if (id.empty()) return;
    auto got = std::make_shared<std::vector<ytapi::SaveTarget>>();
    s_pp.saveLoading = true;
    s_pp.saveErr.clear();
    ytQuick([id, got](std::string& err) { return ytapi::saveTargets(id, *got, err); },
            [id, got](bool ok, const std::string& err) {
                if (s_pp.videoId != id) return;
                s_pp.saveLoading = false;
                if (ok) s_pp.save = *got;
                else s_pp.saveErr = "Couldn't load your playlists: " + err;
            });
    if (!s_ytJob) s_pp.saveLoading = false, s_pp.saveErr = "Still busy, try again in a moment";
}

static void panelSaveAct(App& app, const PanelRow& r) {
    const std::string id = s_pp.videoId;
    if (r.kind == 7) {
        s_pp.saveOpen = !s_pp.saveOpen;
        if (s_pp.saveOpen && s_pp.save.empty() && !s_pp.saveLoading) panelSaveLoad(app);
        return;
    }
    if (r.kind == 8) {
        if (r.idx < 0 || r.idx >= (int)s_pp.save.size()) return;
        const ytapi::SaveTarget t = s_pp.save[r.idx];
        const bool add = !t.contains;
        const int at = r.idx;
        s_pp.save[at].contains = add;  // (shown at once; put back if YouTube says no)
        ytQuick([t, id, add](std::string& err) { return ytapi::playlistEdit(t.id, id, add, err); },
                [&app, t, id, add, at](bool ok, const std::string& err) {
                    if (s_pp.videoId == id && at < (int)s_pp.save.size() && s_pp.save[at].id == t.id && !ok)
                        s_pp.save[at].contains = !add;
                    showToast(app, ok ? (add ? "Saved to " : "Taken out of ") + t.title : "Couldn't: " + err);
                });
        if (!s_ytJob) s_pp.save[at].contains = !add;
        return;
    }
    // 9: a new playlist (private), with this video in it
    askText("The new playlist's name", 100, "", [id](App& app, const std::string& name) {
        if (name.empty()) return;
        if (s_ytJob) {
            showToast(app, "Still busy, try again in a moment");
            return;
        }
        ytQuick([name, id](std::string& err) { return ytapi::playlistCreate(name, id, 0, err); },
                [&app, name, id](bool ok, const std::string& err) {
                    showToast(app, ok ? "Made \"" + name + "\" (private) with this video" : "Couldn't: " + err);
                    if (ok && s_pp.videoId == id) {
                        s_pp.save.clear();
                        panelSaveLoad(app);
                    }
                });
    });
}

static void panelAct(App& app, const PanelRow& r) {
    if (r.kind == 1 || r.kind == 2) {  // a video: it plays (the sheet goes)
        const ytapi::Item it = r.kind == 1 ? s_pp.det.related[r.idx] : s_pp.forYou[r.idx];
        s_pp = PlayerPanel();
        stopPlayback(app, "");
        ytPlay(app, it, s_ytViaPc, false);
        return;
    }
    if (!ytapi::signedIn()) {
        showToast(app, "Sign in on the YouTube tab first");
        return;
    }
    if (s_ytShortJob || (r.kind >= 7 && s_ytJob)) {
        showToast(app, "Still busy, try again in a moment");
        return;
    }
    if (r.kind >= 7) return panelSaveAct(app, r);
    if (!s_pp.detDone) {  // (the like state and the channel come with the video's page)
        showToast(app, "Still loading the video's page");
        return;
    }
    if (r.kind == 4 || r.kind == 5) {  // the video's like / dislike
        const int how = r.kind == 4 ? 1 : -1, now = s_pp.det.likeStatus == how ? 0 : how, was = s_pp.det.likeStatus;
        s_pp.det.likeStatus = now;
        const std::string id = s_pp.videoId;
        ytQuick([id, now](std::string& err) { return ytapi::like(id, now, err); },
                [&app, was, id, now](bool ok, const std::string& err) {
                    if (!ok && s_pp.videoId == id) s_pp.det.likeStatus = was;
                    showToast(app, ok ? (now > 0 ? "Liked" : now < 0 ? "Disliked" : "Taken back") : "Couldn't: " + err);
                });
        return;
    }
    if (r.kind == 6) {
        const bool on = s_pp.det.subscribed <= 0;
        const std::string ch = s_pp.det.channelId, id = s_pp.videoId;
        const int was = s_pp.det.subscribed;
        s_pp.det.subscribed = on ? 1 : 0;
        ytQuick([ch, on](std::string& err) { return ytapi::subscribe(ch, on, err); },
                [&app, on, was, id](bool ok, const std::string& err) {
                    if (!ok && s_pp.videoId == id) s_pp.det.subscribed = was;
                    showToast(app, ok ? (on ? "Subscribed" : "Unsubscribed") : "Couldn't: " + err);
                });
    }
}

// A on a comment in the comments panel: its replies (the comment whole on top), in the same panel Reply to a comment
// (or a reply) with our keyboard, starting "@author ". params: its thread's reply params (a reply without its own:
// the comment's). done(true) after it's posted.
static void commentReply(App& app, const ytapi::Comment& c, const std::string& fallback, std::function<void(App&)> done) {
    if (!ytapi::signedIn()) {
        showToast(app, "Sign in on the YouTube tab to reply");
        return;
    }
    const std::string params = c.replyParams.empty() ? fallback : c.replyParams;
    if (params.empty()) {
        showToast(app, "YouTube doesn't allow replying with this TV-style sign-in");
        return;
    }
    std::string at = c.author;
    while (!at.empty() && at[0] == '@') at.erase(0, 1);
    for (char& ch : at)
        if (ch == ' ') ch = '-';  // (handles have no spaces; an old display name: as close as it gets)
    askText(("Reply to " + c.author).c_str(), 300, at.empty() ? "" : "@" + at + " ", [params, done](App& app, const std::string& msg) {
        if (msg.empty()) return;
        if (s_ytShortJob) {
            showToast(app, "Still busy, try again in a moment");
            return;
        }
        struct R {
            bool ok = false;
            std::string err;
        };
        R* r = new R();
        startJob(s_ytShortJob, "YouTube reply", [r, params, msg] { r->ok = ytapi::postReply(params, msg, r->err); },
                 [r, &app, done](bool canceled) {
                     if (!canceled) showToast(app, r->ok ? "Reply posted" : "Couldn't post it: " + r->err);
                     if (!canceled && r->ok && done) done(app);
                     delete r;
                 }) || (delete r, false);
    });
}

static void commentReplies(App& app, int idx) {
    if (idx < 0 || idx >= (int)s_sc.items.size()) return;
    const ytapi::Comment& c = s_sc.items[idx];
    if (!s_sc.repliesTok.empty() || c.replyCount <= 0 || c.replies.empty()) {  // in its replies, or none yet: A replies
        const std::string tok = s_sc.repliesTok, vid = s_sc.videoId;
        commentReply(app, c, s_sc.items.empty() ? "" : (tok.empty() ? c.replyParams : s_sc.items[0].replyParams),
                     [tok, vid](App& app) {
                         if (s_sc.videoId == vid && s_sc.repliesTok == tok && !tok.empty()) shortsCommentsLoad(app, false);
                     });
        return;
    }
    if (s_ytChatJob) {
        showToast(app, "Still loading, try again in a moment");
        return;
    }
    if (s_sc.repliesTok.empty()) s_sc.back = {s_sc.items, s_sc.next, s_pp.scroll, s_pp.cursor};
    ytapi::Comment parent = c;
    s_sc.repliesTok = c.replies;
    s_sc.items = {parent};
    s_sc.next.clear(), s_sc.error.clear();
    s_pp.scroll = 0, s_pp.vel = 0, s_pp.cursor = 0;
    shortsCommentsLoad(app, false);
}

// B in a comment's replies: the comments again, where they were (false: not in replies)
static bool commentRepliesBack() {
    if (s_sc.repliesTok.empty()) return false;
    const ytapi::Comment parent = s_sc.items.empty() ? ytapi::Comment() : s_sc.items[0];
    s_sc.repliesTok.clear();
    s_sc.items = std::move(s_sc.back.items);
    s_sc.next = std::move(s_sc.back.next);
    for (ytapi::Comment& c : s_sc.items)  // (a like given in the replies view shows here too)
        if (c.replies == parent.replies && !c.replies.empty()) c.myVote = parent.myVote, c.likes = parent.likes;
    s_pp.scroll = s_sc.back.scroll, s_pp.vel = 0, s_pp.cursor = s_sc.back.cursor;
    s_sc.back = ShortsComments::Back();
    s_sc.loading = false;
    return true;
}

static void commentVote(App& app, int idx, int how) {  // how: 1 like, -1 dislike (again: taken back)
    if (idx < 0 || idx >= (int)s_sc.items.size()) return;
    if (!ytapi::signedIn()) {
        showToast(app, "Sign in on the YouTube tab to like comments");
        return;
    }
    if (s_ytShortJob) {
        showToast(app, "Still busy, try again in a moment");
        return;
    }
    ytapi::Comment& c = s_sc.items[idx];
    const int now = c.myVote == how ? 0 : how, was = c.myVote;
    const std::string act = now > 0 ? c.likeAct : now < 0 ? c.dislikeAct : was > 0 ? c.unlikeAct : c.undislikeAct;
    if (act.empty()) {
        showToast(app, "YouTube gave no like button for this comment");
        return;
    }
    c.myVote = now;
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    const std::string vid = s_sc.videoId;
    startJob(s_ytShortJob, "YouTube comment", [r, act] { r->ok = ytapi::commentAction(act, r->err); },
             [r, &app, vid, idx, was](bool canceled) {
                 if (!canceled && !r->ok) {
                     if (s_sc.videoId == vid && idx < (int)s_sc.items.size()) s_sc.items[idx].myVote = was;
                     showToast(app, "Couldn't: " + r->err);
                 }
                 delete r;
             }) ||
        (delete r, false);
}

static void panelEnsureVisible() {
    if (s_pp.cursor < 0 || s_pp.cursor >= (int)s_pp.rows.size()) return;
    const PanelRow& r = s_pp.rows[s_pp.cursor];
    const float view = s_H - kSheetHead - kSheetFoot - 8;
    const float y = r.y - (kSheetHead + 4);  // (content from the top of the list)
    if (y < s_pp.scroll) s_pp.scroll = y - 4;
    else if (y + r.h > s_pp.scroll + view) s_pp.scroll = y + r.h - view + 4;
    s_pp.vel = 0;
}

// The sheet takes the keys it uses (the rest go on to the player: Left/Right, L/R seek, START pauses...).
static void playerPanelInput(App& app, u32& down, u32 held, u32& repeat) {
    if (s_pp.open == kPanelNone || s_pp.closing) return;
    if ((down & KEY_B) && s_pp.open == kPanelComments && commentRepliesBack()) {
        down &= ~KEY_B;
        return;
    }
    if (down & KEY_B) {
        panelClose();
        down &= ~KEY_B;
        return;
    }
    const int n = (int)s_pp.rows.size();
    const bool picks = s_pp.open != kPanelAbout || n > 0;
    if (repeat & (KEY_DUP | KEY_DDOWN)) {
        const int dir = (repeat & KEY_DDOWN) ? 1 : -1;
        if (s_pp.open == kPanelAbout && (dir > 0 ? s_pp.cursor >= n - 1 : s_pp.cursor <= 0)) {
            s_pp.cursor = dir > 0 ? -1 : s_pp.cursor;  // (past the buttons: the text scrolls)
            s_pp.scroll += dir * 30, s_pp.vel = 0;
            if (dir < 0 && s_pp.scroll <= 0 && n) s_pp.cursor = 0;
        } else if (picks && n) {
            s_pp.cursor = s_pp.cursor < 0 ? 0 : std::max(0, std::min(n - 1, s_pp.cursor + dir));
            panelEnsureVisible();
        }
    }
    {  // the sticks scroll
        circlePosition a, b;
        readCircle(a);
        readCstick(b);
        const int sy = abs(b.dy) > abs(a.dy) ? b.dy : a.dy;
        if (abs(sy) > 24) s_pp.scroll -= sy / 14.0f, s_pp.vel = 0;
    }
    if ((down & KEY_A) && s_pp.cursor >= 0 && s_pp.cursor < n) {
        const PanelRow r = s_pp.rows[s_pp.cursor];
        if (r.kind == 3) commentReplies(app, r.idx);
        else panelAct(app, r);
    }
    if (s_pp.open == kPanelComments) {
        if ((down & KEY_Y) && s_pp.cursor >= 0 && s_pp.cursor < n) commentVote(app, s_pp.rows[s_pp.cursor].idx, 1);
        if ((down & KEY_X) && s_pp.cursor >= 0 && s_pp.cursor < n) commentVote(app, s_pp.rows[s_pp.cursor].idx, -1);
        down &= ~(KEY_Y | KEY_X);
    }
    down &= ~(KEY_A | KEY_DUP | KEY_DDOWN);
    repeat &= ~(KEY_DUP | KEY_DDOWN);
    // touch: drag scrolls (a flick keeps going), a tap picks; swiping back the way it came closes it
    touchPosition t;
    if (down & KEY_TOUCH) {
        applog::readTouch(t);
        s_pp.touch = true, s_pp.moved = false;
        s_pp.sx = s_pp.lx = t.px, s_pp.sy = s_pp.ly = t.py, s_pp.scroll0 = s_pp.scroll, s_pp.vel = 0;
    } else if (s_pp.touch && (held & KEY_TOUCH)) {
        applog::readTouch(t);
        const float dx = t.px - s_pp.sx, dy = t.py - s_pp.sy;
        if (fabsf(dx) > 6 || fabsf(dy) > 6) s_pp.moved = true;
        if (s_pp.moved && fabsf(dy) >= fabsf(dx)) {
            s_pp.vel = -(t.py - s_pp.ly);
            s_pp.scroll = s_pp.scroll0 - dy;
        }
        s_pp.lx = t.px, s_pp.ly = t.py;
    } else if (s_pp.touch) {  // let go
        s_pp.touch = false;
        const float dx = s_pp.lx - s_pp.sx, dy = s_pp.ly - s_pp.sy;
        const bool sideways = fabsf(dx) > 50 && fabsf(dx) > 1.5f * fabsf(dy);
        if (sideways && ((s_pp.open == kPanelComments && dx > 0) || (s_pp.open == kPanelAbout && dx < 0))) {
            panelClose();
        } else if (s_pp.open == kPanelUp && s_pp.scroll0 <= 0 && dy > 50 && fabsf(dy) > 1.5f * fabsf(dx)) {
            panelClose();  // (pulled down from the top)
        } else if (!s_pp.moved) {
            const float tx = s_pp.sx, ty = s_pp.sy;
            if (ty < kSheetHead) {  // the head: closes it
                panelClose();
            } else if (ty > s_H - kSheetFoot) {
                if (s_pp.open == kPanelComments && s_sc.repliesTok.empty() && !s_sc.createParams.empty() && ytapi::signedIn())
                    shortsCommentsWrite(app);
            } else {
                const float cy = ty + s_pp.scroll;
                for (int i = 0; i < (int)s_pp.rows.size(); ++i) {
                    const PanelRow& r = s_pp.rows[i];
                    if (r.kind >= 4 && r.kind <= 6) {  // a button (idx: its x)
                        const float bw = (s_W - 20 - 12) / 3;
                        if (cy >= r.y && cy < r.y + r.h && tx >= r.idx && tx < r.idx + bw) {
                            s_pp.cursor = i;
                            panelAct(app, r);
                            break;
                        }
                        continue;
                    }
                    if (cy < r.y - 2 || cy >= r.y + r.h) continue;
                    s_pp.cursor = i;
                    if (r.kind == 3) {  // a comment: its like / dislike marks, else it's picked
                        const float markY = r.y + r.h - 22;
                        if (cy >= markY - 4 && tx < 60) commentVote(app, r.idx, 1);
                        else if (cy >= markY - 4 && tx < 92) commentVote(app, r.idx, -1);
                    } else {
                        panelAct(app, r);
                    }
                    break;
                }
            }
        }
    }
    down &= ~KEY_TOUCH;
}

// ---- the bottom screen under the timeline: controls, and where the swipes go ----
struct HomeBtn { float x, y, r; };
static HomeBtn s_homeBtn[5];
struct HomeTouch { bool on = false; float sx, sy, lx, ly; };
static HomeTouch s_ht;

static void drawPlayerHome(App& app, bool buffering) {
    const float W = s_W, H = s_H, cx = W / 2;
    const bool yt = !ytNowId(app).empty();
    const float cy = portrait() ? 132 : 116, gap = std::min(54.0f, (W - 40) / 4.3f);
    // controls: subtitles, back 10 s, play / pause, on 10 s, options
    const float xs[5] = {cx - 2 * gap, cx - gap, cx, cx + gap, cx + 2 * gap};
    for (int k = 0; k < 5; ++k) {
        const float r = k == 2 ? 21 : 15;
        s_homeBtn[k] = {xs[k], cy, r};
        if (k == 2) {
            fx::glow(xs[k] - r, cy - r, 0.43f, 2 * r, 2 * r, r, kGlow, 0.45f);
            fx::roundRect(xs[k] - r, cy - r, 0.44f, 2 * r, 2 * r, r, kBar);
            if (s_player.paused()) {
                C2D_DrawTriangle(xs[k] - 6, cy - 9, kText, xs[k] - 6, cy + 9, kText, xs[k] + 10, cy, kText, 0.46f);
            } else {
                fx::roundRect(xs[k] - 8, cy - 8, 0.46f, 5, 16, 1.5f, kText);
                fx::roundRect(xs[k] + 3, cy - 8, 0.46f, 5, 16, 1.5f, kText);
            }
            continue;
        }
        fx::roundRect(xs[k] - r, cy - r, 0.44f, 2 * r, 2 * r, r, kSel);
        if (k == 0) {
            const bool on = currentSubChoice(app) != 0;
            fx::roundRect(xs[k] - 9, cy - 6, 0.45f, 18, 12, 3, on ? kText : kDim);
            textCentered("CC", xs[k], cy - 6, 0.34f, kSel, 0.46f);
        } else if (k == 1 || k == 3) {
            const float d = k == 1 ? -1 : 1;
            C2D_DrawTriangle(xs[k] + d * 10, cy, kText, xs[k] + d * 3, cy - 6, kText, xs[k] + d * 3, cy + 6, kText, 0.46f);
            C2D_DrawTriangle(xs[k] + d * 3, cy, kText, xs[k] - d * 4, cy - 6, kText, xs[k] - d * 4, cy + 6, kText, 0.46f);
            textCentered("10", xs[k], cy + 5, 0.3f, kDim, 0.46f);
        } else {  // options: three dots
            for (int j = -1; j <= 1; ++j) C2D_DrawCircleSolid(xs[k] + j * 6, cy, 0.46f, 2.2f, kText);
        }
    }
    s_homeBtnShown = true;
    // a row of small facts
    float y = cy + 30;
    {
        // Fixed slots, each as wide as its longest text, so a number getting longer (the buffer's 9 -> 10 -> 100 KB)
        // never moves the others.
        const std::string chips[3] = {buffering ? "Loading" : s_player.paused() ? "Paused" : "Playing",
                                      "Vol " + std::to_string((int)lround(s_player.volume() * 100)) + "%",
                                      std::to_string(std::max(0, s_player.bufferedKB())) + " KB"};
        const char* widest[3] = {"Loading", "Vol 200%", "88888 KB"};
        float ws[3], total = 0;
        for (int i = 0; i < 3; ++i) ws[i] = textWidthOf(widest[i], 0.38f) + 14, total += ws[i] + 6;
        float x = cx - (total - 6) / 2;
        for (int i = 0; i < 3; ++i) {
            fx::roundRect(x, y, 0.44f, ws[i], 15, 7.5f, fx::alpha(kSel, 0xC0));
            textCentered(chips[i], x + ws[i] / 2, y + 1, 0.38f, i == 0 ? kText : kDim, 0.45f);
            x += ws[i] + 6;
        }
    }
    std::string err = s_player.error();
    if (!err.empty()) textZ(clip(err, (size_t)(W / 5.6f)), 8, y + 19, 0.38f, C2D_Color32(0xFF, 0x90, 0x90, 0xFF), 0.45f);
    // the buttons' help at the very bottom (it wraps upward), and where the swipes go just above it
    const float hintTop = hintFit("[A] pause  [B] stop  Up/Down volume  [Y] subtitles  [X] screen off  SELECT options  Hold START: browse",
                                  6, H - 16, 0.34f, kDim);
    const float hy = std::max(y + 22, hintTop - 21);
    s_handleY = hy;
    const std::string upName = yt ? "Recommended" : s_optEpisodes ? "Episodes" : "";
    // (each arrow points the way to swipe: right for About, up for Recommended / Episodes, left for Comments)
    auto tab = [&](float x, float w, const std::string& label, int dir) {  // dir: 1 right, 0 up, -1 left
        fx::roundRect(x, hy, 0.44f, w, 17, 8.5f, fx::alpha(kSel, 0xA0));
        const float lw = textWidthOf(label, 0.36f), gw = lw + 11;  // the label and its arrow, centered together
        const float gx = x + (w - gw) / 2, my = hy + 8.5f;
        float ax, tx;
        if (dir < 0) ax = gx + 3, tx = gx + 11;
        else ax = gx + lw + 8, tx = gx;
        if (dir == 0) C2D_DrawTriangle(ax - 4, my + 2.5f, kDim, ax + 4, my + 2.5f, kDim, ax, my - 3, kDim, 0.45f);
        else C2D_DrawTriangle(ax + dir * 3, my, kDim, ax - dir * 2, my - 4.5f, kDim, ax - dir * 2, my + 4.5f, kDim, 0.45f);
        textZ(label, tx, hy + 2, 0.36f, kDim, 0.45f);
    };
    const float tw = std::min(100.0f, (W - 24) / 3);
    tab(6, tw, "About", 1);
    if (!upName.empty()) tab(cx - tw / 2, tw, upName, 0);
    if (yt) tab(W - 6 - tw, tw, "Comments", -1);
}

// Home (no sheet): a swipe opens a sheet; a tap on a control does it. Called with every frame's keys.
static void playerHomeTouch(App& app, u32 down, u32 held, bool controls) {
    touchPosition t;
    if (down & KEY_TOUCH) {
        applog::readTouch(t);
        // (the timeline and the skip button have the finger)
        s_ht.on = !(t.py >= kSkipBtnY && t.py <= 92);
        s_ht.sx = s_ht.lx = t.px, s_ht.sy = s_ht.ly = t.py;
        return;
    }
    if (!s_ht.on) return;
    if (held & KEY_TOUCH) {
        applog::readTouch(t);
        s_ht.lx = t.px, s_ht.ly = t.py;
        return;
    }
    s_ht.on = false;  // let go
    const float dx = s_ht.lx - s_ht.sx, dy = s_ht.ly - s_ht.sy;
    if (fabsf(dy) > 40 && dy < 0 && fabsf(dy) > 1.3f * fabsf(dx)) {
        panelOpen(app, kPanelUp);
    } else if (fabsf(dx) > 50 && fabsf(dx) > 1.3f * fabsf(dy)) {
        panelOpen(app, dx < 0 ? kPanelComments : kPanelAbout);
    } else if (fabsf(dx) < 8 && fabsf(dy) < 8) {  // a tap
        const float x = s_ht.sx, y = s_ht.sy;
        if (s_handleY >= 0 && y >= s_handleY - 4 && y <= s_handleY + 21) {
            const float tw = std::min(100.0f, (s_W - 24) / 3);
            if (x < 6 + tw) panelOpen(app, kPanelAbout);
            else if (x > s_W - 6 - tw) panelOpen(app, kPanelComments);
            else panelOpen(app, kPanelUp);
            return;
        }
        if (!controls || !s_homeBtnShown) return;
        for (int k = 0; k < 5; ++k) {
            const HomeBtn& b = s_homeBtn[k];
            if ((x - b.x) * (x - b.x) + (y - b.y) * (y - b.y) > (b.r + 5) * (b.r + 5)) continue;
            if (k == 0) toggleSubtitles(app);
            else if (k == 2) s_player.togglePause(), app.osdUntil = osGetTime() + 3000;
            else if (k == 4) toggleOptions(app);
            else {
                const double step = k == 1 ? -10 : 10;
                s_player.seek(std::max(0.0, s_player.position() + step));
                showToast(app, (step > 0 ? "+10 s  -> " : "-10 s  -> ") + clockText(s_player.position()));
                app.osdUntil = osGetTime() + 3000;
            }
            return;
        }
    }
}

// The page on top again from the start (after a change to it).
static void ytReload(App& app) {
    if (s_yt.empty()) return;
    YtList& l = s_yt.back();
    ++s_ytGen;
    l.loading = l.loaded = false;
    l.next.clear();
    l.error.clear();
    ytHeadRows(app, l);
}

static void ytPostComment(App& app, const std::string& textIn) {
    if (s_yt.empty() || s_yt.back().kind != YtKind::Comments || s_ytJob) return;
    std::string params = s_yt.back().createParams;
    unsigned gen = s_ytGen;
    ytQuick([params, textIn](std::string& err) { return ytapi::postComment(params, textIn, err); },
            [&app, gen](bool ok, const std::string& err) {
                app.status = ok ? "Comment posted." : err;
                if (ok && gen == s_ytGen) ytReload(app);
            });
}

static void ytCreatePlaylist(App& app, const std::string& name) {
    if (s_yt.empty() || s_yt.back().kind != YtKind::SaveTo || s_ytJob) return;
    std::string video = s_yt.back().arg;
    unsigned gen = s_ytGen;
    ytQuick([name, video](std::string& err) { return ytapi::playlistCreate(name, video, 0, err); },
            [&app, gen, name](bool ok, const std::string& err) {
                app.status = ok ? "Made the playlist \"" + name + "\" (private), with this video in it." : err;
                if (ok && gen == s_ytGen) ytReload(app);
            });
}

static void ytToggleSave(App& app) {
    if (s_yt.empty() || s_ytJob) return;
    YtList& l = s_yt.back();
    if (l.kind != YtKind::SaveTo || l.cursor >= l.rows.size()) return;
    ytapi::SaveTarget t = l.rows[l.cursor].target;
    std::string video = l.arg;
    bool add = !t.contains;
    unsigned gen = s_ytGen;
    size_t at = l.cursor;
    ytQuick([t, video, add](std::string& err) { return ytapi::playlistEdit(t.id, video, add, err); },
            [&app, gen, at, add, t](bool ok, const std::string& err) {
                if (!ok) {
                    app.status = err;
                    return;
                }
                app.status = (add ? "Saved to " : "Taken out of ") + t.title + ".";
                if (gen != s_ytGen || s_yt.empty() || at >= s_yt.back().rows.size()) return;
                YtRow& row = s_yt.back().rows[at];
                row.target.contains = add;
                row.label = (add ? "[x]  " : "[  ]  ") + row.target.title;
            });
}

static void ytGuestToggle(App& app) {
    if (s_yt.empty()) return;
    YtList& l = s_yt.back();
    ytapi::Item ch;
    ch.kind = ytapi::Kind::Channel;
    if (l.kind == YtKind::Video) ch.id = l.det.channelId, ch.title = l.det.channel, ch.thumb = l.det.channelThumb;
    else ch.id = l.arg, ch.title = l.title;
    if (ch.id.empty()) return;
    bool on = !ytapi::guestSubscribed(ch.id);
    ytapi::guestSubscribe(ch, on);
    app.status = on ? "Subscribed to " + ch.title + " (kept on this 3DS)." : "Unsubscribed from " + ch.title + ".";
    size_t keep = l.cursor;
    std::vector<YtRow> tail;  // (a channel's loaded videos stay)
    if (l.kind == YtKind::Channel)
        for (YtRow& r : l.rows)
            if (r.action == YtItem) tail.push_back(std::move(r));
    ytHeadRows(app, l);
    for (YtRow& r : tail) l.rows.push_back(std::move(r));
    l.cursor = std::min(keep, l.rows.size() - 1);
}

static void ytActivate(App& app) {
    if (s_yt.empty()) return;
    YtList& l = s_yt.back();
    if (l.cursor >= l.rows.size()) return;
    const YtRow row = l.rows[l.cursor];
    switch (row.action) {
        case YtItem: return ytOpenItem(app, row.item);
        case YtPlay: return ytPlay(app, l.video, false, false);
        case YtPlayPc: return ytPlay(app, l.video, true, false);
        case YtDownload: {
            app.current = MetaItem();
            app.current.id = "yt:" + l.video.id;
            app.current.type = "youtube";
            app.current.name = l.video.title;
            app.current.poster = l.video.thumb;
            app.videoId = "yt:" + l.video.id;
            app.videoLabel = l.video.title;
            return downloadForOffline(app, ytDownloadStream(l.video));
        }
        case YtLike:
        case YtDislike:
        case YtSubscribe:
            return ytLikeOrSubscribe(app, row.action);
        case YtOpenChannel: {
            ytapi::Item ch;
            ch.kind = ytapi::Kind::Channel;
            ch.id = l.det.channelId;
            ch.title = l.det.channel;
            return ytOpenItem(app, ch);
        }
        case YtChannelTab:
            l.tab = 1 - l.tab;
            ++s_ytGen;
            l.loading = l.loaded = false;
            l.next.clear();
            l.error.clear();
            l.cursor = 0;
            ytHeadRows(app, l);
            return;
        case YtSignIn: return ytStartSignIn(app);
        case YtAccountRow: return ytOpenSection(app, 4);
        case YtSignOut:
            ytapi::signOut();
            app.status = "Signed out of YouTube.";
            return ytOpenSection(app, 4);
        case YtSearchRow:
            kb_open_for("Search YouTube", 100, kYtKeyboard);
            return;
        case YtSearchKind: {
            std::vector<std::string> opts(kYtFilters, kYtFilters + 5);
            openDropdown(app, "Show", opts, s_ytFilter, [](App& a, size_t i) {
                s_ytFilter = (int)i;
                ytOpenSection(a, 3);
            });
            return;
        }
        case YtChannelsRow: {
            YtList c;
            c.kind = YtKind::Channels;
            c.title = ytapi::signedIn() ? "Your channels" : "Your channels (on this 3DS)";
            return ytPush(app, std::move(c));
        }
        case YtComments: {
            YtList c;
            c.kind = YtKind::Comments;
            c.arg = l.arg;
            c.title = "Comments: " + l.title;
            return ytPush(app, std::move(c));
        }
        case YtComment: {
            // In a comment's replies, or one with none yet: A replies, with our keyboard
            if (!l.replies.empty() || row.comment.replyCount <= 0 || row.comment.replies.empty()) {
                l.rows[l.cursor].full = true;
                const unsigned gen = s_ytGen;
                commentReply(app, row.comment, l.replies.empty() ? "" : l.parent.replyParams, [gen](App& app) {
                    if (gen == s_ytGen) ytReload(app);
                });
                return;
            }
            if (row.full) return;
            if (row.comment.replyCount > 0 && !row.comment.replies.empty()) {  // its replies (the whole comment above them)
                YtList c;
                c.kind = YtKind::Comments;
                c.arg = l.arg;
                c.replies = row.comment.replies;
                c.parent = row.comment;
                c.title = "Replies to " + row.comment.author;
                return ytPush(app, std::move(c));
            }
            l.rows[l.cursor].full = true;  // the rest of it, here
            return;
        }
        case YtPostComment:
            kb_open_for("Your comment", 300, kYtCommentKeyboard);
            return;
        case YtSaveTo: {
            YtList c;
            c.kind = YtKind::SaveTo;
            c.arg = l.arg;
            c.title = "Save to a playlist";
            return ytPush(app, std::move(c));
        }
        case YtSaveTarget: return ytToggleSave(app);
        case YtNewPlaylist:
            kb_open_for("The new playlist's name", 100, kYtPlaylistKeyboard);
            return;
        case YtHistory: {
            YtList c;
            c.kind = YtKind::History;
            c.title = "Watch history";
            return ytPush(app, std::move(c));
        }
        case YtHistoryClear: {
            ytapi::historyClear();
            ytSeenLoad();
            s_ytSeen.clear();
            ytSeenWrite();
            showToast(app, "Watch history cleared");
            l.rows.clear();
            l.fromYoutube = false;
            ytHeadRows(app, l);
            l.cursor = 0;
            return;
        }
        case YtMyPlaylists: {
            YtList c;
            c.kind = YtKind::Playlists;
            c.title = "Your playlists";
            return ytPush(app, std::move(c));
        }
        case YtPlayAll:
            for (size_t i = 0; i < l.rows.size(); ++i)
                if (ytPlayable(l.rows[i])) {
                    l.cursor = i;
                    return ytPlay(app, l.rows[i].item, false, false);
                }
            app.status = "Nothing to play yet.";
            return;
        case YtGuestSub: return ytGuestToggle(app);
        default:
            return;
    }
}

// Y / X on a comment in the YouTube tab: like / dislike it (again: taken back), as in the comments panel
static void ytTabCommentVote(App& app, YtRow& row, int how) {
    if (!ytapi::signedIn()) {
        showToast(app, "Sign in on the YouTube tab to like comments");
        return;
    }
    if (s_ytShortJob) {
        showToast(app, "Still busy, try again in a moment");
        return;
    }
    ytapi::Comment& c = row.comment;
    const int now = c.myVote == how ? 0 : how, was = c.myVote;
    const std::string act = now > 0 ? c.likeAct : now < 0 ? c.dislikeAct : was > 0 ? c.unlikeAct : c.undislikeAct;
    if (act.empty()) {
        showToast(app, "YouTube gave no like button for this comment");
        return;
    }
    c.myVote = now;
    struct R {
        bool ok = false;
        std::string err;
    };
    R* r = new R();
    const std::string key = c.likeAct;  // (finds the row again: the list may have changed meanwhile)
    startJob(s_ytShortJob, "YouTube comment", [r, act] { r->ok = ytapi::commentAction(act, r->err); },
             [r, &app, key, was](bool canceled) {
                 if (!canceled && !r->ok) {
                     for (YtList& l : s_yt)
                         for (YtRow& x : l.rows)
                             if (x.action == YtComment && x.comment.likeAct == key) x.comment.myVote = was;
                     showToast(app, "Couldn't: " + r->err);
                 }
                 delete r;
             }) ||
        (delete r, false);
}

static void ytKeysAskInput(App& app, u32 down);  // (with drawYtKeysAsk, further on)

static void ytInput(App& app, u32 down, u32 repeat) {
    if (!ytkeys::ready()) {
        ytKeysAskInput(app, down);
        if (!ytkeys::ready()) return;
        s_yt.clear();  // (downloaded: the tab opens as usual)
    }
    if (s_yt.empty()) ytOpenSection(app, s_ytSection);
    YtList& l = s_yt.back();
    size_t n = l.rows.size();
    if (n) {
        if (repeat & (KEY_DOWN | KEY_UP | KEY_ZR | KEY_ZL)) l.free = false;  // (the page follows the cursor again)
        if (repeat & KEY_DOWN) l.cursor = std::min(n - 1, l.cursor + 1);
        if ((repeat & KEY_UP) && l.cursor > 0) --l.cursor;
        if (repeat & KEY_ZR) l.cursor = std::min(n - 1, l.cursor + 4);
        if (repeat & KEY_ZL) l.cursor = l.cursor > 4 ? l.cursor - 4 : 0;
    }
    const YtRow* row = l.cursor < n ? &l.rows[l.cursor] : nullptr;
    if (down & KEY_A) {
        ytActivate(app);
    } else if (down & KEY_B) {
        if (s_yt.size() > 1) {
            ++s_ytGen;
            s_yt.pop_back();
            s_yt.back().loading = false;  // (asked again if its answer was dropped)
        }
    } else if ((down & (KEY_Y | KEY_X)) && row && row->action == YtComment) {
        ytTabCommentVote(app, l.rows[l.cursor], (down & KEY_Y) ? 1 : -1);
    } else if ((down & KEY_Y) && !s_ytJob) {  // the page afresh
        l.free = false;
        ytReload(app);
        app.status = "Refreshing...";
    } else if ((down & KEY_X) && row && row->action == YtItem && !row->item.channelId.empty()) {
        ytapi::Item ch;
        ch.kind = ytapi::Kind::Channel;
        ch.id = row->item.channelId;
        ch.title = row->item.channel;
        ytOpenItem(app, ch);
    } else if ((down & KEY_SELECT) && ytTopLevel() && s_ytSection == 3) {
        kb_open_for("Search YouTube", 100, kYtKeyboard);
    } else if (down & KEY_SELECT) {  // the log, e.g. after a video failed (as on the sources list)
        openLogView();
    }
}

// ---- drawing ----

static float ytRowH(const YtRow& r) {
    if (r.action == YtComment) return 18 + 12 * (float)(r.full ? r.lines.size() : std::min<size_t>(3, r.lines.size())) + 4;
    return r.action == YtItem ? 58 : r.action == YtSearchRow ? 26 : 20;
}

static std::string ytMeta(const ytapi::Item& it) {
    std::string s;
    auto add = [&s](const std::string& t) {
        if (t.empty()) return;
        if (!s.empty()) s += "  -  ";
        s += t;
    };
    if (it.kind == ytapi::Kind::Short) add("Short");
    if (it.kind == ytapi::Kind::Playlist) add("Playlist");
    add(it.views);
    add(it.age);
    return s;
}

// YouTube's rows from y (content row 0's top on this screen), between x0 and x1, those between clipTop and
// clipBottom; the posters they need go into want.
// A YouTube list of videos is a page going on from the top screen to the bottom one (as the Board), not the picked
// one's details below (Settings > Bottom screen can have those; a video's own page keeps them).
static bool ytPaged(const YtList& l);
static bool ytPagedNow() { return !s_yt.empty() && ytPaged(s_yt.back()); }
static bool ytPaged(const YtList& l) {
    if (l.kind == YtKind::Video || s_bottomInfo) return false;
    for (const YtRow& r : l.rows)
        if (r.action == YtItem || r.action == YtComment) return true;  // (comments: across both screens too)
    return false;
}
static float ytTopH() { return portrait() ? 400.0f : 240.0f; }
static float ytBottomH() { return portrait() ? 320.0f : 240.0f; }
static const float kYtTop = 24, kYtHintBand = 20;
static float ytSpan() { return ytTopH() + ytBottomH() - kYtTop - kYtHintBand; }  // the page's height in view
static float ytTopSpan() { return ytTopH() - kYtTop - railBottom(); }  // ... a page on the top screen only (a video's)
static float ytViewSpan(const YtList& l) { return ytPaged(l) ? ytSpan() : ytTopSpan(); }

static void drawYtRows(const YtList& l, float y, float x0, float x1, float clipTop, float clipBottom, std::vector<std::string>& want) {
    const float lx = x0, rightX = x1, top = clipTop, bottomY = clipBottom;
    const size_t chars = (size_t)((rightX - lx) / 6.6f);
    for (size_t i = 0; i < l.rows.size(); ++i) {
        const YtRow& r = l.rows[i];
        float h = ytRowH(r);
        if (y + h < top - 2 || y > bottomY) {
            if (r.action == YtItem && y > bottomY && y < bottomY + 3 * 58) want.push_back(r.item.thumb);  // the next few
            y += h;
            continue;
        }
        bool sel = i == l.cursor;
        u32 bg = sel ? kSel : kBg;
        if (sel) fx::roundRect(lx - 2, y, 0.4f, rightX - lx, h - 2, 6, kSel);
        {
            const float hy = std::max(y, top), hb = std::min(y + h, bottomY);
            topHit(lx - 2, hy, rightX - lx, hb - hy, [i](App& a) {  // (as a tap: picked, again: opened)
                if (s_yt.empty() || i >= s_yt.back().rows.size()) return false;
                a.chip = -1;
                if (s_yt.back().cursor == i) return true;
                s_yt.back().cursor = i, s_yt.back().free = true;
                return false;
            }, false);
        }
        if (r.action == YtComment) {
            const ytapi::Comment& c = r.comment;
            std::string meta = c.author + (c.age.empty() ? "" : "  -  " + c.age) + (c.likes.empty() ? "" : "  -  " + c.likes + " likes") +
                               (c.myVote > 0 ? "  -  you liked it" : c.myVote < 0 ? "  -  you disliked it" : "");
            if (c.replyCount > 0 && !r.full) meta += "  -  " + std::to_string(c.replyCount) + (c.replyCount == 1 ? " reply" : " replies");
            text(clip(meta, (size_t)((rightX - lx) / 5.2f)), lx + 6, y + 2, 0.4f, kDim);
            size_t n = r.full ? r.lines.size() : std::min<size_t>(3, r.lines.size());
            for (size_t k = 0; k < n; ++k) {
                float ly = y + 17 + k * 12;
                if (ly > bottomY || ly + 12 < top - 2) continue;
                bool cut = !r.full && k == 2 && r.lines.size() > 3;
                text(cut ? clip(r.lines[k] + "...", 200) : r.lines[k], lx + 6, ly, 0.42f, kText);
            }
            y += h;
            continue;
        }
        if (r.action == YtSearchRow) {  // a search bar: a field with a magnifier
            const float bh = h - 4, bx = lx + 2, bwid = rightX - lx - 6;
            fx::roundRect(bx, y + 1, 0.41f, bwid, bh, bh / 2, sel ? kGlow : kDim);
            fx::roundRect(bx + 1.5f, y + 2.5f, 0.42f, bwid - 3, bh - 3, bh / 2 - 1.5f, sel ? kSel : kBg);
            const float mx = bx + 13, my = y + 1 + bh / 2 - 1;
            C2D_DrawCircleSolid(mx, my, 0.43f, 5, kText);
            C2D_DrawCircleSolid(mx, my, 0.44f, 3.4f, sel ? kSel : kBg);
            C2D_DrawLine(mx + 3, my + 3, kText, mx + 7, my + 7, kText, 1.8f, 0.44f);
            const bool empty = s_ytQuery.empty();
            text(clip(empty ? "Search YouTube" : s_ytQuery, chars - 4), bx + 26, y + 1 + bh / 2 - 7, 0.48f, empty ? kDim : kText);
            y += h;
            continue;
        }
        if (r.action != YtItem) {
            text(clip(r.label, chars), lx + 6, y + 1, 0.48f, r.action == YtInfo ? kDim : kText);
            y += h;
            continue;
        }
        const ytapi::Item& it = r.item;
        if (!it.thumb.empty()) want.push_back(it.thumb);
        float tx = lx + 2, ty = y + 2, tw = 96, th = 54, rc[4];
        if (!it.thumb.empty() && s_posters.draw(it.thumb, tx, ty, tw, th, 0.45f, rc)) {
            fx::roundCorners(rc[0], rc[1], 0.47f, rc[2], rc[3], it.kind == ytapi::Kind::Channel ? rc[2] / 2 : 4, bg);
        } else {
            fx::roundRect(tx, ty, 0.45f, tw, th, 4, fx::shimmer(kSel, tx + ty));
        }
        const float seen = it.kind == ytapi::Kind::Video ? ytSeenPart(it.id) : 0, up = seen > 0 ? 5 : 0;
        if (seen > 0) {  // (how far it was watched)
            fx::roundRect(tx + 2, ty + th - 5, 0.48f, tw - 4, 3, 1.5f, fx::alpha(kBlack, 0xC0));
            fx::roundRect(tx + 2, ty + th - 5, 0.49f, std::max(3.0f, (tw - 4) * seen), 3, 1.5f, kBar);
        }
        if (!it.length.empty() && it.kind != ytapi::Kind::Channel) {
            C2D_Text t;
            C2D_TextParse(&t, s_buf, it.length.c_str());
            float w, hh;
            C2D_TextGetDimensions(&t, 0.36f, 0.36f, &w, &hh);
            fx::roundRect(tx + tw - w - 6, ty + th - 13 - up, 0.48f, w + 4, 12, 3, fx::alpha(kBlack, 0xC0));
            textZ(it.length, tx + tw - w - 4, ty + th - 13 - up, 0.36f, C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF), 0.49f);  // (white on the black box, whatever the theme)
        }
        float x = tx + tw + 6, wrap = rightX - x - 4;
        const size_t small = (size_t)(wrap / 5.2f);
        std::vector<std::string> lines = wrapLines(it.title, wrap, 0.44f);
        for (size_t k = 0; k < lines.size() && k < 2; ++k)
            text(k == 1 && lines.size() > 2 ? clip(lines[k] + "...", 200) : lines[k], x, y + 2 + k * 13, 0.44f, kText);
        float my = y + 2 + std::min<size_t>(2, std::max<size_t>(1, lines.size())) * 13 + 1;
        if (it.kind == ytapi::Kind::Channel) {
            text(clip(it.views, small), x, my, 0.38f, kDim);
            if (!it.length.empty()) text(clip(it.length, small), x, my + 11, 0.38f, kDim);
        } else {
            if (!it.channel.empty()) text(clip(it.channel, small), x, my, 0.38f, kDim), my += 11;
            text(clip(ytMeta(it), small), x, my, 0.38f, kDim);
        }
        y += h;
    }
}

static void drawYtTop(App& app) {
    targetClear(s_top, kBg);
    sceneBegin(s_top);
    const float lx = railLeft() + 6, top = 24, bottomY = s_H - railBottom(), viewH = bottomY - top, rightX = s_W - 4;
    const size_t chars = (size_t)((rightX - lx) / 6.6f);
    C2D_DrawRectSolid(0, 0, 0.52f, s_W, 20, kBar);
    YtList* lp = s_yt.empty() ? nullptr : &s_yt.back();
    if (!lp) return;
    YtList& l = *lp;
    if (!ytTopLevel()) textZ(clip(l.title, chars), lx + 4, 3, 0.5f, kText, 0.56f);
    float yc = 0, total = 0;
    for (size_t i = 0; i < l.rows.size(); ++i) {
        if (i == l.cursor) yc = total;
        total += ytRowH(l.rows[i]);
    }
    float ch = l.cursor < l.rows.size() ? ytRowH(l.rows[l.cursor]) : 20;
    if (ytPaged(l)) {  // a page across both screens: it moves only to keep the cursor in view (or by stick / finger)
        const float span = ytSpan();
        if (!l.free) {
            if (yc < l.target + 4) l.target = yc - 4;
            if (yc + ch > l.target + span - 4) l.target = yc + ch - span + 4;
        }
        l.target = std::max(0.0f, std::min(l.target, total - span));
        l.scroll = fx::ease(l.scroll, l.target, 0.3f);
    } else if (l.free) {  // moved by the stick: stays where it was put
        l.target = std::max(0.0f, std::min(l.target, total - viewH));
        l.scroll = fx::ease(l.scroll, l.target, 0.3f);
    } else {  // scrolls to keep the cursor's row in the middle
        float target = std::max(0.0f, std::min(yc - (viewH - ch) / 2, total - viewH));
        l.scroll = l.target = fx::ease(l.scroll, target, 0.3f);
    }
    std::vector<std::string> want;
    if (l.cursor < l.rows.size() && !l.rows[l.cursor].item.thumb.empty()) want.push_back(PosterCache::big(l.rows[l.cursor].item.thumb));
    if (l.kind == YtKind::Video && !l.video.thumb.empty()) want.push_back(PosterCache::big(l.video.thumb));
    drawYtRows(l, top - l.scroll, lx, rightX, top, bottomY, want);
    s_posters.want(want);
    if (l.rows.size() > 0 && total > viewH) {  // where in the list
        float bh = std::max(12.0f, viewH * viewH / total), by = top + (viewH - bh) * (l.scroll / std::max(1.0f, total - viewH));
        fx::roundRect(s_W - 3, by, 0.45f, 2.5f, bh, 1, kDim);
    }
    if (l.loading && !s_job) {
        bool items = false;
        for (const YtRow& r : l.rows) items = items || r.action == YtItem;
        float sy = items ? bottomY - 12 : std::min(bottomY - 20, top + total - l.scroll + 20);
        fx::spinner((lx + rightX) / 2, sy, 7, 0.6f, kDim);
    } else if (!l.error.empty() && !s_job) {
        text(l.error, lx + 6, std::min(bottomY - 20, top + total - l.scroll + 6), 0.42f, kDim, rightX - lx - 8);
    }
    drawJobBanner();
}

static void drawYtBottom(App& app) {
    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    if (kb_active()) {
        sceneBegin(s_bottom, true);  // (the keyboard stays unturned)
        kb_draw_bottom();
        s_kbDrawn = true;
        return;
    }
    const bool tall = portrait();  // turned: narrow, so the words go under the pictures
    const float W = s_W, mid = s_W / 2;
    std::string hints = "[A] open  [B] back  [Y] refresh  SELECT log  [L]/[R] tabs";
    if (!s_yt.empty() && ytPaged(s_yt.back())) {  // the page going on from the top screen
        YtList& l = s_yt.back();
        std::vector<std::string> want;
        drawYtRows(l, kYtTop - l.scroll - ytTopH(), 6, W - 4, 0, s_H - kYtHintBand, want);
        s_posters.want(want);
        const YtRow* row = l.cursor < l.rows.size() ? &l.rows[l.cursor] : nullptr;
        if (row && row->action == YtItem)
            hints = row->item.kind == ytapi::Kind::Short ? "[A] play  [Y] refresh  [B] back"
                  : row->item.kind == ytapi::Kind::Channel ? "[A] open the channel  [B] back"
                  : row->item.kind == ytapi::Kind::Playlist ? "[A] open the playlist  [B] back"
                  : "[A] page  [X] channel  [Y] refresh  [B] back";
        else if (row && row->action == YtComment)
            hints = l.replies.empty() && row->comment.replyCount > 0 && !row->comment.replies.empty()
                        ? "[A] replies  [Y] like  [X] dislike  [B] back"
                        : "[A] reply  [Y] like  [X] dislike  [B] back";
        if (l.loading && !s_job) fx::spinner(mid, s_H - kYtHintBand - 12, 7, 0.6f, kDim);
        C2D_DrawRectSolid(0, s_H - kYtHintBand, 0.58f, W, kYtHintBand, kBg);
        hintFit(hints, 6, s_H - 18, 0.4f, kDim, 0.6f);
        drawStatus(app.status, s_H - kYtHintBand - 4);
        return;
    }
    if (!s_yt.empty()) {
        YtList& l = s_yt.back();
        const YtRow* row = l.cursor < l.rows.size() ? &l.rows[l.cursor] : nullptr;
        float rc[4];
        if (row && row->action == YtItem) {  // (Settings > Bottom screen: the picked one's details)
            const ytapi::Item& it = row->item;
            float y = 6, x = 6;
            const float pw = tall ? W - 12 : 176, ph = tall ? 110 : 99;
            bool pic = false;
            if (!it.thumb.empty() && s_posters.draw(PosterCache::big(it.thumb), 6, 6, pw, ph, 0.4f, rc)) {
                fx::roundCorners(rc[0], rc[1], 0.42f, rc[2], rc[3], 6, kBg);
                pic = true;
            } else if (!it.thumb.empty() && s_posters.draw(it.thumb, 6, 6, pw, ph, 0.4f, rc)) {
                pic = true;
            }
            if (pic && tall) y = rc[1] + rc[3] + 6;
            else if (pic) x = rc[0] + rc[2] + 8;
            float titleY = 112;
            if (tall) {  // the title first, then the facts on one line each
                std::vector<std::string> tl = wrapLines(it.title, W - 12, 0.5f);
                for (size_t k = 0; k < tl.size() && k < 3; ++k, y += 16) text(tl[k], 6, y, 0.5f, kText);
                y += 2;
            }
            float ry = y, rw = W - 6 - x;
            if (it.kind == ytapi::Kind::Channel) {
                text(it.views, x, ry, 0.42f, kDim, rw), ry += 26;
                if (!it.length.empty()) text(it.length, x, ry, 0.42f, kDim, rw);
            } else {
                if (!it.channel.empty()) text(clip(it.channel, 40), x, ry, 0.42f, kText, rw), ry += tall ? 14 : 26;
                if (tall) {
                    std::string m = ytMeta(it) + (it.length.empty() ? "" : "  -  " + it.length);
                    text(m, x, ry, 0.4f, kDim, rw);
                } else {
                    if (!it.views.empty()) text(it.views, x, ry, 0.4f, kDim, rw), ry += 13;
                    if (!it.age.empty()) text(it.age, x, ry, 0.4f, kDim, rw), ry += 13;
                    if (!it.length.empty()) text(it.length, x, ry, 0.4f, kDim, rw);
                }
            }
            if (!tall) scrollText(it.title, 6, titleY, 308, 96, 0.5f, kText);
            hints = it.kind == ytapi::Kind::Short ? "[A] play  [Y] refresh  [B] back"
                  : it.kind == ytapi::Kind::Channel ? "[A] open the channel  [B] back"
                  : it.kind == ytapi::Kind::Playlist ? "[A] open the playlist  [B] back"
                  : "[A] page  [X] channel  [Y] refresh  [B] back";
        } else if (l.kind == YtKind::Video) {
            const ytapi::Details& d = l.det;
            float y = 6, x = 6;
            if (!l.video.thumb.empty() && s_posters.draw(PosterCache::big(l.video.thumb), 6, 6, 128, 72, 0.4f, rc)) {
                fx::roundCorners(rc[0], rc[1], 0.42f, rc[2], rc[3], 6, kBg);
                x = rc[0] + rc[2] + 8;
            }
            float rw = W - 6 - x;
            std::string ch = d.channel.empty() ? l.video.channel : d.channel;
            if (!ch.empty()) text(clip(ch, 30), x, y, 0.42f, kText, rw), y += 14;
            if (!d.subs.empty()) text(d.subs, x, y, 0.38f, kDim, rw), y += 12;
            std::string v = d.views.empty() ? l.video.views : d.views;
            if (!v.empty()) text(v, x, y, 0.38f, kDim, rw), y += 12;
            std::string age = d.age.empty() ? l.video.age : d.age;
            if (!age.empty()) text(age, x, y, 0.38f, kDim, rw), y += 12;
            if (!d.likes.empty()) text(d.likes + " likes", x, y, 0.38f, kDim, rw);
            std::string title = d.title.empty() ? l.video.title : d.title;
            float ty = std::max(84.0f, y + 14);
            std::vector<std::string> tl = wrapLines(title, W - 16, 0.46f);
            for (size_t k = 0; k < tl.size() && k < 3; ++k) text(tl[k], 6, ty + k * 14, 0.46f, kText);
            ty += std::min<size_t>(3, tl.size()) * 14 + 4;
            if (!d.description.empty()) scrollText(d.description, 6, ty, W - 12, s_H - 26 - ty, 0.4f, kDim);
            else if (l.loading) fx::spinner(mid, ty + 30, 7, 0.6f, kDim);
            hints = "[A] choose  [B] back  [Y] refresh  SELECT log";
        } else if (row) {
            std::string about = row->action == YtSignIn ? "Shows a code to enter on a phone or PC (at google.com/device, or the address it shows)."
                              : row->action == YtSearchRow ? "Search for any video, channel, playlist or Short."
                              : row->action == YtSearchKind ? "What the search shows (A: choose)."
                              : row->action == YtChannelTab ? "A switches between the channel's videos and its Shorts."
                              : row->action == YtChannelsRow ? "The channels you're subscribed to."
                              : row->action == YtSignOut ? "Signs this console out of your YouTube account." : "";
            if (!s_ytCode.empty() && s_ytSection == 4 && ytTopLevel()) {
                textCentered("Go to", mid, 30, 0.5f, kDim);
                textCentered(s_ytVerify, mid, 48, 0.6f, kText);
                textCentered("and enter", mid, 82, 0.5f, kDim);
                textCentered(s_ytCode, mid, 102, 1.1f, kGlow);
                textCentered("(this page updates by itself)", mid, 150, 0.42f, kDim);
            } else if (!about.empty()) {
                text(about, 6, 8, 0.46f, kText, W - 12);
            }
        }
    }
    float ht = hintFit(hints, 6, s_H - 18, 0.4f, kDim);
    drawStatus(app.status, ht - 4);
}

static const char* const kYtKeysAsk[] = {
    "YouTube needs a few keys that STREDS doesn't",
    "ship with. They're downloaded once from STREDS's",
    "server and kept on the SD card.",
    "",
    "If you sign in, STREDS acts as YouTube's TV app",
    "on your account (likes, subscribing, playlists).",
    "No account has been reported banned for apps",
    "like this, but it isn't made by Google: use it",
    "at your own risk.",
};

static void drawYtKeysAsk(App& app) {
    targetClear(s_top, kBg);
    sceneBegin(s_top);
    C2D_DrawRectSolid(0, 0, 0.52f, s_W, 20, kBar);
    textZ("YouTube", railLeft() + 10, 3, 0.5f, kText, 0.56f);
    textCentered("YouTube isn't set up yet", s_W / 2, s_H / 2 - 20, 0.6f, kText);
    textCentered("The bottom screen says what it needs.", s_W / 2, s_H / 2 + 6, 0.45f, kDim);
    drawRail(app);
    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom);
    float y = 10;
    for (const char* line : kYtKeysAsk) textZ(line, 12, y, 0.45f, kText, 0.5f), y += 15;
    const int st = ytkeys::downloadState();
    std::string b = st == 1 ? "Downloading..." : st == 3 ? "A  Try again" : "A  Download";
    fx::roundRect(12, s_H - 52, 0.55f, 150, 34, 8, st == 1 ? fx::alpha(kBar, 90) : kBar);
    textZ(b, 28, s_H - 43, 0.48f, kText, 0.56f);
    if (st == 3) textZ(clip("Failed: " + ytkeys::error(), 40), 12, s_H - 72, 0.4f, kDim, 0.56f);
    textZ("[L]/[R] tabs", 180, s_H - 40, 0.42f, kDim, 0.56f);
}

static void ytKeysAskInput(App& app, u32 down) {
    bool go = down & KEY_A;
    if (!go && (down & KEY_TOUCH)) {
        touchPosition t = {};
        applog::readTouch(t);
        go = t.px >= 12 && t.px < 162 && t.py >= s_H - 52 && t.py < s_H - 18;
    }
    if (go && ytkeys::downloadState() != 1) ytkeys::downloadStart();
    (void)app;
}

static void drawYouTube(App& app) {
    if (!ytkeys::ready()) {
        drawYtKeysAsk(app);
        return;
    }
    drawYtTop(app);
    sceneBegin(s_top);
    if (chipView(app)) drawChips(app);
    drawDropdown(app);
    drawRail(app);
    drawYtBottom(app);
}

// The page scrolled by the stick or a finger: the cursor goes to a row wholly in view (the nearest).
static void ytCursorInView(YtList& l) {
    const float span = ytViewSpan(l);
    float y = 0;
    size_t first = l.rows.size(), last = 0;
    for (size_t i = 0; i < l.rows.size(); ++i) {
        float h = ytRowH(l.rows[i]);
        if (y >= l.target - 1 && y + h <= l.target + span + 1) first = std::min(first, i), last = i;
        y += h;
    }
    if (first > last) return;  // (none wholly in view)
    l.cursor = std::max(first, std::min(last, l.cursor));
}

// Circle Pad / C-stick up and down: the page scrolls smoothly, faster the further pushed (as on the other tabs).
static bool ytStick(App& app) {
    if (s_yt.empty() || app.dropdown.open || kb_active()) return false;
    YtList& l = s_yt.back();
    circlePosition cp, cs;
    readCircle(cp);
    readCstick(cs);
    int sy = abs(cs.dy) > abs(cp.dy) ? cs.dy : cp.dy;
    if (abs(sy) <= 24) return true;
    float f = std::min(1.0f, (abs(sy) - 24) / 120.0f);
    float total = 0;
    for (const YtRow& r : l.rows) total += ytRowH(r);
    if (!l.free) l.target = l.scroll;  // (from where the page stands)
    l.free = true;
    const float before = l.target;
    l.target = std::max(0.0f, std::min(total - ytViewSpan(l), l.target - (sy > 0 ? 1 : -1) * (2 + 16 * f * f)));
    ytCursorInView(l);
    // The page at its end and the stick still pushed: the highlight goes on to the first / last row.
    static u64 nextStep = 0;
    const u64 now = osGetTime();
    if (fabsf(l.target - before) < 0.01f && !l.rows.empty()) {
        if (now >= nextStep) {
            if (sy > 0 && l.cursor > 0) --l.cursor;
            else if (sy < 0 && l.cursor + 1 < l.rows.size()) ++l.cursor;
            nextStep = now + (u64)(160 - 100 * f);  // (faster the further it's pushed)
        }
    } else {
        nextStep = now + 120;  // (just reached the end: a moment before the highlight moves on)
    }
    return true;
}

// Touch on the page's bottom half: a tap picks a row, a tap on the picked one opens it, a drag scrolls (and flicks).
static void ytTouch(App& app, u32 down, u32 held) {
    static bool on = false, moved = false;
    static float sy = 0, ly = 0, lx = 0, start = 0, vel = 0;
    if (s_yt.empty() || app.dropdown.open || kb_active() || !ytPaged(s_yt.back())) {
        on = false;
        return;
    }
    YtList& l = s_yt.back();
    float total = 0;
    for (const YtRow& r : l.rows) total += ytRowH(r);
    const float hi = std::max(0.0f, total - ytSpan());
    struct {
        float px = 0, py = 0;
    } tp;  // (the cursor's touch may lie on the top screen)
    if (down & KEY_TOUCH) {
        applog::touchExact(tp.px, tp.py);
        on = true, moved = false, sy = ly = tp.py, lx = tp.px, start = l.scroll, vel = 0;
        l.target = l.scroll;
        return;
    }
    if (!on) {
        if (fabsf(vel) > 0.5f) {  // a flick coasts
            l.target = std::max(0.0f, std::min(hi, l.target + vel));
            vel *= 0.9f;
            ytCursorInView(l);
        }
        return;
    }
    if (held & KEY_TOUCH) {
        applog::touchExact(tp.px, tp.py);
        lx = tp.px;
        if (fabsf(tp.py - sy) > 8) moved = true;
        if (moved) {
            l.free = true;
            l.scroll = l.target = std::max(0.0f, std::min(hi, start - (tp.py - sy)));
            vel = vel * 0.5f - (tp.py - ly) * 0.5f;
            ytCursorInView(l);
        }
        ly = tp.py;
        return;
    }
    on = false;  // let go
    if (moved) return;
    vel = 0;
    if (ly < 0 || lx < 0 || lx >= bottomWidth()) {  // the cursor's tap on the top screen: what's drawn there
        float tx, ty, bx, by;
        screenOrigins(tx, ty, bx, by);
        u32 more = 0;
        topClick(app, bx + lx - tx, by + ly - ty, more);
        if (more & KEY_A) ytActivate(app);
        return;
    }
    if (ly >= s_H - kYtHintBand) return;  // (the hints)
    float c = ly + ytTopH() - kYtTop + l.scroll, y = 0;  // where on the page
    for (size_t i = 0; i < l.rows.size(); ++i) {
        float h = ytRowH(l.rows[i]);
        if (c >= y && c < y + h) {
            if (i == l.cursor) ytActivate(app);
            else l.cursor = i, l.free = true;  // (in view already: the page stays)
            return;
        }
        y += h;
    }
}

static void offlineInput(App& app, u32 down) {
    const int ref = app.screen.ref();
    if (ref < 0 || ref >= (int)s_offlineShown.size()) return;
    const offline::Entry e = s_offlineShown[ref];
    if (down & KEY_X) {
        if (s_deleteAsked == ref && osGetTime() - s_deleteAskedAt < 5000) {
            s_deleteAsked = -1;
            offline::remove(e.key);
            app.status = "Deleted " + e.name + (e.label.empty() ? "" : " - " + e.label) + " from the SD card.";
        } else {
            s_deleteAsked = ref;
            s_deleteAskedAt = osGetTime();
            app.status = std::string("Press X again to ") + (e.state == "done" ? "delete" : "cancel and delete") + " " + e.name + ".";
        }
        showOfflinePage(app);
        return;
    }
    if (!(down & KEY_A)) return;
    if (e.state == "done") {
        playOffline(app, e);
    } else if (e.state == "failed") {
        offline::retry(e.key);
        app.status = "Trying again.";
        showOfflinePage(app);
    } else {
        app.status = "Still downloading: " + offline::statusText(e);
        showOfflinePage(app);
    }
}

// ---- Settings > Themes: the pages and the colour picker ----
// Themes: the one in use, New theme (a copy of the colours in use, to change), Load theme (every theme), and for
// one's own: Edit, Rename, Delete. Edit: a row per colour; A opens the picker (hue, saturation, brightness bars on
// the bottom screen: Up/Down a bar, Left/Right or touch to change, A keeps, B puts it back), Left/Right turns its hue.
static int s_themeDelete = -1;  // Delete asked once (A again deletes)

static void showThemesPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title == "Themes" ? s.cursor : 0;
    s = Screen();
    s.title = "Themes";
    const bool own = customTheme(app.settings.theme) != nullptr;
    s.add("Theme in use: " + app.settings.theme, "The colours the app draws with.", kRowInfo);
    s.add("New theme", "A theme of your own, starting from the colours in use; then pick its colours.", 301);
    s.add("Load theme", "The built-in themes and the ones you made.", 302);
    if (own) {
        s.add("   Edit this theme", "Pick its colours (the app changes as you pick).", 303);
        s.add("   Rename this theme", "Give it another name.", 304);
        s.add(s_themeDelete == 1 ? "   Delete this theme: A again to delete" : "   Delete this theme",
              "Removes it from the SD card; the app goes back to the built-in " APP_NAME " theme.", 305);
    }
    s.hint = "[A] choose  [B] back";
    s.cursor = std::min(cursor, s.rows.empty() ? 0 : s.rows.size() - 1);
}

static void showThemeLoadPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    s = Screen();
    s.title = "Load theme";
    readThemes();
    size_t i = 0, at = 0;
    for (const Theme& t : builtinThemes()) {
        if (t.name == app.settings.theme) at = s.rows.size();
        s.add((t.name == app.settings.theme ? "* " : "  ") + t.name + "  (built in)", "A uses it.", 400 + (int)i++);
    }
    for (size_t k = 0; k < s_customThemes.size(); ++k) {
        const Theme& t = s_customThemes[k];
        if (t.name == app.settings.theme) at = s.rows.size();
        s.add((t.name == app.settings.theme ? "* " : "  ") + t.name, "One of yours. A uses it.", 400 + (int)i++);
    }
    s.hint = "[A] use it  [B] back";
    s.cursor = at;
}

static std::string colorHex(u32 c) {
    char h[8];
    snprintf(h, sizeof h, "#%06lX", (unsigned long)hexOfColor(c));
    return h;
}

static void showThemeEditPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title.compare(0, 6, "Edit: ") == 0 ? s.cursor : 0;
    s = Screen();
    s.title = "Edit: " + app.settings.theme;
    for (int i = 0; i < kThemeSlots; ++i)
        s.add(std::string(kThemeSlotNames[i]) + ":  " + colorHex(*kThemeVars[i]),
              std::string(kThemeSlotAbout[i]) + " A: pick the colour. Left/right: turn its hue.", 500 + i);
    s.add("Rename this theme", "Give it another name.", 304);
    s.add("Done", "Back to Themes (every change is saved as you go).", 599);
    s.hint = "[A] pick  Left/Right hue  [B] back";
    s.cursor = std::min(cursor, s.rows.size() - 1);
}

// hue 0-360, saturation and value 0-1
static void hsvOf(u32 c, float& h, float& s, float& v) {
    float r = (c & 0xFF) / 255.0f, g = ((c >> 8) & 0xFF) / 255.0f, b = ((c >> 16) & 0xFF) / 255.0f;
    float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn;
    v = mx;
    s = mx > 0 ? d / mx : 0;
    if (d <= 0) h = 0;
    else if (mx == r) h = 60 * fmodf((g - b) / d + 6, 6);
    else if (mx == g) h = 60 * ((b - r) / d + 2);
    else h = 60 * ((r - g) / d + 4);
}
static u32 colorOfHsv(float h, float s, float v, u8 a = 0xFF) {
    h = fmodf(fmodf(h, 360) + 360, 360);
    float c = v * s, x = c * (1 - fabsf(fmodf(h / 60, 2) - 1)), m = v - c, r = 0, g = 0, b = 0;
    if (h < 60) r = c, g = x;
    else if (h < 120) r = x, g = c;
    else if (h < 180) g = c, b = x;
    else if (h < 240) g = x, b = c;
    else if (h < 300) r = x, b = c;
    else r = c, b = x;
    return C2D_Color32((u8)lroundf((r + m) * 255), (u8)lroundf((g + m) * 255), (u8)lroundf((b + m) * 255), a);
}

// The theme being edited: its colours into the saved file (after each change).
static void themeEdited(App& app) {
    Theme* t = customTheme(app.settings.theme);
    if (!t) return;
    for (int i = 0; i < kThemeSlots; ++i) t->c[i] = *kThemeVars[i];
    saveThemes();
}

struct ColorPick {
    bool open = false;
    bool name = false;  // the name's colour in chats (Settings > Your name's colour), not a theme's
    int slot = 0, bar = 0;
    float h = 0, s = 0, v = 0;
    u32 before = 0;
    bool dragging = false;
};
static ColorPick s_pick;
static const float kPickBarX = 16, kPickBarH = 22, kPickBarY0 = 96, kPickBarGap = 40;

static std::string s_myNameShown;  // (the name, in the colour picker's sample)
static void nameColorOpen(App& app);
static void colorPickOpen(int slot) {
    s_pick = ColorPick();
    s_pick.open = true;
    s_pick.slot = slot;
    s_pick.before = *kThemeVars[slot];
    hsvOf(s_pick.before, s_pick.h, s_pick.s, s_pick.v);
}

static void colorPickInput(App& app, u32 down, u32 held, u32 repeat) {
    ColorPick& p = s_pick;
    if (down & KEY_B) {  // put back
        if (!p.name) *kThemeVars[p.slot] = p.before;
        p.open = false;
        return;
    }
    if (down & KEY_A) {
        p.open = false;
        if (p.name) {
            const u32 c = colorOfHsv(p.h, p.s, p.v);  // (ABGR) -> 0x1RRGGBB
            app.settings.partyColor = 0x1000000u | (c & 0xFF) << 16 | ((c >> 8) & 0xFF) << 8 | ((c >> 16) & 0xFF);
            storage::saveSettings(app.settings);
            party::setColor(app.settings.partyColor);
        } else {
            themeEdited(app);
        }
        showSettings(app);
        return;
    }
    if ((down & KEY_X) && p.name) {  // no colour of your own
        p.open = false;
        app.settings.partyColor = 0;
        storage::saveSettings(app.settings);
        party::setColor(0);
        showSettings(app);
        return;
    }
    if (repeat & KEY_DOWN) p.bar = (p.bar + 1) % 3;
    if (repeat & KEY_UP) p.bar = (p.bar + 2) % 3;
    int d = (repeat & KEY_RIGHT) ? 1 : (repeat & KEY_LEFT) ? -1 : 0;
    if (repeat & KEY_R) d = 5;
    if (repeat & KEY_L) d = -5;
    if (d) {
        if (p.bar == 0) p.h = fmodf(p.h + d * 3 + 360, 360);
        else if (p.bar == 1) p.s = std::max(0.0f, std::min(1.0f, p.s + d * 0.02f));
        else p.v = std::max(0.0f, std::min(1.0f, p.v + d * 0.02f));
    }
    if (held & KEY_TOUCH) {  // a bar touched: its value where the finger is
        touchPosition tp;
        applog::readTouch(tp);
        const float w = bottomScreenW() - 2 * kPickBarX;
        if (down & KEY_TOUCH) {
            p.dragging = false;
            for (int b = 0; b < 3; ++b) {
                float y = kPickBarY0 + b * kPickBarGap;
                if (tp.py >= y - 8 && tp.py <= y + kPickBarH + 8) p.bar = b, p.dragging = true;
            }
        }
        if (p.dragging) {
            float f = std::max(0.0f, std::min(1.0f, (tp.px - kPickBarX) / w));
            if (p.bar == 0) p.h = f * 359.9f;
            else if (p.bar == 1) p.s = f;
            else p.v = f;
        }
    } else {
        p.dragging = false;
    }
    if (!p.name) *kThemeVars[p.slot] = colorOfHsv(p.h, p.s, p.v);  // the whole app shows it at once
}

static void drawColorPick() {
    const ColorPick& p = s_pick;
    sceneBegin(s_bottom);
    const float W = s_W, H = s_H, z = 0.9f;
    C2D_DrawRectSolid(0, 0, z, W, H, kBg);
    textZ(p.name ? std::string("Your name's colour in chats") : std::string("Colour: ") + kThemeSlotNames[p.slot], 10, 8, 0.5f, kText, z + 0.01f);
    const u32 now = colorOfHsv(p.h, p.s, p.v);
    fx::roundRect(10, 30, z + 0.01f, 60, 50, 8, p.before);  // before | now
    fx::roundRect(74, 30, z + 0.01f, 60, 50, 8, now);
    textZ("before", 14, 64, 0.36f, kDim, z + 0.02f);
    textZ(colorHex(now), 142, 34, 0.5f, kText, z + 0.01f);
    char hsv[48];
    snprintf(hsv, sizeof hsv, "hue %d  sat %d%%  bright %d%%", (int)p.h, (int)lroundf(p.s * 100), (int)lroundf(p.v * 100));
    textZ(hsv, 142, 54, 0.38f, kDim, z + 0.01f);
    const float w = W - 2 * kPickBarX;
    static const char* const names[3] = {"Hue", "Saturation", "Brightness"};
    for (int b = 0; b < 3; ++b) {
        const float y = kPickBarY0 + b * kPickBarGap;
        textZ(names[b], kPickBarX, y - 13, 0.38f, b == p.bar ? kText : kDim, z + 0.01f);
        const int n = 48;
        for (int k = 0; k < n; ++k) {
            float f = (k + 0.5f) / n;
            u32 c = b == 0 ? colorOfHsv(f * 360, 1, 1) : b == 1 ? colorOfHsv(p.h, f, std::max(0.25f, p.v)) : colorOfHsv(p.h, p.s, f);
            C2D_DrawRectSolid(kPickBarX + w * k / n, y, z + 0.01f, w / n + 0.6f, kPickBarH, c);
        }
        float f = b == 0 ? p.h / 360 : b == 1 ? p.s : p.v, mx = kPickBarX + w * f;
        if (b == p.bar) fx::glow(kPickBarX - 3, y - 3, z + 0.005f, w + 6, kPickBarH + 6, 6, kGlow, 0.6f);
        C2D_DrawRectSolid(mx - 2, y - 3, z + 0.02f, 4, kPickBarH + 6, kText);
        C2D_DrawRectSolid(mx - 1, y - 2, z + 0.03f, 2, kPickBarH + 4, kBlack);
    }
    if (p.name) {
        textZ(s_myNameShown + ": hello!", 142, 70, 0.45f, now, z + 0.01f);
        hintFit("Up/Down bar  Left/Right or touch change  [A] keep  [B] back  [X] no colour", 6, H - 18, 0.38f, kDim, z + 0.01f);
    } else {
        hintFit("Up/Down bar  Left/Right or touch change  [L]/[R] faster  [A] keep  [B] put back", 6, H - 18, 0.38f, kDim, z + 0.01f);
    }
}

// Settings > Themes' pages (A, Left, Right).
static void themesInput(App& app, u32 down) {
    int dir = (down & KEY_DLEFT) ? -1 : (down & (KEY_DRIGHT | KEY_A)) ? 1 : 0;
    const int ref = app.screen.ref();
    if (ref != 305) s_themeDelete = -1;
    if (ref >= 500 && ref < 500 + kThemeSlots) {
        const int slot = ref - 500;
        if (down & KEY_A) {
            colorPickOpen(slot);
            return;
        }
        float h, s, v;  // Left/Right: its hue turned
        hsvOf(*kThemeVars[slot], h, s, v);
        *kThemeVars[slot] = colorOfHsv(h + dir * 10, s, v);
        themeEdited(app);
        showSettings(app);
        return;
    }
    if (ref >= 400 && ref < 500 && (down & KEY_A)) {
        readThemes();
        size_t i = (size_t)(ref - 400), nb = builtinThemes().size();
        std::string name = i < nb ? builtinThemes()[i].name : i - nb < s_customThemes.size() ? s_customThemes[i - nb].name : "";
        if (name.empty()) return;
        app.settings.theme = name;
        themeFollowSettings(name);
        storage::saveSettings(app.settings);
        app.status = "Theme: " + name;
        showSettings(app);
        return;
    }
    if (!(down & KEY_A)) return;
    switch (ref) {
        case 301: {  // New theme: the colours in use, under a new name
            readThemes();
            Theme t;
            for (int i = 0; i < kThemeSlots; ++i) t.c[i] = *kThemeVars[i];
            int n = 1;
            Theme taken;
            do t.name = "My theme " + std::to_string(n++);
            while (findTheme(t.name, taken));
            s_customThemes.push_back(t);
            saveThemes();
            app.settings.theme = t.name;
            s_themeApplied = t.name;
            storage::saveSettings(app.settings);
            app.status = "Made \"" + t.name + "\": pick its colours.";
            s_settingsPage = SettingsPage::ThemeEdit;
            showSettings(app);
            return;
        }
        case 302:
            s_settingsPage = SettingsPage::ThemeLoad;
            showSettings(app);
            return;
        case 303:
            s_settingsPage = SettingsPage::ThemeEdit;
            showSettings(app);
            return;
        case 304: {
            Theme* t0 = customTheme(app.settings.theme);
            if (!t0) return;
            askText("The theme's name", 40, t0->name, [=](App& app, const std::string& name) {
                Theme* t = customTheme(app.settings.theme);
                if (!t) return;
                Theme other;
                if (name != t->name && findTheme(name, other)) {
                    app.status = "There's a theme called that already.";
                    return;
                }
                t->name = name;
                saveThemes();
                app.settings.theme = name;
                s_themeApplied = name;
                storage::saveSettings(app.settings);
                showSettings(app);
                return;
            });
            return;
        }
        case 305: {
            if (s_themeDelete != 1) {
                s_themeDelete = 1;
                showSettings(app);
                return;
            }
            s_themeDelete = -1;
            readThemes();
            for (size_t k = 0; k < s_customThemes.size(); ++k)
                if (s_customThemes[k].name == app.settings.theme) {
                    s_customThemes.erase(s_customThemes.begin() + k);
                    break;
                }
            saveThemes();
            app.status = "Deleted \"" + app.settings.theme + "\".";
            app.settings.theme = kDefaultTheme;
            themeFollowSettings(app.settings.theme);
            storage::saveSettings(app.settings);
            showSettings(app);
            return;
        }
        case 599:
            s_settingsPage = SettingsPage::Themes;
            showSettings(app);
            return;
        default:
            return;
    }
}

// ---- watch parties (party.h): the page, following the host, chat and reactions ----
// The host's show and time go to everyone; each guest picks a source of its own for that show (its addons, its
// PC helper or none, 3D or not), and the player follows the host's clock: paused with the host (on the same frame),
// held back a moment when ahead, jumped forward when behind. Guests can't pause or seek (the host controls that).
struct PartyFloat {  // a reaction rising on the top screen
    int kind;
    std::string name;
    float x;
    u64 t0;
};
struct PartyUi {
    std::deque<party::Msg> chat;          // the newest last
    std::vector<PartyFloat> floats;
    std::string followed;                 // guest: the host's video it went to
    std::vector<std::pair<std::string, std::string>> missing;  // guest: addons the host has for the show (none here)
    party::Show missingShow;
    u64 seekCool = 0, holdUntil = 0, seekAt = 0;
    bool measure = false;                 // after a jump: how far off it landed (the lead learns)
    bool syncing = false, syncLanded = false;  // guest: waiting paused ahead of the host for it to arrive
    double syncTarget = 0, syncMargin = 0, syncMin = 0;
    bool hostWasPlaying = false;          // guest: the host's play / pause, to notice a change (grace after it)
    u64 graceUntil = 0, bigSince = 0, lastSyncAt = 0, farSince = 0;
    double driftF = 0;                    // guest: how far off it is, smoothed
    double lead = 1.0;                    // seconds to jump ahead of the host (the time a jump takes)
    std::string sentVideo;                // host: the video sent to the party (its sources being picked)
    std::string hostVideo;                // host: the show's addons, worked out once per video
    std::vector<std::pair<std::string, std::string>> hostAddons;
    double lastPos = 0;
    u64 pageRefresh = 0;
    // everyone loaded before a new video plays (host); the guest's own state goes out in its pings
    party::Show awaitShow;                // guest: the video whose source the host is picking (the box)
    u64 foundCheckAt = 0;                 // parties on this Wi-Fi: looked at now and then, each told once
    std::set<std::string> foundTold;
    std::string joinedFmt;                // guest: the host's stream format it plays (a change: follow it)
    std::string lastFollowed;             // guest: the last video followed (its own source is kept for it)
    std::string gateVideo, readyVideo;
    bool gateOpen = true, readyLatched = false;
    // a jump (host): everyone pauses, goes there, and it plays on once all have loaded there
    u64 gateSince = 0, hostTickAt = 0;
    bool resumeAfterGate = true;
    double hostTickPos = -1;
    std::vector<std::string> waiting;
    // suggestions (host): accepted ones go into the queue (s_queue), a notice over the video when one comes
    std::string notice;
    u64 noticeUntil = 0;
    // host: who is still loading the video playing (whether or not it waits for them), and "everyone is ready"
    bool someoneLoading = false;
    u64 readyAt = 0;  // when everyone became ready (shown a few seconds)
};
static PartyUi s_pty;
// The Chat button: the chat over the whole bottom screen; B or x closes it. X in a party: the bottom screen goes
// black (lit) with only the chat on it, "Name: message" ("pressing X should still make the bottom screen black but
// in a watch party, make chats appear on that black bottom screen"); out of a party X still turns the screen off.

static const char* const kReactNames[party::kReactions] = {"Heart", "Laugh", "Wow", "Sad", "Fire", "Star"};

static bool partyOn() { return party::role() != party::Role::None; }
static bool partyGuestSync(const App& app) {  // a guest watching the host's video: the host's clock rules
    return party::role() == party::Role::Guest && party::connected() && inPlayer(app) && !s_playingYoutube &&
           !s_pty.followed.empty() && app.videoId == s_pty.followed;
}
static bool partyLocked(const App& app) { return partyGuestSync(app); }
static bool partyQueueWaiting() { return party::role() != party::Role::Guest && !s_queue.empty(); }

static std::string consoleName() {
    u16 n[14] = {0};
    std::string out;
    if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof n, 0x000A0000, n)))
        for (int i = 0; i < 10 && n[i]; ++i) out += n[i] < 128 ? (char)n[i] : '?';
    return out.empty() ? "3DS" : out;
}
static std::string partyName(const App& app) { return app.settings.partyName.empty() ? consoleName() : app.settings.partyName; }
// Your name's colour in chats: the colour picker (Settings > Themes') for it.
static void nameColorOpen(App& app) {
    s_pick = ColorPick();
    s_pick.open = s_pick.name = true;
    const u32 c = app.settings.partyColor;
    s_pick.before = c ? C2D_Color32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0xFF) : C2D_Color32(0x7b, 0x5b, 0xf5, 0xFF);
    hsvOf(s_pick.before, s_pick.h, s_pick.s, s_pick.v);
    s_myNameShown = partyName(app);
}
static std::string nameColorText(const App& app) {
    const u32 c = app.settings.partyColor;
    if (!c) return "the theme's";
    char b[12];
    snprintf(b, sizeof b, "#%06X", (unsigned)(c & 0xFFFFFF));
    return b;
}

// Your name (Settings > Account and more, and the Watch party page, in a party too): others see it in the chat; a
// rename reaches a party at once.
static void askMyName(App& app) {
    askText("Your name (others see it in the chat)", 20, partyName(app), [=](App& app, const std::string& in) {
        std::string n;
        for (char c : in)
            if ((unsigned char)c >= 32) n += c;
        while (!n.empty() && n.back() == ' ') n.pop_back();
        while (!n.empty() && n[0] == ' ') n.erase(0, 1);
        app.settings.partyName = n.substr(0, 20);
        storage::saveSettings(app.settings);
        party::begin(partyName(app));
        showSettings(app);
    });
}

// A link to add an addon with, without anything the host set up in it (a configured addon's link can hold the
// host's own keys): its site's plain manifest.
static std::string plainAddonLink(const std::string& transportUrl) {
    size_t s = transportUrl.find("://");
    if (s == std::string::npos) return transportUrl;
    size_t p = transportUrl.find('/', s + 3);
    std::string site = p == std::string::npos ? transportUrl : transportUrl.substr(0, p);
    return site + "/manifest.json";
}

// A reaction, drawn (no colour emoji in the system font): centred at (cx, cy), r its radius. The reaction emoji as
// pictures; the shapes below only if the pictures didn't load.
static C2D_SpriteSheet s_reactSheet = nullptr;
static void drawReaction(int k, float cx, float cy, float r, float a, float z) {
    if (s_reactSheet && k >= 0 && k < (int)C2D_SpriteSheetCount(s_reactSheet)) {
        C2D_Image img = C2D_SpriteSheetGetImage(s_reactSheet, k);
        const float sc = 2.12f * r / img.subtex->width;
        C2D_ImageTint tint;
        C2D_AlphaImageTint(&tint, a);
        C2D_DrawImageAt(img, cx - img.subtex->width * sc / 2, cy - img.subtex->height * sc / 2, z, &tint, sc, sc);
        return;
    }
    auto col = [a](u8 R, u8 G, u8 B) { return C2D_Color32(R, G, B, (u8)(255 * a)); };
    const u32 yellow = col(0xFF, 0xD2, 0x3F), dark = col(0x4A, 0x2A, 0x10);
    switch (k) {
        case 0: {  // heart
            const u32 red = col(0xFF, 0x2D, 0x55);
            C2D_DrawCircleSolid(cx - r * 0.45f, cy - r * 0.25f, z, r * 0.52f, red);
            C2D_DrawCircleSolid(cx + r * 0.45f, cy - r * 0.25f, z, r * 0.52f, red);
            C2D_DrawTriangle(cx - r * 0.95f, cy - r * 0.1f, red, cx + r * 0.95f, cy - r * 0.1f, red, cx, cy + r * 0.9f, red, z);
            break;
        }
        case 4: {  // fire
            const u32 o = col(0xFF, 0x6A, 0x1A), y = col(0xFF, 0xD0, 0x40);
            C2D_DrawCircleSolid(cx, cy + r * 0.3f, z, r * 0.62f, o);
            C2D_DrawTriangle(cx - r * 0.62f, cy + r * 0.25f, o, cx + r * 0.62f, cy + r * 0.25f, o, cx + r * 0.1f, cy - r, o, z);
            C2D_DrawCircleSolid(cx, cy + r * 0.45f, z + 0.001f, r * 0.32f, y);
            C2D_DrawTriangle(cx - r * 0.32f, cy + r * 0.42f, y, cx + r * 0.32f, cy + r * 0.42f, y, cx, cy - r * 0.2f, y, z + 0.001f);
            break;
        }
        case 5: {  // star
            for (int i = 0; i < 5; ++i) {
                float a0 = -M_PI / 2 + i * 2 * M_PI / 5, a1 = a0 + 2 * M_PI / 5 * 2;
                C2D_DrawTriangle(cx, cy, yellow, cx + r * cosf(a0), cy + r * sinf(a0), yellow, cx + r * 0.38f * cosf(a0 + M_PI / 5),
                                 cy + r * 0.38f * sinf(a0 + M_PI / 5), yellow, z);
                C2D_DrawTriangle(cx, cy, yellow, cx + r * cosf(a0), cy + r * sinf(a0), yellow, cx + r * 0.38f * cosf(a0 - M_PI / 5),
                                 cy + r * 0.38f * sinf(a0 - M_PI / 5), yellow, z);
                (void)a1;
            }
            break;
        }
        default: {  // faces: laugh, wow, sad
            C2D_DrawCircleSolid(cx, cy, z, r, yellow);
            const float ez = z + 0.001f, ey = cy - r * 0.25f;
            if (k == 1) {  // laughing: shut eyes, a wide open mouth
                C2D_DrawRectSolid(cx - r * 0.5f, ey, ez, r * 0.3f, r * 0.1f, dark);
                C2D_DrawRectSolid(cx + r * 0.2f, ey, ez, r * 0.3f, r * 0.1f, dark);
                C2D_DrawCircleSolid(cx, cy + r * 0.15f, ez, r * 0.5f, dark);
                C2D_DrawRectSolid(cx - r * 0.55f, cy - r * 0.05f, ez + 0.001f, r * 1.1f, r * 0.2f, yellow);
            } else if (k == 2) {  // wow: round eyes, an O
                C2D_DrawCircleSolid(cx - r * 0.33f, ey, ez, r * 0.12f, dark);
                C2D_DrawCircleSolid(cx + r * 0.33f, ey, ez, r * 0.12f, dark);
                C2D_DrawCircleSolid(cx, cy + r * 0.38f, ez, r * 0.24f, dark);
            } else {  // sad: eyes, a frown, a tear
                C2D_DrawCircleSolid(cx - r * 0.33f, ey, ez, r * 0.1f, dark);
                C2D_DrawCircleSolid(cx + r * 0.33f, ey, ez, r * 0.1f, dark);
                C2D_DrawCircleSolid(cx, cy + r * 0.62f, ez, r * 0.36f, dark);
                C2D_DrawCircleSolid(cx, cy + r * 0.74f, ez + 0.001f, r * 0.36f, yellow);
                C2D_DrawCircleSolid(cx + r * 0.33f, ey + r * 0.32f, ez + 0.002f, r * 0.11f, col(0x5A, 0xB4, 0xFF));
            }
        }
    }
}

// The reactions rising over the video (top screen).
static void drawPartyFloats(const App& app) {
    const u64 t = osGetTime();
    for (size_t i = 0; i < s_pty.floats.size(); ++i)
        if (t - s_pty.floats[i].t0 > 2600) s_pty.floats.erase(s_pty.floats.begin() + i--);
    if (!app.settings.partyReactions) return;
    for (const PartyFloat& f : s_pty.floats) {
        float a = (t - f.t0) / 2600.0f, y = s_H - 24 - a * (s_H * 0.6f), x = f.x * s_W + sinf(a * 9 + f.x * 20) * 8;
        float alpha = a < 0.7f ? 1 : 1 - (a - 0.7f) / 0.3f, r = 12 + 4 * std::min(1.0f, a * 6);
        drawReaction(f.kind, x, y, r, alpha, 0.93f);
        textZ(clip(f.name, 10), x - 18, y + r + 1, 0.34f, fx::alpha(kText, (int)(220 * alpha)), 0.93f);
    }
}

// A chat line's name colour: the one its sender chose (Settings > Your name's colour), else the theme's.
static u32 partyNameColor(const party::Msg& m) {
    if (m.color & 0x1000000u) {
        const u32 c = m.color;
        return C2D_Color32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0xFF);
    }
    return m.mine ? kGlow : kBar;
}
static float textWidthOf(const std::string& s, float scale) {
    C2D_Text t;
    C2D_TextParse(&t, s_buf, s.c_str());
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, scale * s_fontScale, scale * s_fontScale, &w, &h);
    return w;
}
// The chat, "Name: message", newest at the bottom, from yBottom up to yTop (lines of width w from x).
static void drawPartyChatLines(float x, float yTop, float yBottom, float w, float scale, float lineH, u32 textCol) {
    float y = yBottom;
    for (size_t i = s_pty.chat.size(); i-- > 0 && y - lineH >= yTop;) {
        const party::Msg& m = s_pty.chat[i];
        if (m.react >= 0 && m.text.empty() && !m.name.empty()) continue;  // (reactions rise over the video instead)
        const std::string head = m.name.empty() ? "" : m.name + ": ";
        std::vector<std::string> lines = wrapLines(head + m.text, w, scale);
        for (size_t k = lines.size(); k-- > 0 && y - lineH >= yTop;) {
            y -= lineH;
            if (m.name.empty()) {
                text(lines[k], x, y, scale, kDim);
            } else if (k == 0 && lines[0].compare(0, head.size(), head) == 0) {
                text(head, x, y, scale, partyNameColor(m));
                text(lines[0].substr(head.size()), x + textWidthOf(head, scale), y, scale, textCol);
            } else {
                text(lines[k], x, y, scale, textCol);
            }
        }
    }
}

// The party's part of the bottom screen while playing: the chat, the reactions and a chat button (y0 down).
static const float kPartyBtn = 30;
static void drawPartyBottom(App& app, float y0) {
    const float W = s_W, H = s_H, by = H - kPartyBtn - 6;
    std::vector<std::string> who = party::members();
    std::string head = std::to_string(who.size()) + " watching";
    if (party::role() == party::Role::Guest) head += "  -  the host (" + party::hostName() + ") controls play and pause";
    if (!partyStrip(y0 - 3)) hintFit(head, 6, y0, 0.38f, kDim);
    drawPartyChatLines(6, y0 + 14, by - 4, W - 12, 0.4f, 13, kText);  // the chat, newest at the bottom
    const float bw = (W - 8) / (party::kReactions + 2);
    for (int k = 0; k < party::kReactions; ++k) {
        float x = 4 + k * bw;
        fx::roundRect(x + 2, by, 0.5f, bw - 4, kPartyBtn, 8, kSel);
        drawReaction(k, x + bw / 2, by + kPartyBtn / 2, 10, 1, 0.52f);
    }
    float cx = 4 + party::kReactions * bw;
    fx::roundRect(cx + 2, by, 0.5f, 2 * bw - 4, kPartyBtn, 8, kBar);
    textCentered("Chat", cx + bw, by + 7, 0.45f, kText, 0.52f);
}

// The Chat button's page: the chat over the whole bottom screen, the reactions and Write below, x at the top right.
static const float kChatHead = 22;
static void drawPartyChatFull(App& app) {
    const float W = s_W, H = s_H, by = H - kPartyBtn - 6;
    C2D_DrawRectSolid(0, 0, 0.4f, W, kChatHead, kBar);
    std::vector<std::string> who = party::members();
    if (!partyStrip(kChatHead)) text("Party chat  -  " + std::to_string(who.size()) + " watching", 6, 4, 0.45f, kText);
    else text("Party chat", 6, 4, 0.45f, kText);
    textCentered("x", W - 14, 2, 0.6f, kText, 0.45f);
    drawPartyChatLines(6, kChatHead + 4, by - 4, W - 12, 0.46f, 15, kText);
    if (s_pty.chat.empty()) text("No messages yet: Write says something to everyone.", 6, kChatHead + 8, 0.4f, kDim, W - 12);
    const float bw = (W - 8) / (party::kReactions + 2);
    for (int k = 0; k < party::kReactions; ++k) {
        float x = 4 + k * bw;
        fx::roundRect(x + 2, by, 0.5f, bw - 4, kPartyBtn, 8, kSel);
        drawReaction(k, x + bw / 2, by + kPartyBtn / 2, 10, 1, 0.52f);
    }
    float cx = 4 + party::kReactions * bw;
    fx::roundRect(cx + 2, by, 0.5f, 2 * bw - 4, kPartyBtn, 8, kBar);
    textCentered("Write", cx + bw, by + 7, 0.45f, kText, 0.52f);
    (void)app;
}
// X in a party: black, the chat only, newest at the bottom.
// The party's loading / ready / syncing line, on the bottom screen ("" when there's nothing to say).
static std::string partyStatusLine() {
    if (partySyncing()) return "Syncing with " + party::hostName() + "...";
    if (partyGateWaiting()) return partyGateText();
    return "";
}
static bool partyStrip(float y) {  // a band with it at y; false: nothing to show
    const std::string t = partyStatusLine();
    if (t.empty()) return false;
    const bool ok = !partySyncing() && partyAllReady();
    C2D_DrawRectSolid(0, y, 0.45f, s_W, 18, ok ? C2D_Color32(40, 140, 70, 255) : kBar);
    hintFit(t, 6, y + 3, 0.4f, kText);
    return true;
}
static void drawPartyChatBlack() {
    C2D_DrawRectSolid(0, 0, 0.4f, s_W, s_H, kBlack);
    const bool strip = partyStrip(0);
    drawPartyChatLines(6, strip ? 22 : 4, s_H - 4, s_W - 12, 0.46f, 15, C2D_Color32(0xD8, 0xD8, 0xE0, 0xFF));
}
static void partyWrite() {
    askText("Say something to the party", 200, "", [](App&, const std::string& msg) { party::say(msg); });
}

// A tap on the bottom screen while playing in a party: true if it was the party's (a reaction, the chat button).
static bool partyTouch(App& app, float px, float py) {
    const float W = portrait() ? 240 : 320, H = portrait() ? 320 : 240, by = H - kPartyBtn - 6;
    if (!partyOn()) return false;
    if (s_chatFull && py < kChatHead + 4 && px > W - 34) {  // x
        s_chatFull = false;
        return true;
    }
    if (py < by - 2) return s_chatFull;  // (the full chat: nothing else under it)
    const float bw = (W - 8) / (party::kReactions + 2);
    int k = (int)((px - 4) / bw);
    if (k >= 0 && k < party::kReactions) {
        party::react(k);
    } else if (k >= party::kReactions) {
        if (s_chatFull) partyWrite();  // (the full chat: Write)
        else s_chatFull = true;        // the Chat button: the chat over the whole bottom screen
    }
    return true;
}

static void showPartyPage(App& app);

// A guest goes to the host's show: the source list for it (each picks their own), or, if no addon here has
// sources for it, the party page with the addons the host has for it.
// The party's record of a video (what guests get): the item on screen and this video of it.
static party::Show partyShowOf(App& app, const std::string& videoId, const std::string& label) {
    party::Show sh;
    sh.type = app.current.type, sh.metaId = app.current.id, sh.videoId = videoId, sh.name = app.current.name;
    sh.label = label, sh.poster = app.current.poster;
    for (const Addon& a : app.addons)
        if (a.provides("stream", app.current.type, videoId)) sh.addons.push_back({a.name, plainAddonLink(a.transportUrl)});
    return sh;
}
// Host: sends the video to the party now, before picking a source. Guests on the same PC helper wait for the host's
// pick and join that stream as soon as the helper has it ready; the others pick their own.
static void partySend(App& app, const std::string& videoId, const std::string& label) {
    party::Show sh = partyShowOf(app, videoId, label);
    if (app.settings.pcHelper && pchelper::available()) sh.helper = pchelper::baseUrl(), sh.fmt = pchelper::formatQuery(s_want3d);
    sh.picking = true;
    s_pty.sentVideo = videoId;
    s_partySoloVideo.clear();
    s_pty.lastPos = 0;
    party::setShow(sh);
    party::setPlayback(false, 0);
    openStreamsList(app, videoId, label);
    app.status = "Party: sent to everyone. Pick the source (on " + (pchelper::available() ? pchelper::name() : std::string("your PC helper")) +
                 " the others play yours).";
}
struct PartySendAsk {
    bool open = false;
    bool solo = false;  // not in a party, a video playing on while browsing: play this now, or queue it
    std::string videoId, label;
    int cursor = 0;
};
static PartySendAsk s_sendAsk;
static const char* const kSendRows[3] = {"Send it to the watch party", "Add it to the party's queue", "Only me (not sent)"};
static const char* const kSoloRows[3] = {"Play it now (the video playing stops)", "Add it to the queue (plays next)", "Back"};
// Into the queue: what plays when the video playing ends (in a party: the party's queue, the host's).
static void queueAdd(App& app, const std::string& videoId, const std::string& label) {
    QueueItem q = partyShowOf(app, videoId, label);
    q.episodes = app.episodes;
    q.details = app.details;
    s_queue.push_back(q);
    showToast(app, std::string(party::role() == party::Role::Host ? "In the party's queue (" : "In the queue (") +
                       std::to_string(s_queue.size()) + "): " + app.current.name +
                       (label.empty() || label == app.current.name ? "" : " - " + label));
}
static void openStreams(App& app, const std::string& videoId, const std::string& label) {
    // a party host picking something: to everyone, to the queue, or only for itself (the video sent already: its list)
    if (party::role() == party::Role::Host && videoId != s_pty.sentVideo && videoId != s_partySoloVideo) {
        s_sendAsk = PartySendAsk();
        s_sendAsk.open = true, s_sendAsk.videoId = videoId, s_sendAsk.label = label;
        return;
    }
    // watching normally: something else picked while a video plays on: play it now, or after (the queue)
    if (party::role() == party::Role::None && s_bgPlay && videoId != s_np.videoId && !s_playingYoutube) {
        s_sendAsk = PartySendAsk();
        s_sendAsk.open = true, s_sendAsk.solo = true, s_sendAsk.videoId = videoId, s_sendAsk.label = label;
        return;
    }
    openStreamsList(app, videoId, label);
}
static void partySendChoose(App& app, int i) {
    s_sendAsk.open = false;
    const std::string id = s_sendAsk.videoId, label = s_sendAsk.label;
    if (s_sendAsk.solo) {
        if (i == 0) openStreamsList(app, id, label);  // (picking its source stops the one playing on)
        else if (i == 1) queueAdd(app, id, label);
        return;
    }
    if (i == 0) {
        partySend(app, id, label);
    } else if (i == 1) {
        queueAdd(app, id, label);
    } else {
        s_partySoloVideo = id;
        openStreamsList(app, id, label);
    }
}
static void sendAskInput(App& app, u32 down, u32 repeat) {
    if (down & KEY_B) {
        s_sendAsk.open = false;
        return;
    }
    if (repeat & KEY_UP) s_sendAsk.cursor = (s_sendAsk.cursor + 2) % 3;
    if (repeat & KEY_DOWN) s_sendAsk.cursor = (s_sendAsk.cursor + 1) % 3;
    if (down & KEY_A) {
        partySendChoose(app, s_sendAsk.cursor);
        return;
    }
    if (down & KEY_TOUCH) {
        touchPosition t = {};
        applog::readTouch(t);
        for (int r = 0; r < 3; ++r)
            if (t.px >= 20 && t.px < 300 && t.py >= 92 + r * 34 && t.py < 92 + r * 34 + 30) {
                partySendChoose(app, r);
                return;
            }
    }
}
static void drawSendAsk(App& app) {
    sceneBegin(s_bottom);
    const float z = 0.93f;
    C2D_DrawRectSolid(0, 0, z, s_W, s_H, fx::alpha(kBlack, 170));
    fx::roundRect(12, 40, z + 0.01f, s_W - 24, 180, 10, kBg);
    const size_t chars = (size_t)((s_W - 44) / 6.6f);
    textZ(clip((s_sendAsk.solo ? "" : "Watch party: ") + app.current.name, chars), 22, 50, 0.48f, kText, z + 0.02f);
    if (!s_sendAsk.label.empty() && s_sendAsk.label != app.current.name) textZ(clip(s_sendAsk.label, chars + 8), 22, 68, 0.4f, kDim, z + 0.02f);
    for (int r = 0; r < 3; ++r) {
        const float y = 92 + r * 34;
        fx::roundRect(20, y, z + 0.02f, s_W - 40, 30, 8, r == s_sendAsk.cursor ? kBar : fx::alpha(kBar, 60));
        textZ(clip(s_sendAsk.solo ? kSoloRows[r] : kSendRows[r], (size_t)((s_W - 60) / 6.2f)), 30, y + 7, 0.46f, kText, z + 0.03f);
    }
    textZ("A choose   B back", 22, 198, 0.38f, kDim, z + 0.02f);
}

// START to close the app asks first: "Exit STREDS?" A / the left button exits, B / the right one stays. START only
// asks once the app has started up (the intro over, its first loading done).
static bool s_exitAsk = false;
static bool s_startedUp = false;

static void drawExitAsk() {
    sceneBegin(s_bottom);
    const float z = 0.93f;
    C2D_DrawRectSolid(0, 0, z, s_W, s_H, fx::alpha(kBlack, 170));
    const float x = (s_W - 260) / 2, y = (s_H - 120) / 2;
    fx::roundRect(x, y, z + 0.01f, 260, 120, 10, kBg);
    textZ("Exit STREDS?", x + 16, y + 14, 0.56f, kText, z + 0.02f);
    fx::roundRect(x + 16, y + 62, z + 0.02f, 108, 34, 8, kBar);
    fx::roundRect(x + 136, y + 62, z + 0.02f, 108, 34, 8, fx::alpha(kBar, 90));
    textZ("A  Exit", x + 34, y + 71, 0.48f, kText, z + 0.03f);
    textZ("B  Stay", x + 154, y + 71, 0.48f, kText, z + 0.03f);
}

// true: exit now.
static bool exitAskInput(u32 down) {
    int pick = (down & KEY_A) ? 1 : (down & KEY_B) ? 0 : -1;
    if (pick < 0 && (down & KEY_TOUCH)) {
        touchPosition t = {};
        applog::readTouch(t);
        const float x = (s_W - 260) / 2, y = (s_H - 120) / 2;
        if (t.py >= y + 62 && t.py < y + 96) {
            if (t.px >= x + 16 && t.px < x + 124) pick = 1;
            else if (t.px >= x + 136 && t.px < x + 244) pick = 0;
        }
    }
    if (pick == 0) s_exitAsk = false;
    return pick == 1;
}

// An Old 3DS playing a video, and nothing else going on: the screens are drawn when the next picture's time has
// come, else 20 times a second (subtitles, messages).
static bool playerStill(const App& app, u32 keys) {
    static u64 drawnAt = 0;
    const u64 now = osGetTime();
    if (applog::oldConsole() && app.view == View::Playing && !s_job && !keys && !app.optionsOpen && !app.seekDrag &&
        !kb_active() && !playerPanelMoving() && now >= s_bottomBusyUntil && now - drawnAt < 45 && !s_player.pictureDue())
        return true;
    drawnAt = now;
    return false;
}

static void drawAwaitHost() {
    sceneBegin(s_bottom);
    const float z = 0.93f;
    const party::Show& sh = s_pty.awaitShow;
    C2D_DrawRectSolid(0, 0, z, s_W, s_H, fx::alpha(kBlack, 170));
    fx::roundRect(12, 40, z + 0.01f, s_W - 24, 170, 10, kBg);
    textZ("Watch party: " + sh.name, 22, 50, 0.48f, kText, z + 0.02f);
    if (!sh.label.empty() && sh.label != sh.name) textZ(sh.label, 22, 68, 0.4f, kDim, z + 0.02f);
    textZ(party::hostName() + " is picking the source.", 22, 92, 0.44f, kText, z + 0.02f);
    textZ("It starts here by itself, the same stream", 22, 110, 0.4f, kDim, z + 0.02f);
    textZ("(" + pchelper::name() + ").", 22, 126, 0.4f, kDim, z + 0.02f);
    fx::spinner(s_W - 40, 104, 9, z + 0.02f, kText);
    fx::roundRect(20, 152, z + 0.02f, s_W - 40, 30, 8, fx::alpha(kBar, 90));
    textZ("Y  Pick my own source instead", 30, 159, 0.44f, kText, z + 0.03f);
    textZ("B back", 22, 190, 0.38f, kDim, z + 0.02f);
}
static void awaitHostInput(App& app, u32 down) {
    bool own = down & KEY_Y;
    if (down & KEY_TOUCH) {
        touchPosition t = {};
        applog::readTouch(t);
        own = own || (t.px >= 20 && t.px < 300 && t.py >= 152 && t.py < 182);
    }
    if (own) {
        s_partyAwaitHost = false;
        s_partyOwnSource = true;
        app.current = MetaItem();
        const party::Show& sh = s_pty.awaitShow;
        app.current.id = sh.metaId, app.current.type = sh.type, app.current.name = sh.name, app.current.poster = sh.poster;
        openStreamsList(app, sh.videoId, sh.label);
        return;
    }
    if (down & KEY_B) {  // (out of it: this video isn't followed now; the host's next one is)
        s_partyAwaitHost = false;
        s_partyOwnSource = true;
    }
}

static void partyFollow(App& app, const party::Show& sh) {
    bgToPlayer(app);  // (browsing while the last one played: the new one is followed in the player)
    // the host's next episode of the series this guest plays: a source like its last (no list)
    const bool sameSeries = party::role() == party::Role::Guest && isSeries(sh.type) && app.current.id == sh.metaId &&
                            !s_lastStream.url.empty() && s_lastStream.url.compare(0, 11, "s3dshelper:") != 0;
    bool any = false;
    for (const Addon& a : app.addons) any = any || a.provides("stream", sh.type, sh.videoId);
    s_pty.followed = sh.videoId;
    s_pty.missing.clear();
    if (!any) {
        s_pty.missing = sh.addons;
        s_pty.missingShow = sh;
        if (app.view == View::Playing) stopPlayback(app, "");
        s_settingsPage = SettingsPage::Party;
        app.tab = Tab::Party;
        app.status = "No addon here has sources for " + sh.name + ": add one the host uses (below).";
        showSettings(app);
        return;
    }
    if (app.view == View::Playing) stopPlayback(app, "");
    app.current = MetaItem();
    app.current.id = sh.metaId, app.current.type = sh.type, app.current.name = sh.name, app.current.poster = sh.poster;
    app.fromBoard = false;
    if (party::role() == party::Role::Host) {  // (the queue's next: sent to everyone, the host picks a source)
        partySend(app, sh.videoId, sh.label);
        return;
    }
    if (s_pty.lastFollowed != sh.videoId) s_partyOwnSource = false;  // (a new video: the host's stream again)
    s_pty.lastFollowed = sh.videoId;
    s_partyAwaitHost = false;
    // The host's own stream on the same PC helper: no source to pick, no second conversion. Not when this console
    // can't play its format (an Old 3DS, a New 3DS host's H.264) or chose its own.
    const bool canPlay = !applog::oldConsole() || sh.fmt.find("lite=1") != std::string::npos;
    const bool sameHelper = app.settings.partyShare && !s_partyOwnSource && party::role() == party::Role::Guest && !sh.fmt.empty() &&
                            canPlay && app.settings.pcHelper && pchelper::available() && pchelper::baseUrl() == sh.helper;
    if (sameHelper && sh.helperId.empty() && sh.picking) {
        // the host picks for this helper: no source list here; a box says so, and its stream starts as soon as the
        // helper has it ready
        s_partyAwaitHost = true;
        app.videoId = sh.videoId, app.videoLabel = sh.label;
        s_pty.awaitShow = sh;
        return;
    }
    if (sameHelper && !sh.helperId.empty()) {
        app.videoId = sh.videoId, app.videoLabel = sh.label;
        pchelper::setFormatOverride(sh.fmt);
        s_shared3d = sh.fmt.find("sbs=1") != std::string::npos;
        s_pty.joinedFmt = sh.fmt;
        Stream st;
        st.url = "s3dshelper:" + sh.helperId, st.needsHelper = true, st.addonName = "The host's stream";
        st.label = "The party host's stream (" + pchelper::name() + ")";
        startPlayback(app, st);
        app.status = "Party: playing the host's stream (" + sh.name + ").";
        return;
    }
    if (sameSeries) {
        autoPlayVideo(app, sh.videoId, sh.label, s_lastStream);
        app.status = "Party: " + sh.name + (sh.label.empty() ? "" : " - " + sh.label) + ".";
        return;
    }
    openStreams(app, sh.videoId, sh.label);
    app.status = "Party: pick your source for " + sh.name + (sh.label.empty() ? "" : " - " + sh.label) + ".";
}

// Every frame: messages, the host's show and time out, a guest's player kept with the host's.
static void partyTick(App& app) {
    if (party::role() != party::Role::Host) pchelper::setLiteForce("");  // (one format: only while hosting)
    if (s_partyHostReq) {  // the player's options: host with this video (it goes on where it is)
        s_partyHostReq = false;
        party::begin(partyName(app));
        party::setColor(app.settings.partyColor);
        s_pty = PartyUi();
        party::host();
        s_pty.sentVideo = app.videoId;
        s_pty.gateVideo = app.videoId;  // (no wait for this one: it's playing already)
        const std::string code = party::myCode();
        showToast(app, "Hosting a watch party: others join from their Watch party tab" +
                           (code.empty() || code == "-" ? std::string(" (same Wi-Fi)") : " (code " + code + ")"));
    }
    // Parties on this Wi-Fi: noticed anywhere in the app (listening only), told once per host
    if (party::role() == party::Role::None && osGetTime() >= s_pty.foundCheckAt) {
        if (!s_pty.foundCheckAt) party::begin(partyName(app));  // (listening from the start)
        s_pty.foundCheckAt = osGetTime() + 1500;
        for (const party::Found& f : party::found())
            if (s_pty.foundTold.insert(f.host).second && !(app.view == View::Settings && s_settingsPage == SettingsPage::Party))
                showToast(app, f.host + " is hosting a watch party: join from the Watch party tab");
    }
    // out of a party: the queue's next once the video that played has ended and nothing else is going on
    if (party::role() == party::Role::None && s_queuePlayNext && !s_job && !inPlayer(app) && !kb_active() && !s_sendAsk.open) {
        s_queuePlayNext = false;
        if (!s_queue.empty()) {
            const QueueItem q = s_queue.front();
            s_queue.pop_front();
            queuePlay(app, q);
            return;
        }
    }
    if (!partyOn() && s_pty.chat.empty()) return;
    for (party::Msg& m : party::takeNew()) {
        if (m.react >= 0) {
            s_pty.floats.push_back({m.react, m.name, 0.55f + (rand() % 40) / 100.0f, osGetTime()});
            if (s_pty.floats.size() > 30) s_pty.floats.erase(s_pty.floats.begin());
            continue;
        }
        s_pty.chat.push_back(m);
        if (s_pty.chat.size() > 60) s_pty.chat.pop_front();
        if (!m.mine && (app.view != View::Playing || app.bottomOff)) showToast(app, m.name.empty() ? m.text : m.name + ": " + m.text);
    }
    if (s_settingsPage == SettingsPage::Party && app.view == View::Settings && party::role() == party::Role::None) party::look();
    if (s_settingsPage == SettingsPage::Party && app.view == View::Settings && osGetTime() >= s_pty.pageRefresh) {
        // (who's there, parties found, the code); faster while looking for parties on this Wi-Fi
        s_pty.pageRefresh = osGetTime() + (party::role() == party::Role::None ? 300 : 1000);
        showSettings(app);
    }
    const party::Role role = party::role();
    if (role == party::Role::Guest) {  // which video is open here, and has it loaded (the host waits for everyone)
        const bool open = inPlayer(app) && !s_playingYoutube && !app.videoId.empty();
        if (!open || app.videoId != s_pty.readyVideo) s_pty.readyVideo = open ? app.videoId : "", s_pty.readyLatched = false;
        if (open && !s_pty.readyLatched && s_player.duration() > 0 && !s_player.buffering()) s_pty.readyLatched = true;
        // ready: loaded, not waiting for data, and (the host paused) at the host's spot (a jump: where it jumped to)
        bool ready = s_pty.readyLatched && !s_player.buffering();
        bool hp = true, hLoading = false;
        double hpos = 0;
        if (ready && party::hostPlayback(hp, hpos, &hLoading) && !hp) ready = fabs(s_player.position() - hpos) < 1.5;
        party::setMyState(s_pty.readyVideo, ready);
    }
    if (role == party::Role::Host) {
        // One format for everyone: an Old 3DS guest on this helper: the host's next stream is in its format (one
        // conversion)
        pchelper::setLiteForce(app.settings.partyOneFormat && pchelper::available() ? party::guestLite(pchelper::baseUrl()) : "");
        if (int n = party::takeNewSuggestions()) {
            std::vector<party::Suggestion> g = party::suggestions();
            s_pty.notice = g.empty() ? "" : (n > 1 ? std::to_string(n) + " new suggestions" : g.back().from + " suggests " + g.back().show.name) +
                                                 "  (Watch party page)";
            s_pty.noticeUntil = osGetTime() + 6000;
            if (app.view != View::Playing && !s_pty.notice.empty()) showToast(app, s_pty.notice);
        }
        if (s_queuePlayNext && !s_job && !inPlayer(app) && !s_queue.empty()) {
            s_queuePlayNext = false;
            party::Show next = s_queue.front();
            s_queue.pop_front();
            partyFollow(app, next);  // (its source list: the host picks a source too)
            app.status = "Party: next in the queue: pick your source for " + next.name + ".";
            return;
        }
        const bool playing = inPlayer(app) && !s_playingYoutube && !app.videoId.empty() && app.videoId != s_partySoloVideo;
        if (!playing && !s_pty.sentVideo.empty() && app.videoId == s_pty.sentVideo) {
            std::string id, fmt;  // the helper has the host's pick ready: guests on it start now (with the host)
            shareGet(id, fmt);
            if (!id.empty()) {
                party::Show sh = partyShowOf(app, app.videoId, app.videoLabel);
                sh.helper = pchelper::baseUrl(), sh.helperId = id, sh.fmt = fmt;
                party::setShow(sh);
            }
        }
        if (inPlayer(app) && app.videoId == s_partySoloVideo) return;  // ("only me": the party isn't told)
        if (playing) {
            const u64 now = osGetTime();
            const double pos = s_player.position();
            if (app.videoId != s_pty.gateVideo) {  // a new video: held until everyone has loaded it (or START)
                s_pty.gateVideo = app.videoId;
                s_pty.gateOpen = !app.settings.partyWait;
                s_pty.gateSince = now, s_pty.resumeAfterGate = true, s_pty.hostTickPos = -1;
            } else if (s_pty.hostTickPos >= 0 && app.settings.partyWait && !party::members().empty() && party::members().size() > 1) {
                // a jump: far from where the time alone would have brought it
                const double expect = s_pty.hostTickPos + (s_player.paused() ? 0 : (now - s_pty.hostTickAt) / 1000.0);
                if (fabs(pos - expect) > 1.5) {
                    if (s_pty.gateOpen) s_pty.resumeAfterGate = !s_player.paused();  // (paused before it: stays paused after)
                    s_pty.gateOpen = false;
                    s_pty.gateSince = now;
                    if (!s_player.paused()) s_player.togglePause();  // everyone pauses (guests follow the host's pause)
                }
            }
            s_pty.hostTickPos = pos, s_pty.hostTickAt = now;
            {  // who is loading
                const bool meReady = s_player.duration() > 0 && !s_player.buffering();
                std::vector<std::string> w = party::notReady();
                const bool loading = !w.empty() || !meReady;
                if (s_pty.someoneLoading && !loading && !party::members().empty()) s_pty.readyAt = now;
                s_pty.someoneLoading = loading;
                if (s_pty.gateOpen) s_pty.waiting = w;
            }
            if (!s_pty.gateOpen) {
                const bool meReady = s_player.duration() > 0 && !s_player.buffering();
                s_pty.waiting = party::notReady();
                // (a moment first: the guests hear of the jump and say they're not there yet)
                if (meReady && s_pty.waiting.empty() && now - s_pty.gateSince > 1500) {
                    s_pty.gateOpen = true;
                    if (s_player.paused() && s_pty.resumeAfterGate) s_player.togglePause();
                    s_pty.resumeAfterGate = true;
                } else if (meReady && !s_player.paused()) {
                    s_player.togglePause();
                }
            }
            if (app.videoId != s_pty.hostVideo) {  // the addons that have it (for guests who have none)
                s_pty.hostVideo = app.videoId;
                s_pty.hostAddons.clear();
                for (const Addon& a : app.addons)
                    if (a.provides("stream", app.current.type, app.videoId)) s_pty.hostAddons.push_back({a.name, plainAddonLink(a.transportUrl)});
            }
            party::Show sh;
            sh.type = app.current.type, sh.metaId = app.current.id, sh.videoId = app.videoId, sh.name = app.current.name;
            sh.label = app.videoLabel, sh.poster = app.current.poster, sh.addons = s_pty.hostAddons;
            if (!app.helperId.empty()) {  // its PC helper stream: guests on the same helper play it too (one conversion)
                sh.helper = pchelper::baseUrl(), sh.helperId = app.helperId;
                std::string sid, sfmt;  // (the format its stream really has: set when it was got ready)
                shareGet(sid, sfmt);
                sh.fmt = pchelper::formatOverridden() || sid != app.helperId ? "" : sfmt;
            }
            party::setShow(sh);
            s_pty.lastPos = s_player.position();
            party::setPlayback(!s_player.paused() && !s_player.buffering(), s_pty.lastPos, !s_player.paused() && s_player.buffering());
        } else {
            party::setPlayback(false, s_pty.lastPos);  // (stopped: everyone waits where it was)
        }
        return;
    }
    if (role != party::Role::Guest || !party::connected()) return;
    party::Show sh;
    if (s_partySplitReq && inPlayer(app)) {  // player options: own source / the host's stream
        bgToPlayer(app);
        const int req = s_partySplitReq;
        s_partySplitReq = 0;
        if (req == 1) {
            s_partyOwnSource = true;
            const std::string id = app.videoId, label = app.videoLabel;
            stopPlayback(app, "");
            pchelper::setFormatOverride("");
            openStreamsList(app, id, label);
            app.status = "Party: pick your own source (the host's time is kept).";
        } else {
            s_partyOwnSource = false;
            s_pty.followed.clear();  // (followed again: the host's stream)
        }
        return;
    }
    s_partySplitReq = 0;
    if (party::hostShow(sh) && !sh.empty() && sh.videoId != s_pty.followed && !s_job && !kb_active()) {
        partyFollow(app, sh);
        return;
    }
    // The host's stream changed format: a guest on it follows, at the host's time (its own 2D-to-3D setting isn't
    // touched)
    if (pchelper::formatOverridden() && inPlayer(app) && !s_job && party::hostShow(sh) &&
        sh.videoId == s_pty.followed && sh.helperId == app.helperId && !sh.fmt.empty() && sh.fmt != s_pty.joinedFmt) {
        bgToPlayer(app);  // (it starts again: in the player)
        s_pty.joinedFmt = sh.fmt;
        const bool to3d = sh.fmt.find("sbs=1") != std::string::npos;
        if (applog::oldConsole() && sh.fmt.find("lite=1") == std::string::npos) {  // (can't play it: its own source)
            s_partySplitReq = 1;
            return;
        }
        pchelper::setFormatOverride(sh.fmt);
        s_shared3d = to3d;
        bool hp = true;
        double hpos = s_player.position();
        party::hostPlayback(hp, hpos);
        reopenAt(app, std::max(0.0, hpos + (applog::oldConsole() ? 3 : 1.5)), to3d ? "The host switched to 3D" : "The host switched to 2D");
        return;
    }
    // one format: an Old 3DS sharing the host's stream asks for its format (the host then streams in it)
    party::setMyFormat(applog::oldConsole() && app.settings.partyShare && !s_partyOwnSource && app.settings.pcHelper &&
                               pchelper::available()
                           ? pchelper::baseUrl() + "|" + pchelper::liteQuery()
                           : "");
    if (s_partyAwaitHost && party::hostShow(sh) && sh.videoId == s_pty.followed && !s_job && !kb_active()) {
        if (!sh.helperId.empty()) {
            partyFollow(app, sh);  // the host's pick is ready on the helper: its stream
            return;
        }
        if (!sh.picking) {
            s_partyAwaitHost = false;  // the host's pick doesn't go through the helper: this console's own sources
            s_partyOwnSource = true;
            app.current = MetaItem();
            app.current.id = sh.metaId, app.current.type = sh.type, app.current.name = sh.name, app.current.poster = sh.poster;
            openStreamsList(app, sh.videoId, sh.label);
            app.status = "Party: the host's source doesn't go through the PC helper: pick your own.";
        }
    }
    if (!partyGuestSync(app)) {
        s_pty.syncing = false;
        if (s_player.rate() != 1.0) s_player.setRate(1.0);
        return;
    }
    bool hp, loading = false;
    double hpos;
    if (!party::hostPlayback(hp, hpos, &loading)) return;
    const u64 t = osGetTime();
    const double my = s_player.position();
    // Syncing: one jump to a spot ahead of the host (far enough for this console to load there in time), paused
    // there, and played the moment the host reaches it. Missed (the host got there first): a bigger margin (learnt
    // for next time). Smooth sync: a small gap is closed by playing a few percent faster or slower (the picture
    // follows the sound, late frames skipped) - no jump, no pause. Only a big gap that lasts (seconds off for a
    // while) waits ahead as above. A host's pause or play only pauses or plays here: no jump, and a moment's grace
    // after it. Pause and play: a pause only pauses here, where it is; on play, a guest that's ahead stays paused
    // until the host's time reaches it, else it plays at once. Far off: over kPartyJump seconds off, the guest jumps
    // to the host's time at once (playing or paused); the waiting / speeding up below is only for smaller gaps.
    const double kPartyJump = 3.0;
    if (hp != s_pty.hostWasPlaying) {
        s_pty.hostWasPlaying = hp;
        s_pty.graceUntil = t + 3000;
        s_pty.bigSince = 0;
        if (hp) {
            const double ahead = my - hpos;
            s_pty.holdUntil = ahead > 0.04 && ahead <= kPartyJump ? t + (u64)(ahead * 1000) : 0;
            s_pty.driftF = std::min(0.0, ahead);
        }
    }
    if (!hp) {
        // The host paused: far off (either way), straight to its paused frame, staying paused
        const double off = my - hpos;
        if (!loading && fabs(off) > kPartyJump && t >= s_pty.seekCool && !s_player.buffering()) {
            s_player.setRate(1.0);
            if (!s_player.paused()) s_player.togglePause();
            s_player.seek(hpos);
            s_pty.seekCool = t + 4000;
            s_pty.holdUntil = 0, s_pty.driftF = 0, s_pty.syncing = false, s_pty.bigSince = 0, s_pty.farSince = 0;
            applog::log("party: %.1f s %s the paused host: going to its frame", fabs(off), off > 0 ? "ahead of" : "behind");
            return;
        }
        // The host paused: a guest behind plays on (a little faster) to the host's paused frame and pauses there;
        // one ahead pauses at once and, on play, waits for the host to reach it (above). So everyone starts again on
        // the same frame.
        const bool behind = !loading && hpos - my > 0.03 && hpos - my <= kPartyJump + 0.5 && !s_player.buffering();
        if (behind) {
            s_player.setRate(applog::oldConsole() ? 1.15 : 1.25);
            if (s_player.paused()) s_player.togglePause();
        } else {
            s_player.setRate(1.0);
            if (!s_player.paused()) s_player.togglePause();
        }
        return;
    }
    if (s_player.paused() && t >= s_pty.holdUntil) s_player.togglePause();
    if (s_player.buffering()) {  // loading: nothing to steer meanwhile
        s_player.setRate(1.0);
        s_pty.lastSyncAt = t;
        return;
    }
    const double drift = my - hpos;
    // ahead of the host by over kPartyJump (for 0.3 s: not one late ping), or far behind (over 20 s, where speeding
    // up can't close it): to the host's time at once, a moment ahead for the time loading there takes
    if (drift > kPartyJump || drift < -20) {
        if (!s_pty.farSince) s_pty.farSince = t;
    } else {
        s_pty.farSince = 0;
    }
    if (s_pty.farSince && t - s_pty.farSince >= 300 && t >= s_pty.seekCool) {
        s_player.setRate(1.0);
        s_player.seek(hpos + (applog::oldConsole() ? 2.5 : 1.5));
        s_pty.seekCool = t + 5000;
        s_pty.graceUntil = t + 3000;
        s_pty.holdUntil = 0, s_pty.driftF = 0, s_pty.syncing = false, s_pty.bigSince = 0, s_pty.farSince = 0;
        applog::log("party: %.1f s %s the host: going to its time", fabs(drift), drift > 0 ? "ahead of" : "behind");
        return;
    }
    const double dt = s_pty.lastSyncAt ? std::min(0.5, (t - s_pty.lastSyncAt) / 1000.0) : 0;
    s_pty.lastSyncAt = t;
    s_pty.driftF += (drift - s_pty.driftF) * std::min(1.0, dt / 0.8);  // (smoothed: network jitter isn't drift)
    const double big = applog::oldConsole() ? 3 : 2;
    // Far off: never a jump (on a helper stream that reloads it). Behind: as fast as it goes (late frames skipped,
    // from what's buffered); ahead: paused for the host. "Syncing" on the bottom screen meanwhile.
    if (s_partySyncNow) {  // the "Sync now" option: start catching up at once (no jump)
        s_partySyncNow = false;
        s_pty.driftF = drift;
        if (fabs(drift) >= 0.3) s_pty.syncing = true;
        else showToast(app, "Already in sync with " + party::hostName());
        applog::log("party: sync now (%.2f s off)", drift);
    }
    if (fabs(s_pty.driftF) > big && t >= s_pty.graceUntil) {
        if (!s_pty.bigSince) s_pty.bigSince = t;
        if (t - s_pty.bigSince > 3000 && !s_pty.syncing) {
            s_pty.syncing = true;
            applog::log("party: syncing, %.1f s off", s_pty.driftF);
        }
    } else {
        s_pty.bigSince = 0;
    }
    if (s_pty.syncing && fabs(s_pty.driftF) < 0.3) {
        s_pty.syncing = false;
        applog::log("party: synced");
    }
    const double d = s_pty.driftF;
    if (s_pty.syncing && d > 0) {  // ahead: wait for the host, paused (no jump)
        s_player.setRate(1.0);
        s_player.togglePause();
        s_pty.holdUntil = t + (u64)(drift * 1000);
        s_pty.driftF = 0;
        s_pty.syncing = false;
        return;
    }
    // ease: faster when behind (more while syncing), 10% slower when ahead; back to 1 within 0.04 s
    const bool on = fabs(s_player.rate() - 1.0) > 0.001;
    if (fabs(d) < (on ? 0.04 : 0.12)) {
        s_player.setRate(1.0);
    } else {
        const double up = s_pty.syncing ? (applog::oldConsole() ? 1.15 : 1.25) : (applog::oldConsole() ? 1.06 : 1.12);
        s_player.setRate(std::max(0.9, std::min(up, 1.0 - d * (s_pty.syncing ? 0.3 : 0.1))));
    }
}

static void s_pty_openGate() { s_pty.gateOpen = true, s_pty.resumeAfterGate = true; }
static bool partyGateWaiting() {
    if (party::role() != party::Role::Host || s_pty.gateVideo.empty() || party::members().size() < 2) return false;
    return !s_pty.gateOpen || s_pty.someoneLoading || osGetTime() - s_pty.readyAt < 4000;
}
static bool partySyncing() { return s_pty.syncing && party::role() == party::Role::Guest; }
static bool partyAllReady() { return !s_pty.someoneLoading && s_pty.gateOpen; }
static std::string partyGateText() {
    const int total = (int)party::members().size() - 1;  // (the guests)
    const int ready = std::max(0, total - (int)s_pty.waiting.size());
    if (!s_pty.someoneLoading && s_pty.gateOpen) return "Everyone is ready (" + std::to_string(total) + "/" + std::to_string(total) + ")";
    std::string who;
    for (size_t i = 0; i < s_pty.waiting.size() && i < 3; ++i) who += (i ? ", " : "") + s_pty.waiting[i];
    if (s_pty.waiting.size() > 3) who += " and " + std::to_string(s_pty.waiting.size() - 3) + " more";
    std::string t = std::to_string(ready) + "/" + std::to_string(total) + " ready. ";
    if (who.empty()) t = s_pty.gateOpen ? "Loading... " : "Everyone is ready, loading here... ";
    else t += "Still loading: " + who + ".";
    if (!s_pty.gateOpen) t += "  [START] start now";
    return t;
}
static void partyDrawNotice() {
    if (party::role() != party::Role::Host || s_pty.notice.empty() || osGetTime() >= s_pty.noticeUntil) return;
    const float w = std::min(s_W - 12, textWidthOf(s_pty.notice, 0.42f) + 16);
    fx::roundRect(s_W - w - 6, s_H - 26, 0.9f, w, 20, 8, fx::alpha(kBar, 230));
    textZ(s_pty.notice, s_W - w + 2, s_H - 23, 0.42f, kText, 0.91f);
}
static void partyVideoFinished(App& app) {
    (void)app;
    if (party::role() != party::Role::Guest && !s_queue.empty()) s_queuePlayNext = true;
}
// The queue's next, out of a party: its page behind, a source like the last one started (none: its sources list).
static void queuePlay(App& app, const QueueItem& q) {  // (nothing playing by now)
    if (app.current.id != q.metaId || app.current.id.empty()) {
        app.current = MetaItem();
        app.current.id = q.metaId, app.current.type = q.type, app.current.name = q.name, app.current.poster = q.poster;
        app.episodes = q.episodes;
        app.details = q.details;
    } else if (app.episodes.empty()) {
        app.episodes = q.episodes;
    }
    app.fromBoard = false;
    app.episodeRef = 0;
    for (size_t i = 0; i < app.episodes.size(); ++i)
        if (app.episodes[i].id == q.videoId) app.episodeRef = (int)i;
    app.titleOnButton = !isSeries(q.type);
    app.trailerTried = true;  // (no trailer behind: the video starts)
    showEpisodes(app);
    autoPlayVideo(app, q.videoId, q.label, s_lastStream);
    showToast(app, "Next in the queue: " + q.name + (q.label.empty() || q.label == q.name ? "" : " - " + q.label));
}
// The queue's entry at i plays now (the rest stays queued).
static void queuePlayAt(App& app, size_t i) {
    if (i >= s_queue.size()) return;
    if (party::role() == party::Role::Host) {  // (the party's: sent to everyone, the host picks a source)
        std::rotate(s_queue.begin(), s_queue.begin() + i, s_queue.begin() + i + 1);
        s_queuePlayNext = true;
        if (s_bgPlay) bgEnd(app, "");
        else if (app.view == View::Playing) stopPlayback(app, "");
        return;
    }
    const QueueItem q = s_queue[i];
    s_queue.erase(s_queue.begin() + i);
    s_queuePlayNext = false;
    if (s_bgPlay) bgEnd(app, "");
    else if (app.view == View::Playing) closeForNext(app, false);
    queuePlay(app, q);
}
static bool partySuggestRow(const App& app) {
    party::Show sh;
    return party::role() == party::Role::Guest && party::connected() && !app.videoId.empty() && app.videoId != "test" &&
           !(party::hostShow(sh) && sh.videoId == app.videoId);
}
static void partySuggestCurrent(App& app) {
    party::Show sh;
    sh.type = app.current.type, sh.metaId = app.current.id, sh.videoId = app.videoId, sh.name = app.current.name;
    sh.label = app.videoLabel, sh.poster = app.current.poster;
    party::suggest(sh);
    showToast(app, "Suggested to " + party::hostName() + ": " + sh.name + (sh.label.empty() ? "" : " - " + sh.label));
}

// Settings > Watch party.
static void showPartyPage(App& app) {
    app.view = View::Settings;
    Screen& s = app.screen;
    size_t cursor = s.title == "Watch party" ? s.cursor : 0;
    s = Screen();
    s.title = "Watch party";
    party::begin(partyName(app));
    party::setColor(app.settings.partyColor);
    const party::Role role = party::role();
    const std::string code = party::myCode();
    const std::string codeText = code.empty() ? "finding it..." : code == "-" ? "none (no internet answer): same Wi-Fi only" : code;
    if (role == party::Role::None) {
        s.add("Your name: " + partyName(app), "What others see beside your chat and reactions.", 601);
        s.add("Your name's colour: " + nameColorText(app), "The colour of your name in the chat, as others see it.", 608);
        s.add("Host a party", "Others on this Wi-Fi find it under Join; over the internet they type your code (below).", 602);
        s.add(std::string("Wait for everyone to load: ") + (app.settings.partyWait ? "On" : "Off"),
              "When you host: a new video starts once everyone has loaded it (START starts it anyway). Off: at once.", 609);
        s.add(app.settings.partyRooms.empty() ? "Host with a room code (set the rooms service first)" : "Host with a room code",
              "Asks the rooms service (address below) for a short code to give out: nobody types long codes.", 603);
        const std::vector<party::Found> found = party::found();  // (a copy: found() returns a new list each call)
        for (size_t i = 0; i < found.size() && i < 8; ++i) {
            const party::Found& f = found[i];
            s.add("Join " + f.host + "'s party" + (f.title.empty() ? "" : " (" + f.title + ")"), "On this Wi-Fi.", 620 + (int)i);
        }
        if (found.empty()) s.add("(No parties on this Wi-Fi right now)", "A party hosted on this Wi-Fi shows up here.", kRowInfo);
        s.add("Join with a code", "The host's code (XXXXX-XXXXX-X), from their Watch party page.", 604);
        s.add("Join with a room code", "The 6-letter code of a room (the host got it from the rooms service).", 605);
        s.add("Your code: " + codeText,
              "Give it to a host whose router doesn't let you in: they choose Let someone in and type it (both then knock).", kRowInfo);
    } else {
        s.add(party::status(), role == party::Role::Host ? "You control play, pause and seeking for everyone." :
                                                            "The host controls play, pause and seeking.", kRowInfo);
        if (!party::roomCode().empty()) s.add("Room code: " + party::roomCode(), "Others choose Join with a room code and type it.", kRowInfo);
        if (role == party::Role::Host) s.add("Your code: " + codeText, "Others choose Join with a code and type it.", kRowInfo);
        std::vector<std::string> who = party::members();
        std::string names;
        for (size_t i = 0; i < who.size(); ++i) names += (i ? ", " : "") + who[i];
        s.add(std::to_string(who.size()) + " here: " + names, "Everyone in the party.", kRowInfo);
        party::Show sh;
        if (role == party::Role::Guest && party::hostShow(sh) && !sh.empty()) {
            s.add("Watching: " + sh.name + (sh.label.empty() ? "" : " - " + sh.label) + "  (A: pick your source)",
                  "Your own source for it: through your PC helper, in 3D, or straight on the 3DS: the time stays the host's.", 640);
            if (!s_pty.missing.empty() || s_pty.missingShow.videoId == sh.videoId)
                for (size_t i = 0; i < s_pty.missing.size() && i < 4; ++i)
                    s.add("   Add " + s_pty.missing[i].first + " (has sources for it)",
                          "Adds it (" + s_pty.missing[i].second + "); then pick the show again above.", 650 + (int)i);
        }
        s.add("Your name: " + partyName(app), "What others see beside your chat and reactions (a change shows at once).", 601);
        s.add("Your name's colour: " + nameColorText(app), "The colour of your name in the chat, as others see it.", 608);
        if (role == party::Role::Host)
            s.add(std::string("One stream for everyone: ") + (app.settings.partyOneFormat ? "On" : "Off"),
                  "On: with an Old 3DS on the same PC helper, your stream is in its format too, so the PC converts once "
                  "and everyone plays the same stream. Off: each console gets its own format (one conversion each).", 614);
        if (role == party::Role::Guest)
            s.add(std::string("Share the host's stream: ") + (app.settings.partyShare ? "On" : "Off"),
                  "On: on the same PC helper you play the host's own stream (its 3D and format; one conversion for "
                  "everyone). Off, or if this console can't play it: you pick your own source (a stream of your own).", 613);
        if (role == party::Role::Host) {
            const std::vector<party::Suggestion> g = party::suggestions();
            for (size_t i = 0; i < g.size() && i < 10; ++i)
                s.add("Suggested by " + g[i].from + ": " + g[i].show.name + (g[i].show.label.empty() ? "" : " - " + g[i].show.label),
                      "A: accept (into the queue, played after this video)   Left: reject.", 660 + (int)i);
            for (size_t i = 0; i < s_queue.size() && i < 8; ++i)
                s.add("Queue " + std::to_string(i + 1) + ": " + s_queue[i].name +
                          (s_queue[i].label.empty() ? "" : " - " + s_queue[i].label) + (i == 0 ? "  (A: play it now)" : ""),
                      i == 0 ? "Plays when this video ends; A plays it now (you pick a source, everyone follows). Left: take it out."
                             : "Left: take it out of the queue.",
                      680 + (int)i);
            s.add(std::string("Wait for everyone to load: ") + (app.settings.partyWait ? "On" : "Off"),
                  "On: a new video starts once everyone has loaded it (START starts it anyway). Off: at once.", 609);
            s.add("Let someone in with their code", "For a guest whose router keeps you out: type their code.", 610);
        }
        s.add("Say something", "A chat message to everyone (also: Chat on the bottom screen while watching).", 611);
        s.add(role == party::Role::Host ? "End the party" : "Leave the party", "", 612);
    }
    s.add(std::string("Reactions on the video: ") + (app.settings.partyReactions ? "On" : "Off"),
          "Everyone's reactions rise over the picture. Off: they're hidden (yours still go out).", 607);
    s.add("Rooms service: " + (app.settings.partyRooms.empty() ? std::string("not set") : app.settings.partyRooms),
          "The address of the rooms service (worker/ in " APP_NAME ": a Cloudflare Worker you set up), for room codes.", 606);
    s.hint = "[A] choose  [B] back";
    s.cursor = std::min(cursor, s.rows.size() - 1);
}

static void partyInput(App& app, u32 down) {
    const int ref = app.screen.ref();
    if (ref == 614) {
        app.settings.partyOneFormat = !app.settings.partyOneFormat;
        storage::saveSettings(app.settings);
        showSettings(app);
        return;
    }
    if (ref == 613) {
        app.settings.partyShare = !app.settings.partyShare;
        storage::saveSettings(app.settings);
        s_pty.followed.clear();  // (follow the host's video again, the new way)
        showSettings(app);
        return;
    }
    if (ref == 609) {
        app.settings.partyWait = !app.settings.partyWait;
        storage::saveSettings(app.settings);
        showSettings(app);
        return;
    }
    if (ref >= 660 && ref < 680) {  // a suggestion: A accept, Left reject
        const std::vector<party::Suggestion> g = party::suggestions();
        const size_t i = (size_t)(ref - 660);
        if (i < g.size()) {
            party::dropSuggestion(g[i].show.videoId);
            if (down & KEY_A) {
                s_queue.push_back(g[i].show);
                party::say("Up next: " + g[i].show.name + (g[i].show.label.empty() ? "" : " - " + g[i].show.label) +
                           " (suggested by " + g[i].from + ")");
            }
        }
        showSettings(app);
        return;
    }
    if (ref >= 680 && ref < 700) {  // the queue: A on the first plays it now, Left takes one out
        const size_t i = (size_t)(ref - 680);
        if (i < s_queue.size()) {
            if (down & KEY_A) {
                if (i == 0) {
                    s_queuePlayNext = true;
                    if (app.view == View::Playing) stopPlayback(app, "");
                }
            } else {
                s_queue.erase(s_queue.begin() + i);
            }
        }
        showSettings(app);
        return;
    }
    if (ref == 607) {
        if (down & (KEY_A | KEY_DLEFT | KEY_DRIGHT)) app.settings.partyReactions = !app.settings.partyReactions;
        storage::saveSettings(app.settings);
        showSettings(app);
        return;
    }
    if (!(down & KEY_A)) return;
    std::string in;
    if (ref >= 620 && ref < 640) {
        std::vector<party::Found> f = party::found();
        if ((size_t)(ref - 620) < f.size()) party::joinFound(f[ref - 620]);
        s_pty = PartyUi();
    } else if (ref >= 650 && ref < 660) {
        size_t i = (size_t)(ref - 650);
        if (i < s_pty.missing.size()) {
            installAddon(app, s_pty.missing[i].second, "", s_pty.missing[i].first);
            s_pty.followed.clear();  // (then the show again)
            return;
        }
    } else
        switch (ref) {
            case 601:
                askMyName(app);
                break;
            case 608:
                nameColorOpen(app);
                break;
            case 602:
                s_pty = PartyUi();
                party::host();
                break;
            case 603:
                if (app.settings.partyRooms.empty()) {
                    app.status = "Set the rooms service's address first (the last row).";
                    break;
                }
                s_pty = PartyUi();
                party::roomHost(app.settings.partyRooms);
                break;
            case 604:
                askText("The host's code (XXXXX-XXXXX-X)", 20, "", [](App& app, const std::string& in) {
                    s_pty = PartyUi();
                    if (!party::joinCode(in)) app.status = "That isn't a code: check the letters (it has 11, in 3 groups).";
                    showSettings(app);
                });
                break;
            case 605:
                if (app.settings.partyRooms.empty()) {
                    app.status = "Set the rooms service's address first (the last row).";
                    break;
                }
                askText("The room code", 12, "", [](App& app, const std::string& in) {
                    s_pty = PartyUi();
                    party::roomJoin(app.settings.partyRooms, in);
                    showSettings(app);
                });
                break;
            case 606:
                askText("The rooms service's address (https://...workers.dev)", 200, app.settings.partyRooms, [](App& app, const std::string& in) {
                    app.settings.partyRooms = in;
                    storage::saveSettings(app.settings);
                    showSettings(app);
                });
                break;
            case 610:
                askText("Their code (XXXXX-XXXXX-X)", 20, "", [](App& app, const std::string& in) {
                    if (!party::letIn(in)) app.status = "That isn't a code: check the letters (it has 11, in 3 groups).";
                    showSettings(app);
                });
                break;
            case 611:
                askText("Say something to the party", 200, "", [](App&, const std::string& in) { party::say(in); });
                break;
            case 612:
                party::leave();
                s_pty = PartyUi();
                break;
            case 640: {
                party::Show sh;
                if (party::hostShow(sh) && !sh.empty()) partyFollow(app, sh);
                return;
            }
            default:
                return;
        }
    showSettings(app);
}

static void settingsInput(App& app, u32 down) {
    int dir = (down & KEY_DLEFT) ? -1 : (down & (KEY_DRIGHT | KEY_A)) ? 1 : 0;
    if (!dir) return;
    if (s_settingsPage == SettingsPage::Offline) {
        offlineInput(app, down);
        return;
    }
    if (s_settingsPage == SettingsPage::Party) {
        partyInput(app, down);
        return;
    }
    if (s_settingsPage == SettingsPage::Themes || s_settingsPage == SettingsPage::ThemeLoad || s_settingsPage == SettingsPage::ThemeEdit) {
        themesInput(app, down);
        return;
    }
    if (s_settingsPage != SettingsPage::Main) {
        addonsInput(app, down);
        return;
    }
    if (app.screen.ref() <= kRowSection && app.screen.ref() > kRowSection - (int)settingsGroups().size()) {
        const size_t k = (size_t)(kRowSection - app.screen.ref());
        if (k < s_settingsOpen.size()) s_settingsOpen[k] = (down & KEY_A) ? !s_settingsOpen[k] : dir > 0;
        showSettings(app);
        return;
    }
    switch (app.screen.ref()) {
        case 0: app.settings.onlyPlayable = !app.settings.onlyPlayable; break;
        case 1: app.settings.hardwareDecoding = !app.settings.hardwareDecoding; break;
        case 2: cycleLang(app.settings.subtitleLang, dir); break;
        case 9: cycleLang(app.settings.audioLang, dir); break;
        case 10: app.settings.subSize = (app.settings.subSize + dir + 3) % 3; break;
        case 11: app.settings.pictureMode = (app.settings.pictureMode + dir + 4) % 4; break;
        case 12: app.settings.flip = (app.settings.flip + dir + 4) % 4; break;
        case 35: app.settings.rotate = (app.settings.rotate + dir + 4) % 4; break;
        case 36:
            if (down & KEY_A) openSourceFilters(app);
            return;
        case 13: app.settings.showInfo = !app.settings.showInfo; break;
        case 14: {
            // 0% .. 400% in 10% steps, wrapping around.
            int v = (int)lround(app.settings.volume * 10) + dir;
            app.settings.volume = (v < 0 ? 40 : v > 40 ? 0 : v) / 10.0f;
            break;
        }
        case 18: app.settings.brightness = stepBrightness(app.settings.brightness, dir); break;
        case 19: app.settings.subBackground = !app.settings.subBackground; break;
        case 20: app.settings.ambient = (app.settings.ambient + dir + 4) % 4; break;
        case 21: app.settings.autoTrailers = !app.settings.autoTrailers; break;
        case 70: app.settings.skipIntro = (app.settings.skipIntro + dir + 3) % 3; break;
        case 71: app.settings.nextEpisode = (app.settings.nextEpisode + dir + 3) % 3; break;
        case 74: {
            static const int waits[] = {5, 10, 15, 20, 30};
            int at = 2;
            for (int i = 0; i < 5; ++i)
                if (waits[i] == app.settings.nextWait) at = i;
            app.settings.nextWait = waits[(at + dir + 5) % 5];
            break;
        }
        case 72: app.settings.bgSound = !app.settings.bgSound; break;
        case 73: app.settings.ytAutoplay = !app.settings.ytAutoplay; break;
        case 23: app.settings.faceTilt = !app.settings.faceTilt; break;
        case 31: app.settings.wide800 = !app.settings.wide800; break;
        case 37: app.settings.uiTurn = (app.settings.uiTurn + dir + 5) % 5; break;
        case 52: app.settings.bottomInfo = !app.settings.bottomInfo; break;
        case 57:
            if (down & KEY_A) calOpen();
            return;
        case 60:
            if (down & KEY_A) askMyName(app);
            return;
        case 61:
            if (down & KEY_A) nameColorOpen(app);
            return;
        case 59: stepYtHeight(app, dir); break;
        case 58: app.settings.cursorSpeed = std::max(1, std::min(10, app.settings.cursorSpeed + (dir < 0 ? -1 : 1))); break;
        case 55: app.settings.circlePad = (app.settings.circlePad + (dir < 0 ? 2 : 1)) % 3; break;
        case 56: app.settings.cStick = (app.settings.cStick + (dir < 0 ? 2 : 1)) % 3; break;
        case 54:
            if (!(down & KEY_A)) return;
            s_mainSettingsCursor = app.screen.cursor;
            s_settingsPage = SettingsPage::Party;
            app.status.clear();
            showSettings(app);
            return;
        case 53:
            if (!(down & KEY_A)) return;
            s_mainSettingsCursor = app.screen.cursor;
            s_settingsPage = SettingsPage::Themes;
            app.status.clear();
            showSettings(app);
            return;
        case 38: app.settings.gestures = !app.settings.gestures; break;
        case 39:
            if (!(down & KEY_A)) return;
            gestureHelpReset();
            app.status = "The gesture help shows again in Shorts.";
            showSettings(app);
            return;
        case 28: app.settings.loadViaHelper = !app.settings.loadViaHelper; break;
        case 29: app.settings.oldVideo = 1 - app.settings.oldVideo; break;
        case 30: {  // Auto, then 300 .. 2000 kbit/s
            static const int steps[7] = {0, 300, 500, 700, 1000, 1500, 2000};
            int i = 0;
            while (i < 7 && steps[i] != app.settings.videoKbps) ++i;
            i = i == 7 ? 0 : (i + (dir < 0 ? 6 : 1)) % 7;
            app.settings.videoKbps = steps[i];
            break;
        }
        case 51:
            app.settings.to3dVertical = !app.settings.to3dVertical;
            break;
        case 24:
            app.settings.to3d = !app.settings.to3d;
            if (app.settings.to3d && !pchelper::sbsReady()) pchelper::setup3d();
            break;
        case 25: {  // Auto, MiDaS, Distill 322, 392, 448
            static const int order[5] = {-1, 0, 322, 392, 448};
            pchelper::Depth dp = pchelper::depth();
            int cur = dp.autoPick ? -1 : dp.model, i = 0;
            while (i < 5 && order[i] != cur) ++i;
            i = (i + (dir < 0 ? 4 : 1)) % 5;
            pchelper::setDepthModel(order[i]);
            break;
        }
        case 26:
            if (pchelper::depth().testing.empty()) pchelper::testDepth();
            break;
        case 27:
            app.settings.posterSize = (app.settings.posterSize + dir + 3) % 3;
            setPosterSize(app.settings.posterSize);
            break;
        case 22:
            app.settings.fontSize = (app.settings.fontSize + dir + 3) % 3;
            s_fontScale = kFontScales[app.settings.fontSize];
            break;
        case 3: app.settings.autoResume = !app.settings.autoResume; break;
        case 17:
            app.settings.uiSounds = !app.settings.uiSounds;
            sound::setEnabled(app.settings.uiSounds);
            break;
        case 4:
            app.settings.requireKnownAudio = !app.settings.requireKnownAudio;
            s_checker.setAddons(app.addons.shared(), app.settings.requireKnownAudio, app.helperMode);  // answers change
            break;
        case 8:
            app.settings.pcHelper = !app.settings.pcHelper;
            if (!app.settings.pcHelper && app.helperMode) {
                app.helperMode = false;
                s_checker.setAddons(app.addons.shared(), app.settings.requireKnownAudio, false);
            }
            break;
        case 7:
            if (down & KEY_A) openCredits();
            break;
        case 50:
            if (down & KEY_A) openLogView();
            return;
        case 34:
            if (!(down & KEY_A)) return;
            s_mainSettingsCursor = app.screen.cursor;
            s_settingsPage = SettingsPage::Addons;
            s_addonsCursor = 0;
            app.status.clear();
            showSettings(app);
            return;
        case 5:
            if (!(down & KEY_A)) return;
            storage::clearHistory();
            app.status = "Watch history cleared.";
            showSettings(app);
            return;
        case 6:
            if (!(down & KEY_A)) return;
            app.status = app.authKey.empty() ? "" : "Signed out.";
            storage::clearAuthKey();
            storage::removeFile(kAddonsFile);
            app.pendingAddons.clear();  // (that account's)
            app.hasPendingAddons = false;
            app.authKey.clear();
            app.addons.clear();
            addonsChanged(app);
            app.library.clear();  // (its titles too: the next account has its own)
            app.board.clear();
            app.boardRow = 0;
            showSignIn(app);
            return;
        default:
            return;
    }
    storage::saveSettings(app.settings);
    showSettings(app);
}

static void back(App& app) {
    app.status.clear();
    switch (app.view) {
        case View::SignIn:
        case View::Home:
        case View::YouTube:  // (its own pages: ytInput)
        case View::Playing: break;
        case View::Settings:
            if (s_settingsPage == SettingsPage::Offline || (s_settingsPage == SettingsPage::Party && app.tab == Tab::Party)) {
                s_settingsPage = SettingsPage::Main;
                showHome(app);
                break;
            }
            if (s_settingsPage != SettingsPage::Main) {  // a page back
                s_settingsPage = s_settingsPage == SettingsPage::Browse ? (s_browseFromCategories ? SettingsPage::Categories : SettingsPage::Addons)
                               : s_settingsPage == SettingsPage::Categories ? SettingsPage::Addons
                               : s_settingsPage == SettingsPage::ThemeLoad || s_settingsPage == SettingsPage::ThemeEdit ? SettingsPage::Themes
                                                                                                                        : SettingsPage::Main;
                showSettings(app);
                if (s_settingsPage == SettingsPage::Main && !app.screen.rows.empty())
                    app.screen.cursor = std::min(s_mainSettingsCursor, app.screen.rows.size() - 1);
                break;
            }
            showHome(app);
            break;
        case View::Genres:
        case View::Items: showHome(app); break;
        case View::Episodes:
            if (app.fromBoard) showHome(app);
            else showItems(app);
            break;
        case View::Streams:
            if (app.current.id != "test") showEpisodes(app);
            else if (app.fromBoard) showHome(app);
            else showItems(app);
            break;
    }
}

// Keeps lists in step with the checker and fetches more catalog pages while
// too few playable titles have turned up.
static void refreshLists(App& app) {
    if (s_job) return;
    if (app.view == View::Home) {
        boardLoad(app);
        static bool libraryTried = false;
        if (!app.libraryLoaded && !libraryTried && !app.authKey.empty()) {
            libraryTried = true;
            loadLibrary(app);
        }
    }
    if (app.view == View::Items) {
        if (s_checker.version() != app.checkerSeen) {
            keepPicked(app);
            showItems(app);
        } else if (app.screen.ref() >= 0 && std::abs(app.screen.ref() - app.wantedFrom) >= 3) {
            wantItems(app, app.screen.ref());  // (scrolled: what's checked goes along)
        }
        // Keep the checker fed: fetch the next page when it is about to run out.
        if (app.itemsSource == ItemsSource::Catalog && app.moreAvailable && !s_bgJob) {
            auto it = app.catalogCache.find(app.listKey);
            int pages = it == app.catalogCache.end() ? 0 : it->second.pages;
            bool nearEnd = app.screen.cursor + 6 >= app.screen.rows.size();
            bool wantMore = app.settings.onlyPlayable ? app.itemsUnknown < kCheckAhead && app.itemsReady < checkAhead() && !gaveUpLooking(app)
                                                      : nearEnd;
            if (wantMore && pages < kMaxPages) loadCatalog(app, true);
        }
    } else if (app.view == View::Episodes) {
        app.checkerSeen = s_checker.version();  // the page reads the checker as it draws
        if (std::abs(app.episodeRef - app.wantedFrom) >= 6) wantEpisodes(app);
    }
}

static const char* viewName(View v) {
    switch (v) {
        case View::SignIn: return "SignIn";
        case View::Home: return "Home";
        case View::Genres: return "Genres";
        case View::Items: return "Items";
        case View::Episodes: return "Episodes";
        case View::Streams: return "Streams";
        case View::Settings: return "Settings";
        case View::Playing: return "Playing";
        case View::YouTube: return "YouTube";
    }
    return "?";
}

// ---- the log, viewable in the app (SELECT on the sources list, Settings > "View the log") ----
// The 3DS's own log (applog::recentLog: the last 400 lines in memory), newest last; lines about failures are
// red and the view opens on the last one. Up/Down pick a line (its whole text on the bottom screen), L/R a page,
// B closes. Drawn over whatever is on screen.
// Settings > About: the same view with the credits and licences in it (romfs/notices.txt, made by tools/make_notices.py),
// from the top, scrolled as a text.
struct LogView {
    bool open = false, credits = false;
    std::vector<std::string> lines;
    size_t cursor = 0;
};
static LogView s_logView;

static bool logLineBad(const std::string& l) {
    std::string t = l;
    for (char& c : t) c = (char)tolower((unsigned char)c);
    for (const char* w : {"fail", "error", "can't", "couldn't", "unsupported", "too large", "stopped", "made nothing", "no video"})
        if (t.find(w) != std::string::npos) return true;
    return false;
}

static void openLogView() {
    s_logView = LogView();
    s_logView.lines = applog::recentLog(400);
    s_logView.open = true;
    size_t n = s_logView.lines.size();
    s_logView.cursor = n ? n - 1 : 0;
    for (size_t i = n; i-- > 0;)
        if (logLineBad(s_logView.lines[i])) {
            s_logView.cursor = i;
            break;
        }
}

static void openCredits() {
    s_logView = LogView();
    s_logView.credits = true;
    s_logView.open = true;
    std::string all;
    if (FILE* f = fopen("romfs:/notices.txt", "rb")) {
        char buf[2048];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
        fclose(f);
    }
    const size_t wide = (size_t)((s_W - 12) / 5.3f);
    for (size_t at = 0; at < all.size();) {
        size_t end = all.find('\n', at);
        if (end == std::string::npos) end = all.size();
        std::string line = all.substr(at, end - at);
        at = end + 1;
        while (line.size() > wide) {
            size_t cut = line.rfind(' ', wide);
            if (cut == std::string::npos || cut < wide / 2) cut = wide;
            s_logView.lines.push_back(line.substr(0, cut));
            line.erase(0, line[cut] == ' ' ? cut + 1 : cut);
        }
        s_logView.lines.push_back(line);
    }
}

static void creditsInput(u32 down, u32 repeat) {
    LogView& v = s_logView;
    if (down & (KEY_B | KEY_SELECT)) {
        v.open = false;
        return;
    }
    const size_t page = (size_t)((s_H - 26) / 15) - 1, last = v.lines.size() > page ? v.lines.size() - page : 0;
    if (repeat & KEY_DOWN) v.cursor = std::min(last, v.cursor + 3);
    if (repeat & KEY_UP) v.cursor -= std::min(v.cursor, (size_t)3);
    if (repeat & (KEY_R | KEY_RIGHT)) v.cursor = std::min(last, v.cursor + page);
    if (repeat & (KEY_L | KEY_LEFT)) v.cursor -= std::min(v.cursor, page);
}

static void drawCredits() {
    const LogView& v = s_logView;
    sceneBegin(s_top);
    C2D_DrawRectSolid(0, 0, 0.93f, s_W, s_H, kBg);
    C2D_DrawRectSolid(0, 0, 0.94f, s_W, 20, kBar);
    textZ("Credits and licences", 6, 3, 0.5f, kText, 0.95f);
    const float rowH = 15, top = 24;
    const int rows = (int)((s_H - top - 2) / rowH);
    for (int i = 0; i < rows && v.cursor + i < v.lines.size(); ++i)
        textZ(v.lines[v.cursor + i], 6, top + i * rowH, 0.38f, kText, 0.96f);

    sceneBegin(s_bottom);
    C2D_DrawRectSolid(0, 0, 0.93f, s_W, s_H, kBg);
    hintFit("Up/Down scroll  [L]/[R] page  [B] close", 6, s_H - 18, 0.4f, kDim, 0.96f);
    textZ(APP_NAME, 6, 8, 0.7f, kText, 0.96f);
    float y = 32;
    for (const std::string& l : wrapLines("Plays videos with FFmpeg (ffmpeg.org), under the LGPL 2.1. Contains data from IntroDB. "
                                          "Not affiliated with Stremio, Google or Nintendo.", s_W - 12, 0.45f)) {
        textZ(l, 6, y, 0.45f, kDim, 0.96f);
        y += 14;
    }
    if (!v.lines.empty())
        textZ("Line " + std::to_string(v.cursor + 1) + " of " + std::to_string(v.lines.size()), 6, y + 8, 0.38f, kDim, 0.96f);
}

static void logViewInput(u32 down, u32 repeat) {
    if (s_logView.credits) return creditsInput(down, repeat);
    LogView& v = s_logView;
    size_t n = v.lines.size();
    if (down & (KEY_B | KEY_SELECT)) {
        v.open = false;
        return;
    }
    if (!n) return;
    const size_t page = portrait() ? 20 : 12;
    if ((repeat & KEY_DOWN) && v.cursor + 1 < n) ++v.cursor;
    if ((repeat & KEY_UP) && v.cursor > 0) --v.cursor;
    if (repeat & KEY_R) v.cursor = std::min(n - 1, v.cursor + page);
    if (repeat & KEY_L) v.cursor = v.cursor > page ? v.cursor - page : 0;
    if (down & KEY_X) {  // jump to the failure before this one
        for (size_t i = v.cursor; i-- > 0;)
            if (logLineBad(v.lines[i])) {
                v.cursor = i;
                break;
            }
    }
}

static void drawLogView() {
    if (s_logView.credits) return drawCredits();
    LogView& v = s_logView;
    sceneBegin(s_top);
    C2D_DrawRectSolid(0, 0, 0.93f, s_W, s_H, kBg);
    C2D_DrawRectSolid(0, 0, 0.94f, s_W, 20, kBar);
    textZ("Log (newest last)", 6, 3, 0.5f, kText, 0.95f);
    const float rowH = 15, top = 24;
    const int rows = (int)((s_H - top - 2) / rowH);
    const size_t n = v.lines.size();
    size_t first = v.cursor >= (size_t)rows / 2 ? v.cursor - rows / 2 : 0;
    if (n > (size_t)rows && first + rows > n) first = n - rows;
    const size_t chars = (size_t)((s_W - 12) / 5.3f);
    for (int i = 0; i < rows && first + i < n; ++i) {
        size_t idx = first + i;
        float y = top + i * rowH;
        if (idx == v.cursor) fx::roundRect(3, y - 1, 0.95f, s_W - 6, rowH, 4, kSel);
        // the line without its number and seconds ("   12   34.5 "): the time goes on the bottom screen
        std::string l = v.lines[idx];
        size_t p = l.find_first_not_of(' ');
        p = l.find(' ', p == std::string::npos ? 0 : p);
        p = l.find_first_not_of(' ', p == std::string::npos ? l.size() : p);
        p = l.find(' ', p == std::string::npos ? l.size() : p);
        std::string body = p == std::string::npos ? l : l.substr(p + 1);
        textZ(clip(body, chars), 6, y, 0.38f, logLineBad(l) ? C2D_Color32(0xFF, 0x90, 0x90, 0xFF) : kText, 0.96f);
    }
    if (!n) textZ("(nothing logged yet)", 6, top, 0.45f, kDim, 0.96f);

    sceneBegin(s_bottom);
    C2D_DrawRectSolid(0, 0, 0.93f, s_W, s_H, kBg);
    float hy = hintFit("Up/Down line  [L]/[R] page  [X] previous failure  [B] close", 6, s_H - 18, 0.4f, kDim, 0.96f);
    if (v.cursor < n) {
        const std::string& l = v.lines[v.cursor];
        textZ("Line " + std::to_string(v.cursor + 1) + " of " + std::to_string(n) + "  (seconds since the app started)", 6, 6,
              0.38f, kDim, 0.96f);
        C2D_Text t;  // the whole line, wrapped
        std::vector<std::string> wl = wrapLines(l, s_W - 12, 0.45f);
        float y = 24;
        for (const std::string& w : wl) {
            if (y > hy - 16) break;
            textZ(w, 6, y, 0.45f, logLineBad(l) ? C2D_Color32(0xFF, 0x90, 0x90, 0xFF) : kText, 0.96f);
            y += 14;
        }
        (void)t;
    }
}

// Layout sizes for the orientation (lists, grids, the page, the Board).
static void relayout() {
    const bool p = portrait();
    kRowsVisible = p ? 18 : 12;
    kGridCols = p ? (pageOnBottom() ? 4 : 2) : 3;  // (turned: 2 on each screen)
    kGridRows = p ? 2 : 3;
    kCellW = p && pageOnBottom() ? 120 : 96;  // (turned: 2 cells fill each screen, none across the gap)
    kGridX = p ? (pageOnBottom() ? 0 : (240 - 2 * kCellW) / 2) : 56;
    kPageVisible = p ? 400 - kTabBarH - 4 : 480 - 4;  // (turned: the bottom screen is beside the top one)
    kBoardX = p ? 8 : 44;
    kBannerW = p ? 224 : 350;
    kBannerH = p ? 230 : 240;
    setPosterSize(s_posterSizeNow);  // (the Board's columns that fit)
    s_page.scroll = s_page.target = 0;
    s_page.lastSel.clear();
}

// The motion sensor's latest reading and the turn it suggests (Automatic orientation). Only the app's runtime
// turn changes: the setting stays "Automatic".
static int s_accelX = 0, s_accelY = 0, s_accelZ = 0;
// The sensor's axes: x across the console (left/right), z along the bottom screen (towards the hinge or away),
// y through the bottom screen. Which way is up is gravity's direction in the x-z plane: the console's tilt back
// or forward (y) doesn't matter, so upright counts as much as tilted back (it used to need y: upright failed).
static const int kAccelSide = 1;  // which way x points (flip if Automatic turns the wrong way on the console)
static const int kAccelUp = -1;   // which way z points when held as usual (measured on the console: -1)
static int autoTurn() {
    static int cur = 0, cand = 0;
    static u64 since = 0;
    accelVector a;
    hidAccelRead(&a);
    s_accelX = a.x, s_accelY = a.y, s_accelZ = a.z;
    const float side = (float)a.x * kAccelSide, up = (float)a.z * kAccelUp;
    const float inPlane = sqrtf(side * side + up * up), all = sqrtf(inPlane * inPlane + (float)a.y * a.y);
    int want = cur;
    if (all > 100 && inPlane > 0.35f * all) {  // (flat on a table: no clear side, the turn stays)
        // 0 as usual, 90 on its side one way (1), -90 the other (3), 180 upside down (2)
        float deg = atan2f(side, up) * 180.0f / (float)M_PI;
        auto near = [deg](float c) {
            float d = fabsf(deg - c);
            return std::min(d, 360 - d) < 38;  // within 38 of a side's middle (the gaps between: the turn stays)
        };
        if (near(0)) want = 0;
        else if (near(90)) want = 1;
        else if (near(-90)) want = 3;
        else if (near(180)) want = 2;
    }
    u64 now = osGetTime();
    if (want != cand) cand = want, since = now;
    if (cand != cur && now - since > 600) cur = cand;  // steady for 0.6 s: no flicker
    return cur;
}

static void updateTurn(App& app) {
    static bool accelOn = false;
    const int setting = app.settings.uiTurn;
    if (setting == 3 && !accelOn) accelOn = R_SUCCEEDED(HIDUSER_EnableAccelerometer());
    if (setting != 3 && accelOn) HIDUSER_DisableAccelerometer(), accelOn = false;
    int want = setting == 1 ? 1 : setting == 2 ? 3 : setting == 3 ? autoTurn() : setting == 4 ? 2 : 0;
    if (kb_active()) want = s_rot;  // (not while typing)
    if (want == s_rot) return;
    s_rot = want;
    relayout();
    applog::setTouchTurn(s_rot);
}

// What the app keeps by itself, for the log's memory lines.
static std::string keptLine(App& app) {
    int titles, lists;
    unsigned kb;
    s_checker.kept(titles, lists, kb);
    size_t inLists = 0;
    for (const auto& kv : app.catalogCache) inLists += kv.second.items.size();
    char t[200];
    snprintf(t, sizeof t, "kept: %d titles' answers, %d source lists (%u KB); %d catalog lists (%d titles), %d in the list shown",
             titles, lists, kb, (int)app.catalogCache.size(), (int)inLists, (int)app.items.size());
    return t;
}

// ---- intro and menu sounds ----

static const float kIntroSecs = 2.0f, kIntroFade = 0.4f;
static bool s_introSkipped = false;

static C2D_SpriteSheet s_introSheet = nullptr;

// The intro is the logo picture, whole (brand/<brand>/gfx/intro_logo.png, 360x240, its glow faded to black at the
// edges so it sits on the black screen without a box). It fades up out of black while slowly settling in size around
// its centre; its light then flares once (the picture added over itself, a touch larger: a bloom) as
// a soft ring goes out from its centre; it keeps drifting gently closer and fades back to black before the menus.
static void drawIntro(float t) {
    targetClear(s_top, C2D_Color32(0, 0, 0, 255));  // the picture's own black
    sceneBegin(s_top, true);  // (the intro stays unturned)
    if (s_introSheet) {
        // where the picture sits; the icon's centre in it (STREDS: tools/cia/make_intro_logo.py, ICON_CY)
        const float x0 = 20, cx = 180.0f, cy = 88.0f;
        C2D_Image logo = C2D_SpriteSheetGetImage(s_introSheet, 0);
        auto clamp01 = [](float v) { return v < 0 ? 0.0f : v > 1 ? 1.0f : v; };
        auto smooth = [&](float v) { v = clamp01(v); return v * v * (3 - 2 * v); };
        float in = fx::easeOutCubic(clamp01(t / 0.7f));
        float out = 1 - smooth((t - (kIntroSecs - 0.35f)) / 0.35f);
        float sc = 0.94f + 0.06f * fx::easeOutCubic(clamp01(t / 1.1f)) + 0.02f * clamp01((t - 1.1f) / 0.9f);
        auto draw = [&](float scale, float alpha, float z) {
            if (alpha <= 0.004f) return;
            C2D_ImageTint tint;
            C2D_AlphaImageTint(&tint, alpha);
            C2D_DrawImageAt(logo, x0 + cx * (1 - scale), cy * (1 - scale), z, &tint, scale, scale);
        };
        draw(sc, in * out, 0.3f);
        // light adds from here: the flare and the ring brighten the picture, never darken it
        C2D_Flush();
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE);
        C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_COLOR);
        float f = (t - 0.45f) / 0.9f;  // the flare: up quickly, down slowly
        float flare = f <= 0 || f >= 1 ? 0 : (f < 0.25f ? smooth(f / 0.25f) : 1 - smooth((f - 0.25f) / 0.75f));
        draw(sc * 1.012f, 0.45f * flare * out, 0.31f);
        draw(sc * 1.03f, 0.18f * flare * out, 0.32f);
        if (t > 0.5f && t < 1.6f) {  // one soft ring going out from the diamond
            float p = (t - 0.5f) / 1.1f;
            float r = 36 + 150 * fx::easeOutCubic(p);
            int a = (int)(34 * (1 - p) * (1 - p) * out);
            C2D_DrawCircleSolid(x0 + cx, cy, 0.33f, r, fx::alpha(kGlow, a / 2));
            C2D_DrawCircleSolid(x0 + cx, cy, 0.34f, r * 0.8f, fx::alpha(kGlow, a));
        }
        C2D_Flush();
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA,
                       GPU_ONE_MINUS_SRC_ALPHA);
        C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
    }

    targetClear(s_bottom, kBg);
    sceneBegin(s_bottom, true);
    if (t > 0.6f) fx::spinner(160, 120, 12, 0.5f, kText);
}

// The intro video (romfs:/intro.moflex, the Blender intro, both eyes as a 3D moflex): played by the player at
// start-up, in 3D with the slider up; any button or touch skips it, then the menus fade in. Missing or unplayable
// (or HOME pressed while it plays): the picture intro above, or straight on to the menus. Its sound is always at
// 100%: no app setting (Volume, Menu sounds) changes it; only the console's own volume slider does.
static const char* const kIntroVideo = "romfs:/intro.moflex";
static bool s_introVideo = false;  // it is playing
static float s_introVideoAt = 0;   // when it was opened

static bool openIntroVideo() {
    if (FILE* f = fopen(kIntroVideo, "rb")) fclose(f);
    else return false;
    std::string err;
    s_player.setVolume(1.0f);  // (set before too: the sound starts with the player's last volume)
    s_player.prepareOpen();
    if (!s_player.open(kIntroVideo, 0, false, err, "", true, true)) {  // (whole: its dark edges aren't bars)
        applog::log("intro video: %s", err.c_str());
        s_player.close();
        return false;
    }
    s_player.setVolume(1.0f);
    s_introVideoAt = fx::now();
    return true;
}

static void closeIntroVideo() {
    s_player.close();
    s_player.setEye(0);
    s_introVideo = false;
}

static void drawIntroVideo(bool stereo) {
    s_player.update();
    for (int eye = 0; eye < (stereo ? 2 : 1); ++eye) {
        C3D_RenderTarget* t = eye ? s_topRight : s_top;
        targetClear(t, C2D_Color32(0, 0, 0, 255));
        sceneBegin(t, true);  // (the intro stays unturned)
        s_player.setEye(eye);
        s_player.draw(0, 0, 400, 240, PictureMode::Fit);
    }
    s_player.setEye(0);
    targetClear(s_bottom, C2D_Color32(0, 0, 0, 255));
    sceneBegin(s_bottom, true);
}

// What the user sees changing, to pick a sound.
struct UiMark {
    View view;
    Tab tab;
    size_t cursor, boardRow, col, ddCursor, optCursor;
    int chip;
    bool dropdown, job, options;
};

static UiMark uiMark(const App& app) {
    UiMark m;
    m.view = app.view;
    m.tab = app.tab;
    m.cursor = app.screen.cursor;
    m.boardRow = app.boardRow;
    m.col = app.boardRow < app.board.size() ? app.board[app.boardRow].col : 0;
    m.ddCursor = app.dropdown.cursor;
    m.optCursor = app.optionsCursor;
    m.chip = app.chip;
    m.dropdown = app.dropdown.open;
    m.job = s_job != nullptr;
    m.options = app.optionsOpen;
    return m;
}

static void uiSound(const App& app, const UiMark& b, u32 input) {
    if (!input) return;  // only what the user did, not lists loading
    UiMark n = uiMark(app);
    if (n.view == View::Playing && b.view == View::Playing && !n.options && !b.options) return;
    bool backKey = input & KEY_B;
    if (n.tab != b.tab) sound::play(sound::Fx::Select);  // every tab switch: the same sound
    else if (n.view != b.view) sound::play(backKey ? sound::Fx::Back : sound::Fx::Select);
    else if (n.dropdown != b.dropdown || n.options != b.options)
        sound::play(n.dropdown || n.options ? sound::Fx::Select : backKey ? sound::Fx::Back : sound::Fx::Select);
    else if (n.job && !b.job) sound::play(sound::Fx::Select);
    else if (n.cursor != b.cursor || n.boardRow != b.boardRow || n.col != b.col || n.ddCursor != b.ddCursor ||
             n.optCursor != b.optCursor || n.chip != b.chip)
        sound::play(sound::Fx::Move);
}

// HOME Menu and sleep. aptMainLoop calls this on the main thread before it gives the GPU away (citro3d's own hook
// handles the drawing, libctru's DSP hook the sound's sleep): a playing video is paused (it stays paused on return,
// as the user left it to look at something else) and its playback thread parked, so nothing feeds the decoder, Y2R
// or the DSP while the HOME Menu has the console.
static aptHookCookie s_aptHook;
static volatile bool s_lcdBack = false;
static volatile bool s_closedFromHome = false;  // closed with X in the HOME Menu (APTHOOK_ONEXIT while away)  // back from the HOME Menu / sleep: the bottom backlight to set again
static void onApt(APT_HookType hook, void*) {
    static bool away = false;
    switch (hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP: {
            if (away) break;  // (asleep while in the HOME Menu)
            away = true;
            threads::setAway(true);  // the background loops park (threads.h)
            // The cause of the HOME freeze (only leaving out gsp::Lcd fixed it): the HOME Menu hangs while the app
            // holds its gsp::Lcd session. The console's own brightness back, the session closed; reopened and the
            // setting re-applied on return.
            {
                applyBrightness(0);
                gspLcdExit();
            }
            const bool open = s_player.isOpen();
            const bool wasPlaying = open && !s_player.paused();
            if (wasPlaying) s_player.togglePause();
            const bool parked = s_player.holdAndWait(1500);
            applog::log("apt: %s%s%s", hook == APTHOOK_ONSLEEP ? "going to sleep" : "to the HOME Menu",
                        wasPlaying ? ", video paused" : open ? " (video already paused)" : "",
                        parked ? "" : ", but the playback thread didn't stop in 1.5 s");
            applog::step(hook == APTHOOK_ONSLEEP ? "asleep (lid closed)" : "in the HOME Menu (suspended)");
            applog::flushNow();
            break;
        }
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            if (!away) break;
            away = false;
            threads::setAway(false);
            gspLcdInit(), s_lcdBack = true;  // (the main loop applies the brightness setting again)
            s_player.release();
            applog::log("apt: back (%s)", hook == APTHOOK_ONWAKEUP ? "woke up" : "from the HOME Menu");
            applog::step("back from the HOME Menu / sleep");
            break;
        case APTHOOK_ONEXIT:  // closed from the HOME Menu: the loops must run to their ends
            s_closedFromHome = away;
            threads::setAway(false);
            s_player.release();
            break;
        default:
            break;
    }
}

// Quitting that takes this long is stuck: the process ends itself. A thread waiting in srv: for a service that never
// comes also blocks libctru's aptExit (each APT command asks srv: first, on the same session), so no tidy exit gets
// through then: a black screen for good (START > Exit). The settings are saved long before this.
static void quitFailsafe(void*) {
    svcSleepThread(20000000000LL);
    applog::log("quitting: stuck for 20 s - ending the process");
    GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    svcSleepThread(1500000000LL);  // (the log's thread writes it, if it still runs)
    svcExitProcess();
}

extern "C" void __appExit(void);  // libctru's: closes the SD card, the buttons, APT (back to the HOME Menu)

int main() {
    memwatch::checkGiven();  // (before anything else, a log line too: it may start the app again)
    {
        u64 s = osGetTime() / 1000 % 86400;  // (console clock: to compare with when it was started)
        applog::log("main: begin at %02d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
    }
    osSetSpeedupEnable(true);
    gfxInitDefault();
    memwatch::start();
    romfsInit();
    {
        APT_SetAppCpuTimeLimit(30);
        threads::init();
    }  // the cores FFmpeg's decoding threads may use
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(8192);  // round shapes and glows are many small triangles
    C2D_Prepare();
    aptHook(&s_aptHook, onApt, nullptr);  // (after C3D_Init: citro3d's hook first)
    s_top = makeScreen(GFX_TOP, GFX_LEFT);
    s_topRight = makeScreen(GFX_TOP, GFX_RIGHT);
    s_bottom = makeScreen(GFX_BOTTOM, GFX_LEFT);
    s_buf = C2D_TextBufNew(8192);
    s_introSheet = C2D_SpriteSheetLoadFromMem(intro_t3x, intro_t3x_size);
    if (s_introSheet) C3D_TexSetFilter(C2D_SpriteSheetGetImage(s_introSheet, 0).tex, GPU_LINEAR, GPU_LINEAR);  // smooth zoom
    s_reactSheet = C2D_SpriteSheetLoadFromMem(reactions_t3x, reactions_t3x_size);
    if (s_reactSheet) C3D_TexSetFilter(C2D_SpriteSheetGetImage(s_reactSheet, 0).tex, GPU_LINEAR, GPU_LINEAR);
    icons::init();
    {
        gspLcdInit();
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);  // (a run that ended badly may have left it off)
    }
    Player::initAudio();
    sound::init();
    snd_init();  // the keyboard's clicks (DSP channels 2-5)
    kb_init();

    App app;
    app.settings = storage::loadSettings();
    setShowAdult(app.settings.showAdult);
    {
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        s_hwPossible = n3ds;  // Old 3DS: software decoding only (the row is hidden; the setting itself is left alone)
    }
    sound::setEnabled(app.settings.uiSounds);
    s_fontScale = kFontScales[app.settings.fontSize];
    setPosterSize(app.settings.posterSize);
    head::init();
    float introStart = fx::now();
    bool introSound = false;
    // (each start-up step timed: once, start-up took 90 s on a slow SD card)
    u64 stepAt = osGetTime();
    auto stepDone = [&](const char* what) {
        u64 now = osGetTime();
        if (now - stepAt > 300) applog::log("start-up: %s took %llu ms", what, now - stepAt);
        stepAt = now;
    };
    showSignIn(app);
    stepDone("sign-in screen");
    bool net = http::init();
    stepDone("network");
    offline::start(net);  // (the Offline tab works without a network; downloading needs one)
    if (!net) {
        app.status = "Network init failed. Is Wi-Fi on? Downloaded videos still play.";
        app.tab = Tab::Offline;
        s_settingsPage = SettingsPage::Offline;
        showSettings(app);
    } else {
        s_posters.start();
        stepDone("posters");
        storage::cachePruneStart(30LL * 24 * 3600);
        stepDone("cache clean-up");
        s_checker.start(4);
        stepDone("source checker");
        pchelper::start();
        stepDone("PC helper search");
        app.authKey = storage::loadAuthKey();
        if (!app.authKey.empty()) loadAddons(app);
        stepDone("addons");
    }
    if (!Player::audioAvailable() && app.status.empty())
        app.status = "No sound: dump your DSP firmware (dspfirm.cdc) with DSP1 to enable audio.";

    if (net) applog::start(false);  // (just the freeze watchman)

    s_introVideo = openIntroVideo();
    if (s_introVideo) introStart = fx::now();

    std::string loggedStatus;
    View loggedView = app.view;
    u64 uiBusy = 0, uiLogAt = 0;
    int uiFrames = 0, uiLines = 0;
    bool tellShort = memwatch::shortGiven();
    while (aptMainLoop()) {
        applog::parkIfEnding();
        const u64 uiT0 = svcGetSystemTick();
        s_uiWaitTicks = 0;
        s_bottomDrawn = true;
        hidScanInput();
        updateTurn(app);  // the screens turned (setting, or the motion sensor): directions and touches follow
        const bool turnIn = !kb_active();  // (the keyboard stays unturned)
        applog::setTouchTurn(turnIn ? s_rot : 0);
        u32 down = turnIn ? turnKeys(hidKeysDown()) : hidKeysDown();
        u32 held = turnIn ? turnKeys(hidKeysHeld()) : hidKeysHeld();
        u32 repeat = turnIn ? turnKeys(hidKeysDownRepeat()) : hidKeysDownRepeat();
        applog::step("input");
        if (!kb_active()) dpadRepeat(down, held, repeat);  // (faster the longer it's held)
        if (s_calTool.open) {  // Settings > Navigation > Calibrate the sticks: it takes every button
            calInput(app, down);
            down = held = repeat = 0;
            s_cursorOn = false;
        }
        if (app.locked && app.view == View::Playing && !s_bgPlay)
            s_cursorOn = s_cursorPress = false;  // controls locked: no cursor (its sticks reach the player: "locked")
        else
            cursorInput(app, down, held, repeat);  // (Settings > Navigation: the sticks; A as a tap under the cursor)
        // Intro: buttons wait (A / B / START skip it) while sign-in and addons load.
        float introT = fx::now() - introStart;
        if (s_introVideo) {  // the intro video: to its end, or skipped (it ends in black: the menus fade in after it)
            bool done = s_player.ended() || s_player.paused() || fx::now() - s_introVideoAt > 20;
            if ((down & (KEY_A | KEY_B | KEY_START)) && fx::now() - s_introVideoAt > 0.3f) done = true;
            if (done) {
                closeIntroVideo();
                introStart = fx::now() - kIntroSecs;
            } else {
                introStart = fx::now();
            }
            down = held = repeat = 0;
        } else if (introT < kIntroSecs) {
            if (!introSound) {
                sound::play(sound::Fx::Intro);
                introSound = true;
            }
            if ((down & (KEY_A | KEY_B | KEY_START)) && introT > 0.3f) {
                introT = kIntroSecs;
                s_introSkipped = true;
            }
            down = held = repeat = 0;
        }
        // The search keyboard takes every button and touch while it is open (B on an empty text closes it).
        {  // a tap that opened the keyboard (Write, a row): ignored until the finger lifts, not a key press
            static bool wasOpen = false, waitLift = false;
            if (kb_active() && !wasOpen && (held & KEY_TOUCH)) waitLift = true;
            if (!(held & KEY_TOUCH)) waitLift = false;
            if (waitLift) down &= ~KEY_TOUCH, held &= ~KEY_TOUCH;
            wasOpen = kb_active();
        }
        if (kb_active()) {
            if ((down & KEY_B) && !kb_text()[0]) {
                kb_cancel();
                down = held = 0;
            }
            touchPosition tp = {0, 0};
            applog::readTouch(tp);
            kb_input(&down, &held, &tp);
            repeat = 0;
        }
        {
            char q[160];
            if (kb_result(q, sizeof q) == 1) {
                if (q[0] || !app.searchTypes.empty() || !app.searchCats.empty() || !app.searchGenres.empty())
                    runSearch(app, q);  // an empty name with picks: browse them
                else if (!app.searchQuery.empty()) {  // emptied, nothing picked: back to the empty page
                    if (s_search) s_search->cancel = true, s_oldSearches.push_back(s_search), s_search = nullptr;
                    app.searchQuery.clear();
                    app.searchAll.clear(), app.searchItems.clear(), app.searchNote.clear(), app.searchLoading = false;
                    showSearch(app);
                }
            }
            if (kb_result_for(kYtKeyboard, q, sizeof q) == 1 && q[0]) ytSearch(app, q);
        }
        if (s_ddTyping) {  // a dropdown's search bar: the list narrows as it's typed
            char q[160];
            const int r = kb_result_for(kDropKeyboard, q, sizeof q);
            if (app.dropdown.open) ddSetFilter(app.dropdown, r == 1 ? std::string(q) : kb_active() ? std::string(kb_text()) : app.dropdown.filter);
            if (r != 0 || !kb_active()) s_ddTyping = false;
        }
        {
            char q[320];
            if (kb_result_for(kYtCommentKeyboard, q, sizeof q) == 1 && q[0]) ytPostComment(app, q);
            if (kb_result_for(kYtPlaylistKeyboard, q, sizeof q) == 1 && q[0]) ytCreatePlaylist(app, q);
        }
        {
            static char q[1024];
            const int r = kb_result_for(kAskKeyboard, q, sizeof q);
            if (r != 0) {
                auto done = std::move(s_askDone);
                s_askDone = nullptr;
                if (r == 1 && done) done(app, q);
            }
        }
        ytPollSignIn(app);
        UiMark before = uiMark(app);
        applog::step("jobs finishing");
        pollJobs();
        ask240Tick(app);
        stepDownIfSlow(app);
        if (s_helperRetryPending && !s_job && s_canceled.empty()) {  // (an AV1 / HEVC video through the helper; a new YouTube resolution)
            s_helperRetryPending = false;
            s_restarting = true;
            startPlayback(app, s_helperRetry);
            s_restarting = false;
        }
        pollSearch(app);
        applog::step("input handling");
        if (tellShort && app.status.empty() && s_startedUp && app.view == View::Home) {  // (once, after the start's own)
            tellShort = false;
            app.status = "The 3DS couldn't give the app all its memory: videos play up to 360p. Close the app and open it again.";
        }
        if (app.status != loggedStatus || app.view != loggedView) {
            if (app.view != loggedView) applog::log("view: %s", viewName(app.view));
            if (app.status != loggedStatus && !app.status.empty()) applog::log("status: %s", app.status.c_str());
            loggedStatus = app.status;
            loggedView = app.view;
        }

        bgInput(app, down, held, repeat);  // (browsing while a video plays: START, its bar)
        if (!s_startedUp && !s_introVideo && (s_introSkipped || fx::now() - introStart >= kIntroSecs) && !s_job)
            s_startedUp = true;  // (the intro over and the first loading done)
        if ((down & KEY_START) && !s_startedUp) down &= ~KEY_START;  // (still starting up: START closes nothing)
        if (s_exitAsk) {
            if (exitAskInput(down)) break;
        } else if (s_logView.open) {
            logViewInput(down, repeat);  // (over everything; B closes it)
        } else if (s_pick.open) {
            colorPickInput(app, down, held, repeat);  // Settings > Themes > Edit: the colour picker
        } else if (s_partyAwaitHost && !s_job && party::role() == party::Role::Guest) {
            awaitHostInput(app, down);  // a party guest waiting for the host's pick (its stream starts by itself)
        } else if (s_sendAsk.open && !s_job) {
            sendAskInput(app, down, repeat);  // a party host's pick: to everyone, the queue, or only itself
        } else if (app.view == View::Streams && (down & KEY_SELECT) && !s_job) {
            openLogView();  // the log, e.g. after a source failed
        } else if (s_job && s_job->seekJob && app.view == View::Playing && !(down & (KEY_B | KEY_START))) {
            seekWhileLoading(app, down, held, repeat);  // (a helper stream's jump loading: more jumps)
        } else if (s_job) {
            // Waiting on the network: only B (cancel) and START (quit) work (a Short loading: skips too).
            if (app.view == View::Playing && s_shortSwitching && !(down & (KEY_B | KEY_START))) shortsLoadingInput(app, down, held);
            if (down & KEY_START) { s_exitAsk = true; down = held = repeat = 0; }  // (asks first)
            if (down & KEY_B) {
                cancelJob();
                app.status = "Canceled.";
                if (s_shortSwitching) shortsLeave(app);  // a Short starting: back to their list
            }
        } else if (app.view == View::Playing && s_shortSwitching && s_shortSkipPending) {
            if (down & KEY_B) {
                s_shortSkipPending = false;
                shortsLeave(app);
            } else {
                shortsLoadingInput(app, down, held);
                if (s_canceled.empty() && !s_yt.empty() && !s_slide.drag)  // the canceled load is done with the player
                    shortsStartAt(app, s_yt.back(), s_yt.back().cursor, s_shortDir);
            }
        } else if (app.view == View::Playing && s_shortSwitching) {
            shortsSwitchDone(app);  // the next Short's start finished (or failed: the one after it)
        } else if (app.view == View::Playing) {
            if (!app.locked) {  // START: a tap pauses as before; held half a second: the app, the video playing on
                // (controls locked: START goes to the player as is, which says they are locked)
                static u64 at = 0;
                static bool fired = false;
                if (down & KEY_START) at = osGetTime(), fired = false;
                bool tap = false;
                if (at && (held & KEY_START) && !fired && osGetTime() - at > 500) {
                    fired = true;
                    at = 0;
                    bgEnter(app);
                }
                if (at && !(held & KEY_START)) tap = !fired, at = 0;
                down &= ~KEY_START;
                if (tap) down |= KEY_START;
            }
            if (s_ask240.open) ask240Input(app, down, held, repeat);
            if (app.view == View::Playing) handlePlayerInput(app, down, held, repeat);
            if (app.view == View::Playing) skipTick(app);  // (intro / credits times, YouTube's next video)
            if (down | held) s_bottomBusyUntil = osGetTime() + 600;  // answers at once while pressed
            double liveTarget;
            if (app.view == View::Playing && s_player.hwRejected() && !s_job) {
                const double at = std::max(0.0, s_player.position());
                if (retryThroughHelper(app, at, "The hardware decoder turned this video down")) {
                    // the PC helper converts it into something the hardware decoder takes (better than software)
                    s_player.close();
                    pchelper::setActive("");
                    app.view = View::Streams;
                    showStreams(app);
                } else {
                    s_softwareOnly = true;  // (no helper: software decoding for this video; the setting stays)
                    reopenAt(app, at, "Switching to software decoding");
                }
            } else if (app.view == View::Playing && s_player.isLive() && s_player.takeLiveSeek(liveTarget)) restartLive(app, liveTarget);
            else if (app.view == View::Playing) {
                if (s_player.ended() && s_playingYoutube && s_ytShorts && s_player.error().empty()) {
                    s_player.seek(0);  // a Short ended: it plays again (as on the phone) until you go on
                } else if (s_player.ended()) {
                    std::string e = s_player.error();
                    if (!e.empty()) applog::log("playback stopped: %s | %s", e.c_str(), s_lastStream.label.c_str());
                    // A PC helper stream that broke off mid-video (log: "A libcurl function was given a bad
                    // argument" 1.5 h into a 3 h video): it starts again from the spot, quietly, 3 times in 2
                    // minutes at most, before playback stops.
                    static u64 dropAt[3] = {0, 0, 0};
                    const double at = std::max(0.0, s_player.position()), len = s_player.duration();
                    const bool netDrop = e.compare(0, 8, "network:") == 0 && s_player.isLive() && !app.helperId.empty() &&
                                         at > 1 && (len <= 0 || at < len - 5);
                    if (netDrop && s_job) {
                        // (a jump or a restart loading, or another wait: tried again once it's over)
                    } else if (netDrop && osGetTime() - dropAt[0] > 120000) {
                        dropAt[0] = dropAt[1], dropAt[1] = dropAt[2], dropAt[2] = osGetTime();
                        applog::log("player: the helper stream broke off at %.1f s: starting again from there", at);
                        restartLive(app, at);
                    } else if (!e.empty() && cantDecodeHere(e) &&
                        retryThroughHelper(app, std::max(0.0, s_player.position()), "The 3DS can't decode this video")) {
                        s_player.close();  // (through the helper from here: the sources list shows meanwhile)
                        pchelper::setActive("");
                        app.view = View::Streams;
                        showStreams(app);
                    } else {
                        stopPlayback(app, e.empty() ? "Finished." : "Playback stopped: " + e);
                    }
                } else if (osGetTime() - app.lastSave > 10000) {
                    saveProgress(app, false);
                    app.lastSave = osGetTime();
                }
            }
        } else if (app.view == View::Episodes) {
            if (down & KEY_START) { s_exitAsk = true; down = held = repeat = 0; }  // (asks first)
            titleInput(app, down, repeat, held);
        } else if (app.view == View::YouTube) {
            if (down & KEY_START) { s_exitAsk = true; down = held = repeat = 0; }  // (asks first)
            if (ytStick(app)) {  // the sticks scroll the page smoothly (the D-pad steps)
                const u32 sticks = KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CSTICK_UP | KEY_CSTICK_DOWN;
                down &= ~sticks, repeat &= ~sticks;
            }
            ytTouch(app, down, held);
            if (!uiInput(app, down, repeat)) ytInput(app, down, repeat);
            ytTick(app);
            ytShortTitles(app);
        } else {
            Screen& s = app.screen;
            size_t n = s.rows.size();
            if (down & KEY_START) { s_exitAsk = true; down = held = repeat = 0; }  // (asks first)
            if ((down & KEY_TOUCH) && app.view == View::Items && app.tab == Tab::Search && app.searchItems.empty() &&
                !app.searchLoading) {
                openSearchKeyboard();  // nothing found yet: a tap anywhere types
                down &= ~KEY_TOUCH;
            }
            if (bottomListTouch(app, down, held)) down &= ~KEY_TOUCH;
            else if (pageInput(app, down, held)) down &= ~KEY_TOUCH;
            if (s_page.key.size() && (app.view == View::Home || (tabView(app) && s.grid)) && !app.dropdown.open) {
                // the Circle Pad scrolls (pageInput), it doesn't step the highlight
                down &= ~(KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT);
                repeat &= ~(KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT);
                const u32 bring = KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT | KEY_A;
                if (s_selHidden && ((down | repeat) & bring)) {  // the highlight comes back on a title in view
                    revealSelection(app);
                    down &= ~bring;
                    repeat &= ~bring;
                }
            }
            bool handled = uiInput(app, down, repeat);
            if (handled) {
            } else if (n && s.grid) {
                const size_t cols = kGridCols, page = kGridCols * kGridRows;
                if (repeat & KEY_DRIGHT) s.cursor = std::min(n - 1, s.cursor + 1);
                if (repeat & KEY_DLEFT) s.cursor = s.cursor > 0 ? s.cursor - 1 : 0;
                if (repeat & KEY_DDOWN) s.cursor = s.cursor + cols < n ? s.cursor + cols : (s.cursor / cols + 1) * cols < n ? n - 1 : s.cursor;
                if (repeat & KEY_DUP) s.cursor = s.cursor >= cols ? s.cursor - cols : s.cursor;
                if (repeat & KEY_R) s.cursor = std::min(n - 1, s.cursor + page);
                if (repeat & KEY_L) s.cursor = s.cursor >= page ? s.cursor - page : 0;
                if (repeat & KEY_CPAD_DOWN) s.cursor = std::min(n - 1, s.cursor + cols);
                if (repeat & KEY_CPAD_UP) s.cursor = s.cursor >= cols ? s.cursor - cols : s.cursor;
            } else if (n) {
                if (repeat & KEY_DOWN) s.cursor = (s.cursor + 1) % n;
                if (repeat & KEY_UP) s.cursor = (s.cursor + n - 1) % n;
                if (repeat & KEY_R) s.cursor = std::min(n - 1, s.cursor + kRowsVisible);
                if (repeat & KEY_L) s.cursor = s.cursor > (size_t)kRowsVisible ? s.cursor - kRowsVisible : 0;
            }
            if (handled) {
            } else if (app.view == View::Settings && s_settingsPage == SettingsPage::Offline && (down & KEY_X)) offlineInput(app, down);
            else if (app.view == View::Settings && (down & (KEY_A | KEY_DLEFT | KEY_DRIGHT))) settingsInput(app, down);
            else if (down & KEY_A) activate(app);
            else if (down & KEY_B) back(app);
            else if (down & KEY_Y) {
                if (app.view == View::Streams && s.ref() >= 0 && s.ref() < (int)app.streams.accepted.size()) {
                    downloadForOffline(app, app.streams.accepted[s.ref()]);
                } else if (app.view == View::Home && n) {
                    auto row = app.homeRows[s.ref()];
                    if (row.first == HomeRow::Catalog && !app.catalogs[row.second].genres.empty()) {
                        app.cursorHome = s.cursor;
                        app.catalogIndex = row.second;
                        showGenres(app);
                    }
                } else if (app.view == View::Items || app.view == View::Episodes) {
                    app.settings.onlyPlayable = !app.settings.onlyPlayable;
                    storage::saveSettings(app.settings);
                    if (app.view == View::Items) {
                        if (s.ref() >= 0) app.itemRef = s.ref();
                        showItems(app);
                    } else {
                        if (s.ref() >= 0) app.episodeRef = s.ref();
                        showEpisodes(app);
                    }
                    app.status = app.settings.onlyPlayable ? "Showing only titles with playable sources." : "Showing everything (+ playable, x none).";
                }
            }
            if (app.view == View::Items || app.view == View::Episodes) {
                if (s.ref() >= 0) (app.view == View::Items ? app.itemRef : app.episodeRef) = s.ref();
            }
        }
        uiSound(app, before, down | repeat);
        // (browsing while a video plays: lists still get their checks - finding the next thing to watch is the point)
        // (Settings, Party, Offline: the list left behind isn't on screen, nothing is asked for it until it is again)
        s_checker.setPaused(app.view == View::Playing || app.view == View::Settings || app.view == View::SignIn || s_job != nullptr);
        // Offline downloads wait while a video streams (the Wi-Fi is the video's); a downloaded one needs none.
        offline::setPaused((inPlayer(app) || s_job != nullptr) && !offline::isOffline(app.playUrl) && !s_playingOffline);
        if (app.view == View::Settings && s_settingsPage == SettingsPage::Offline && offline::version() != s_offlineSeen)
            showSettings(app);
        bool helperNow = app.settings.pcHelper && pchelper::available();
        if (app.view == View::Streams && (probe::version() != app.probeSeen || helperNow != app.streamsHelper)) {
            // a link's check came back, or the PC helper came or went (its sources gray or not)
            app.cursorStreams = app.screen.cursor;
            showStreams(app);
        }
        if (app.view != View::Episodes && (app.trailerOn || app.trailerStarting)) stopTrailer(app);
        if (app.view == View::Episodes && !app.trailerTried && !app.episodesLoading && !s_bgPlay) startTrailer(app);
        if (app.trailerOn && s_player.ended()) stopTrailer(app);  // finished: back to the picture
        // "Load through the PC helper": addon data and pictures go via the helper while it's there
        pchelper::setOldFormat(app.settings.oldVideo);
        pchelper::setVideoKbps(app.settings.videoKbps);
        http::setProxy(app.settings.loadViaHelper && app.settings.pcHelper && pchelper::canProxy() ? pchelper::baseUrl() : "");
        setVideoRelay(app.settings.pcHelper && pchelper::canRelayVideo() ? pchelper::baseUrl() : "");
        applog::step("refreshing lists");
        refreshLists(app);
        // A PC helper turned up: lists can include what it converts.
        if (net && app.settings.pcHelper && !app.helperMode && pchelper::available()) {
            app.helperMode = true;
            s_checker.setAddons(app.addons.shared(), app.settings.requireKnownAudio, true);
            if (app.view == View::Settings) showSettings(app);
            else if (app.view == View::Home) app.status = "PC helper found: " + pchelper::name();
        }
        if (app.view == View::Settings && app.settings.to3d) {  // 2D-to-3D progress / test results as they come
            static std::string shown;
            pchelper::Depth dp = pchelper::depth();
            std::string now = pchelper::sbsText() + "|" + dp.testing + "|" + dp.results + "|" + std::to_string(dp.autoPick) +
                              std::to_string(dp.model) + std::to_string(dp.best);
            if (now != shown) {
                shown = now;
                showSettings(app);
            }
        }

        if (!s_introVideo && playerStill(app, down | held)) {  // (nothing new to show this refresh: an Old 3DS decodes on instead)
            applog::frameDone();
            uiBusy += svcGetSystemTick() - uiT0 - s_uiWaitTicks;
            gspWaitForVBlank();
            continue;
        }
        if (memwatch::tick()) applog::log("  %s", keptLine(app).c_str());
        applog::step("describing the screen");
        applog::step("frame begin (waits for the GPU)");
        frameBegin();
        float introNow = s_introSkipped ? kIntroSecs + kIntroFade : fx::now() - introStart;
        // Stereo 3D on the Board and the poster grids (top screen) when the 3D slider is up.
        float slider = osGet3DSliderState();
        // (turned a quarter: the 3D barrier runs the wrong way; upside down it works, with the eyes swapped below)
        bool stereo = slider > 0.02f &&
                      (s_introVideo ? s_rot == 0 : introNow >= kIntroSecs && (s_rot == 0 || s_rot == 2)) && !s_logView.open &&
                      !(s_bgPlay && s_bgShow) &&  // (browsing with the video shown: its picture, flat)
                      (s_introVideo || app.view == View::Home || (tabView(app) && app.screen.grid && !app.dropdown.open) ||
                       (app.view == View::Playing && s_player.sideBySide()));
        s_stereoNow = stereo;
        // Upside down, each eye looks through the barrier's columns meant for the other: what's drawn for the left
        // eye goes to the right one's screen and the other way round (for the frame; put back before it ends).
        static const bool kSwapEyesUpsideDown = true;  // (if depth looks inside out upside down: false)
        const bool swapEyes = stereo && s_rot == 2 && kSwapEyesUpsideDown;
        if (swapEyes) std::swap(s_top, s_topRight);
        s_want3d = pchelper::formatOverridden() ? s_shared3d : app.settings.to3d && pchelper::sbsReady();
        s_viaHelperNow = app.view == View::Playing && !app.helperId.empty() && !pchelper::formatOverridden();  // (its options offer 2D to 3D)
        s_partyGuestNow = app.view == View::Playing && party::role() == party::Role::Guest;
        s_partyHostable = app.view == View::Playing && party::role() == party::Role::None && !s_playingYoutube &&
                          !app.videoId.empty() && app.videoId != "test" && !app.current.id.empty();
        s_optApp = &app;
        s_optEpisodes = app.view == View::Playing && !s_playingYoutube && isSeries(app.current.type) && app.episodes.size() > 1 &&
                        party::role() != party::Role::Guest;
        s_optBrowse = app.view == View::Playing && !(s_playingYoutube && s_ytShorts);
        s_ytPlayingNow = app.view == View::Playing && (youtube::isSource(s_lastStream.url) || s_lastStream.url.compare(0, 5, "ytdl:") == 0) &&
                         s_lastStream.url.find(',') == std::string::npos;  // (not trailers)
        s_to3dVertical = app.settings.to3dVertical;
        if (s_bottomInfo != app.settings.bottomInfo) s_bottomInfo = app.settings.bottomInfo, relayout();
        if (!s_pick.open) themeFollowSettings(app.settings.theme);  // (Settings > Themes)
        bgTick(app);  // (browsing while a video plays: its progress, its end)
        {
            InPlayCtx pc(app);  // (browsing: the party is told about what plays)
            partyTick(app);  // (watch parties)
        }
        ytChatTick(app);  // (a YouTube live's chat)
        diskWarnTick(app);  // (the PC low on space)
        s_chipFocus = app.chip >= 0;
        {  // the tab icons in the theme's colours (recoloured when they change, the picker included)
            static u32 iconOff = 0, iconOn = 0;
            if (kIconOff != iconOff || kIconOn != iconOn) icons::setColors(iconOff = kIconOff, iconOn = kIconOn);
        }
        static bool stereoOn = false, wideOn = false;
        const bool wide = app.settings.wide800 && !stereo && !s_rot && wideSupported();  // the slider up: 3D instead
        if (wideOn && !wide) setWide(s_top, false), wideOn = false;  // (wide mode and 3D can't be on together)
        if (stereo != stereoOn) {
            gfxSet3D(stereo);
            stereoOn = stereo;
        }
        if (wide && !wideOn) setWide(s_top, true), wideOn = true;
        {  // face tracking on the home screens: the picked poster turns to face you
            static float lastT = fx::now();
            float now = fx::now(), dt = std::min(0.1f, now - lastT);
            lastT = now;
            bool home = introNow >= kIntroSecs && (app.view == View::Home || (tabView(app) && app.screen.grid));
            head::set(app.settings.faceTilt && home && !s_rot);
            head::update(dt);
            float hx, hy;
            head::offset(hx, hy);
            const float lim = 0.5f;  // about 29 degrees
            float yaw = std::max(-lim, std::min(lim, hx * 1.6f)), pitch = std::max(-lim, std::min(lim, hy * 1.6f));
            float e = 1 - expf(-dt * 10);
            s_tiltYaw += (yaw - s_tiltYaw) * e;
            s_tiltPitch += (pitch - s_tiltPitch) * e;
        }
        s_topHits.clear();  // (what's drawn now says again where it is)
        // Browsing with the video shown: the video alone on the top screen. The app draws its top screen into the
        // right eye's buffer, unseen with 3D off (3D is off then, see `stereo`).
        C3D_RenderTarget* const realTop = s_top;
        const bool bgCover = s_bgPlay && s_bgShow && introNow >= kIntroSecs && !stereo;
        if (bgCover) s_top = s_topRight;
        if (s_introVideo) {
            applog::step("drawing the intro video");
            drawIntroVideo(stereo);
        } else if (introNow < kIntroSecs) {
            drawIntro(introNow);
        } else if (app.view == View::Playing) {
            applog::step("player update");
            s_player.update();
            applog::step("drawing the player");
            drawPlayer(app);
        } else if (app.view == View::Home) {
            applog::step("drawing the board");
            s_par = stereo ? -slider : 0;
            drawBoard(app);
        } else if (app.view == View::Episodes) {
            applog::step("drawing the title page");
            if (app.trailerOn) s_player.update();
            drawTitle(app);
        } else if (app.view == View::YouTube) {
            applog::step("drawing the YouTube tab");
            drawYouTube(app);
        } else {
            applog::step("drawing a list");
            s_par = stereo ? -slider : 0;
            s_listBottom = listOnBottom(app);
            drawList(app.screen, app.status, tabView(app));  // source checks run quietly in the background
            s_listBottom = false;
            if (chipView(app) || app.dropdown.open) {
                sceneBegin(s_top);
                if (chipView(app)) drawChips(app);
                drawDropdown(app);
            }
            if (tabView(app)) {
                sceneBegin(s_top);
                drawRail(app);
            }
        }
        if (bgCover) {
            s_top = realTop;
            s_topHits.clear();  // (the cursor clicks nothing hidden under the video)
        }
        if (s_bgPlay && introNow >= kIntroSecs) {  // browsing: the video on the top screen (or hidden), the bar below
            applog::step("player update (browsing)");
            s_player.update();
            if (s_bgShow) {
                InPlayCtx pc(app);
                s_playerTopOnly = true;
                drawPlayer(app);
                s_playerTopOnly = false;
            }
            drawBgBar(app);
        }
        if (stereo && app.view != View::Playing && !s_introVideo) {  // the right eye: the top screen again, items shifted the other way
            C3D_RenderTarget* left = s_top;
            s_top = s_topRight;
            s_par = slider;
            if (app.view == View::Home) {
                drawBoardTop(app);
            } else {
                drawListTop(app.screen, tabView(app));
                sceneBegin(s_top);
                if (chipView(app)) drawChips(app);
                drawRail(app);
            }
            s_top = left;
        }
        s_par = 0;
        if (introNow >= kIntroSecs && introNow < kIntroSecs + kIntroFade) {  // the menus fade in
            u32 veil = fx::alpha(kBg, (int)(255 * (1 - (introNow - kIntroSecs) / kIntroFade)));
            sceneBegin(s_top, true);
            C2D_DrawRectSolid(0, 0, 0.99f, 400, 240, veil);
            if (stereo) {  // (the right eye fades in too)
                sceneBegin(s_topRight, true);
                C2D_DrawRectSolid(0, 0, 0.99f, 400, 240, veil);
            }
            sceneBegin(s_bottom, true);
            C2D_DrawRectSolid(0, 0, 0.99f, 320, 240, veil);
        }
        if (s_pick.open && app.view == View::Settings) drawColorPick();
        if (s_sendAsk.open) drawSendAsk(app);
        if (s_exitAsk) drawExitAsk();
        if (s_ask240.open && app.view == View::Playing) drawAsk240();
        if (s_partyAwaitHost && party::role() == party::Role::Guest && !s_job) drawAwaitHost();
        if (s_logView.open && introNow >= kIntroSecs) drawLogView();
        applyBrightness(app.settings.brightness);
        if (s_lcdBack) {  // (the HOME Menu lit the bottom screen)
            s_lcdBack = false;
            if (app.bottomOff) GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
        }
        if (int dim = dimAlpha(app.settings.brightness)) {  // extra dim: darker than the console goes
            sceneBegin(s_top, true);
            C2D_DrawRectSolid(0, 0, 0.995f, 400, 240, fx::alpha(kBlack, dim));
            if (stereo) {
                sceneBegin(s_topRight, true);
                C2D_DrawRectSolid(0, 0, 0.995f, 400, 240, fx::alpha(kBlack, dim));
            }
            if (s_bottomDrawn) {  // (not drawn this frame: it still holds the dimmed last one)
                sceneBegin(s_bottom, true);
                C2D_DrawRectSolid(0, 0, 0.995f, 320, 240, fx::alpha(kBlack, dim));
            }
        }
        if (s_calTool.open) drawCalTool();
        if (kb_active() && !s_kbDrawn) {  // (the player, Shorts, ...: the keyboard instead of their bottom screen)
            targetClear(s_bottom, kBg);
            sceneBegin(s_bottom, true);
            kb_draw_bottom();
            s_bottomDrawn = true;
        }
        s_kbDrawn = false;
        drawCursor(s_bottomDrawn);  // (the bottom screen not drawn this frame: not over its last picture)
        if (swapEyes) std::swap(s_top, s_topRight);
        applog::step("frame end");
        {
            u64 t = svcGetSystemTick();
            C3D_FrameEnd(0);
            s_uiWaitTicks += svcGetSystemTick() - t;
        }
        applog::frameDone();
        uiBusy += svcGetSystemTick() - uiT0 - s_uiWaitTicks;
        ++uiFrames;
        if (app.view != View::Playing) uiLines = 0;
        if (osGetTime() >= uiLogAt) {
            if (uiLogAt && app.view == View::Playing && uiLines++ < 15)  // the first 15 s of each video
                applog::log("ui: %d ms of CPU in %d frames (top %d, bottom %d)", (int)(uiBusy / (SYSCLOCK_ARM11 / 1000)), uiFrames,
                            (int)(s_uiTopTicks / (SYSCLOCK_ARM11 / 1000)), (int)(s_uiBottomTicks / (SYSCLOCK_ARM11 / 1000)));
            uiBusy = 0, uiFrames = 0, uiLogAt = osGetTime() + 1000, s_uiTopTicks = s_uiBottomTicks = 0;
        }
    }
    applog::step("quitting");
    // Closed with X in the HOME Menu: libctru gives no ONEXIT/ONRESTORE hook here, so the parked background loops
    // (threads::parkWhileAway) and a held player are let go now, or their stop() waits forever ("Closing
    // software..." hung at s_checker.stop).
    const bool closedAway = threads::away() || s_closedFromHome;
    threads::setAway(false);
    s_player.release();
    applog::log("quitting (closed %s)", closedAway ? "from the HOME Menu" : "from the app");
    applog::flushNow();

    {
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        threadCreate(quitFailsafe, nullptr, 8 * 1024, prio > 0x19 ? prio - 1 : 0x18, -2, true);
    }

    applog::step("quitting: s_player.cancelOpen");
    s_player.cancelOpen();  // a video still connecting stops now
    applog::step("quitting: waitAllJobs");
    waitAllJobs();
    applog::step("quitting: stopSearches");
    stopSearches();
    if (s_player.isOpen()) {
        saveProgress(app);
        s_player.close();
    } else if (!s_jobLeftBehind) {
        s_player.close();  // (a canceled start can leave its sound thread without being "open")
    }
    applog::step("quitting: saveSettingsIfChanged");
    saveSettingsIfChanged(app);
    storage::settingsFlush();
    storage::flushFiles();
    applog::step("quitting: bottom backlight");
    if (app.bottomOff) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    applog::step("quitting: s_checker.stop");
    s_checker.stop();
    applog::step("quitting: probe::stop");
    probe::stop();
    applog::step("quitting: storage::cachePruneStop");
    storage::cachePruneStop();
    applog::step("quitting: head::exit");
    head::exit();
    applog::step("quitting: offline::stop");
    if (!offline::stop()) s_jobLeftBehind = true;
    applog::step("quitting: pchelper::stop");
    pchelper::stop();
    applog::step("quitting: s_posters.stop");
    s_posters.stop();
    applog::step("quitting: party::shutdown");
    party::shutdown();
    applog::step("quitting: icons::exit");
    icons::exit();
    applog::step("quitting: storage::flushFiles");
    storage::flushFiles();  // (what the stopped ones saved: the checker's answers, the offline list)
    applog::step("quitting: applog::stop");
    applog::stop();  // (the log and the freeze watchman go on until stopLog)
    applog::step("quitting: http::shutdown");
    if (ytkeys::downloadState() == 1 || youtube::busy()) s_jobLeftBehind = true;  // (its thread is inside the network)
    if (!s_jobLeftBehind) http::shutdown();
    applog::step("quitting: kb_exit");
    kb_exit();
    applog::step("quitting: snd_exit");
    snd_exit();
    applog::step("quitting: sound::exit");
    sound::exit();
    applog::step("quitting: Player::exitAudio");
    Player::exitAudio();
    applog::step("quitting: applyBrightness");
    applyBrightness(0);  // the console's own brightness back
    applog::step("quitting: gspLcdExit");
    gspLcdExit();
    applog::step("quitting: C2D_TextBufDelete");
    C2D_TextBufDelete(s_buf);
    applog::step("quitting: aptUnhook");
    aptUnhook(&s_aptHook);
    applog::step("quitting: C2D_Fini");
    C2D_Fini();
    applog::step("quitting: C3D_Fini");
    C3D_Fini();
    applog::step("quitting: romfsExit");
    romfsExit();
    applog::step("quitting: gfxExit");
    gfxExit();
    applog::log("quitting: done%s", s_jobLeftBehind ? " (a job left behind)" : "");
    applog::stopLog();
    // Not `return`: that runs the global objects' destructors with the screens already black (gfxExit), where a wait
    // or crash is just a black screen (START > Exit). Everything is closed above.
    if (s_jobLeftBehind) {  // (its thread still runs: its memory isn't taken away first, as _exit would)
        __appExit();
        svcExitProcess();
    }
    _exit(0);
}
