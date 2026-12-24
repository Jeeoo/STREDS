#include "poster.h"
#include "threads.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "http.h"
#include "player.h"
#include "applog.h"
#include "storage.h"
#include "tilt_shbin.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

static const long long kDiskMaxAge = 14LL * 24 * 3600;
static const size_t kFailedMax = 64;
static const int kMaxTries = 3;
static const u64 kRetryMs = 15000;

bool PosterCache::start() {
    LightLock_Init(&lock_);
    LightLock_Init(&decodeLock_);
    for (Ready& r : ready_) {
        r.pixels = (uint16_t*)malloc(kBigTexW * kBigTexH * 2);
        if (!r.pixels) return false;
    }
    for (int i = 0; i < kSlots; ++i) {
        Slot& s = slots_[i];
        s.kind = i < kSmallSlots ? Small : i < kSmallSlots + kBigSlots ? Big : Logo;
        s.ok = s.kind == Big    ? C3D_TexInit(&s.tex, kBigTexW, kBigTexH, GPU_RGB565)
             : s.kind == Logo ? C3D_TexInit(&s.tex, kLogoTexW, kLogoTexH, GPU_RGBA4)
                              : C3D_TexInit(&s.tex, kTexW, kTexH, GPU_RGB565);
        if (s.ok) {
            C3D_TexSetFilter(&s.tex, GPU_LINEAR, GPU_LINEAR);
            C3D_TexSetWrap(&s.tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        }
    }
    quit_ = false;
    bool any = false;
    for (int i = 0; i < kWorkers; ++i) {
        args_[i] = {this, i};
        threads_[i] = threadCreate(threadMain, &args_[i], 64 * 1024, 0x32, 1, false);
        if (!threads_[i]) threads_[i] = threadCreate(threadMain, &args_[i], 64 * 1024, 0x32, 0, false);
        any = any || threads_[i];
    }
    return any;
}

void PosterCache::stop() {
    quit_ = true;
    for (Thread& t : threads_) {
        if (!t) continue;
        threadJoin(t, U64_MAX);
        threadFree(t);
        t = nullptr;
    }
    for (Slot& s : slots_) {
        if (s.ok) C3D_TexDelete(&s.tex);
        s.ok = false;
        s.url.clear();
    }
    for (Ready& r : ready_) {
        free(r.pixels);
        r.pixels = nullptr;
        r.fresh = false;
    }
}

void PosterCache::want(const std::vector<std::string>& urls) {
    LightLock_Lock(&lock_);
    wanted_.clear();
    for (const std::string& u : urls)
        if (!u.empty() && std::find(wanted_.begin(), wanted_.end(), u) == wanted_.end()) wanted_.push_back(u);
    LightLock_Unlock(&lock_);
}

int PosterCache::slotFor(const std::string& url) {
    for (int i = 0; i < kSlots; ++i)
        if (slots_[i].ok && slots_[i].url == url) return i;
    return -1;
}

bool PosterCache::has(const std::string& url) { return !url.empty() && slotFor(url) >= 0; }

void PosterCache::update() {
    ++frame_;
    LightLock_Lock(&lock_);
    bool changed = false;
    for (Ready& r : ready_) {
        if (!r.fresh) continue;
        // Into a free slot, else the least recently drawn one that isn't wanted now.
        int best = -1;
        for (int i = 0; i < kSlots; ++i) {
            Slot& s = slots_[i];
            if (!s.ok || s.kind != r.kind) continue;
            if (s.url.empty()) { best = i; break; }
            bool wantedNow = std::find(wanted_.begin(), wanted_.end(), s.url) != wanted_.end();
            if (wantedNow) continue;
            if (best < 0 || s.used < slots_[best].used) best = i;
        }
        if (best < 0) {  // everything is wanted: drop the oldest anyway
            for (int i = 0; i < kSlots; ++i)
                if (slots_[i].ok && slots_[i].kind == r.kind && (best < 0 || slots_[i].used < slots_[best].used)) best = i;
        }
        if (best >= 0) {
            Slot& s = slots_[best];
            int rows = (r.h + 7) / 8 * 8, tw = texWOf(r.kind);
            memcpy(s.tex.data, r.pixels, (size_t)tw * rows * 2);
            GSPGPU_FlushDataCache(s.tex.data, (size_t)tw * rows * 2);
            s.url = r.url;
            s.w = r.w;
            s.h = r.h;
            s.used = frame_;
        }
        r.fresh = false;
        changed = true;
    }
    if (changed) {
        loaded_.clear();
        for (Slot& s : slots_)
            if (s.ok && !s.url.empty()) loaded_.push_back(s.url);
    }
    LightLock_Unlock(&lock_);
}

static void drawRoundedPart(C3D_Tex* tex, float sx, float sy, float sw, float sh, float dx, float dy, float w, float h,
                            float depth, float radius);
static float s_alpha = 1;  // PosterCache::setAlpha

bool PosterCache::draw(const std::string& url, float x, float y, float maxW, float maxH, float depth, float* rect,
                       bool alignLeft) {
    if (url.empty()) return false;
    int i = slotFor(url);
    if (i < 0) return false;
    Slot& s = slots_[i];
    if (s.w <= 0 || s.h <= 0) return false;
    s.used = frame_;
    float k = std::min(maxW / s.w, maxH / s.h);
    float w = s.w * k, h = s.h * k;
    float dx = alignLeft ? x : x + (maxW - w) / 2, dy = y + (maxH - h) / 2;
    if (s_alpha < 1) drawRoundedPart(&s.tex, 0, 0, s.w, s.h, dx, dy, w, h, depth, 0);  // see-through
    else Player::drawTexture(&s.tex, s.w, s.h, 0, dx, dy, w, h, false, depth);
    if (rect) {
        rect[0] = dx;
        rect[1] = dy;
        rect[2] = w;
        rect[3] = h;
    }
    return true;
}

// Rows of a rounded rectangle h tall: [y0, y1) with the x inset at each side (0 = straight). Half-pixel rows in
// the round parts (the screens are drawn at twice the size).
struct Band {
    float y0, y1, inset;
};
static std::vector<Band> roundBands(float h, float radius, int middle) {
    std::vector<Band> out;
    radius = std::max(0.0f, std::min(radius, h / 2));
    const float step = 0.5f;
    for (float a = 0; a < radius; a += step) {
        float c = radius - (a + step / 2), inset = radius - sqrtf(std::max(0.0f, radius * radius - c * c));
        out.push_back({a, std::min(radius, a + step), inset});
    }
    for (int i = 0; i < middle; ++i)
        out.push_back({radius + (h - 2 * radius) * i / middle, radius + (h - 2 * radius) * (i + 1) / middle, 0});
    for (int i = (int)(radius / step + 0.999f) - 1; i >= 0; --i) {
        const Band& t = out[i];
        out.push_back({h - t.y1, h - t.y0, t.inset});
    }
    return out;
}

// Texels (sx, sy, sw, sh) of the slot drawn into (dx, dy, w, h) with round corners.
void PosterCache::setAlpha(float a) { s_alpha = std::max(0.0f, std::min(1.0f, a)); }

static void drawRoundedPart(C3D_Tex* tex, float sx, float sy, float sw, float sh, float dx, float dy, float w, float h,
                            float depth, float radius) {
    float tw = tex->width, th = tex->height, kx = sw / w, ky = sh / h;  // texels per screen pixel
    for (const Band& b : roundBands(h, std::min(radius, w / 2), 1)) {
        float u0 = sx + b.inset * kx, u1 = sx + sw - b.inset * kx, v0 = sy + b.y0 * ky, v1 = sy + b.y1 * ky;
        Tex3DS_SubTexture sub;
        sub.width = (u16)std::max(1.0f, u1 - u0);
        sub.height = (u16)std::max(1.0f, v1 - v0);
        sub.left = u0 / tw;
        sub.right = u1 / tw;
        sub.top = 1.0f - v0 / th;
        sub.bottom = 1.0f - v1 / th;
        C2D_Image img = {tex, &sub};
        C2D_ImageTint tint;
        if (s_alpha < 1) C2D_AlphaImageTint(&tint, s_alpha);
        C2D_DrawImageAt(img, dx + b.inset, dy + b.y0, depth, s_alpha < 1 ? &tint : nullptr, (w - 2 * b.inset) / sub.width,
                        (b.y1 - b.y0) / sub.height);
    }
}

// ---- turned posters, drawn as real 3D cards (tilt.v.pica) ----
static float s_screenW = 400;  // the screen being drawn (setScreenWidth)
void PosterCache::setScreenWidth(float w) { s_screenW = w; }

static DVLB_s* s_tiltDvlb = nullptr;
static shaderProgram_s s_tiltProg;
static C3D_AttrInfo s_tiltAttr;

bool PosterCache::drawTilted(const std::string& url, float x, float y, float maxW, float maxH, float depth, float yaw,
                             float pitch, float parK, float* rect, float* corners, float radius) {
    if (url.empty()) return false;
    int i = slotFor(url);
    if (i < 0) return false;
    Slot& s = slots_[i];
    if (s.w <= 0 || s.h <= 0) return false;
    s.used = frame_;
    float k = std::min(maxW / s.w, maxH / s.h);
    float w = s.w * k, h = s.h * k;
    float dx = x + (maxW - w) / 2, dy = y + (maxH - h) / 2;
    if (rect) {
        rect[0] = dx;
        rect[1] = dy;
        rect[2] = w;
        rect[3] = h;
    }
    if (!s_tiltDvlb) {
        s_tiltDvlb = DVLB_ParseFile((u32*)tilt_shbin, tilt_shbin_size);
        shaderProgramInit(&s_tiltProg);
        shaderProgramSetVsh(&s_tiltProg, &s_tiltDvlb->DVLE[0]);
        AttrInfo_Init(&s_tiltAttr);
        AttrInfo_AddLoader(&s_tiltAttr, 0, GPU_FLOAT, 4);  // clip-space position
        AttrInfo_AddLoader(&s_tiltAttr, 1, GPU_FLOAT, 2);  // texture coordinate
    }
    // The card turned in space about its centre (yaw about the upright axis, then pitch), seen from D pixels away.
    float cx = dx + w / 2, cy = dy + h / 2;
    const float D = 300;
    float ca = cosf(yaw), sa = sinf(yaw), cb = cosf(pitch), sb = sinf(pitch);
    C3D_Mtx proj;  // as citro2d's: screen pixels -> clip space (the screens are turned on their side)
    Mtx_OrthoTilt(&proj, 0.0f, s_screenW, 240.0f, 0.0f, 1.0f, -1.0f, true);
    float tw = s.tex.width, th = s.tex.height;
    struct V {
        float x, y, z, w, u, v, sx, sy;
    };
    auto vertex = [&](float X, float Y) {  // X, Y: from the card's centre
        float x1 = X * ca, z1 = -X * sa;     // yaw > 0: the left edge comes out
        float y2 = Y * cb + z1 * sb, z2 = z1 * cb - Y * sb;  // pitch > 0: the top edge comes out
        float p = D / (D - z2);
        V v;
        v.sx = cx + x1 * p + parK * z2;
        v.sy = cy + y2 * p;
        C3D_FVec c = Mtx_MultiplyFVec4(&proj, FVec4_New(v.sx, v.sy, depth, 1.0f));
        float wc = 1.0f / p;  // the GPU divides by w and maps the picture with true perspective
        v.x = c.x * wc;
        v.y = c.y * wc;
        v.z = c.z * wc;
        v.w = c.w * wc;
        v.u = (X + w / 2) / w * (s.w / tw);
        v.v = 1.0f - (Y + h / 2) / h * (s.h / th);
        return v;
    };
    // the outline: round corners (an arc of 6 steps each), clockwise from the top left
    std::vector<V> ring;
    radius = std::max(0.0f, std::min(radius, std::min(w, h) / 2));
    const float hw = w / 2, hh = h / 2;
    const float ccx[4] = {-hw + radius, hw - radius, hw - radius, -hw + radius};
    const float ccy[4] = {-hh + radius, -hh + radius, hh - radius, hh - radius};
    for (int c = 0; c < 4; ++c)
        for (int st = 0; st <= 6; ++st) {
            float ang = 3.14159265f * (1.0f + c * 0.5f + st / 12.0f);  // 180..270 degrees for the top left, ...
            ring.push_back(vertex(ccx[c] + radius * cosf(ang), ccy[c] + radius * sinf(ang)));
        }
    if (corners) {
        const float cs[4][2] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
        for (int c = 0; c < 4; ++c) {
            V v = vertex(cs[c][0], cs[c][1]);
            corners[c * 2] = v.sx;
            corners[c * 2 + 1] = v.sy;
        }
    }
    V mid = vertex(0, 0);

    C2D_Flush();
    C3D_BindProgram(&s_tiltProg);
    C3D_SetAttrInfo(&s_tiltAttr);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_TexBind(0, &s.tex);
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_CONSTANT);
    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
    C3D_TexEnvColor(env, ((u32)(255 * s_alpha) << 24) | 0xFFFFFF);
    for (int st = 1; st < 6; ++st) C3D_TexEnvInit(C3D_GetTexEnv(st));
    C3D_ImmDrawBegin(GPU_TRIANGLES);
    for (size_t n = 0; n < ring.size(); ++n) {  // a fan from the centre
        const V* tri[3] = {&mid, &ring[n], &ring[(n + 1) % ring.size()]};
        for (const V* v : tri) {
            C3D_ImmSendAttrib(v->x, v->y, v->z, v->w);
            C3D_ImmSendAttrib(v->u, v->v, 0, 0);
        }
    }
    C3D_ImmDrawEnd();
    C2D_Prepare();  // back to citro2d's own state
    return true;
}

bool PosterCache::drawRounded(const std::string& url, float x, float y, float maxW, float maxH, float depth,
                              float radius, float* rect) {
    if (url.empty()) return false;
    int i = slotFor(url);
    if (i < 0) return false;
    Slot& s = slots_[i];
    if (s.w <= 0 || s.h <= 0) return false;
    s.used = frame_;
    float k = std::min(maxW / s.w, maxH / s.h);
    float w = s.w * k, h = s.h * k;
    float dx = x + (maxW - w) / 2, dy = y + (maxH - h) / 2;
    if (rect) {
        rect[0] = dx;
        rect[1] = dy;
        rect[2] = w;
        rect[3] = h;
    }
    drawRoundedPart(&s.tex, 0, 0, s.w, s.h, dx, dy, w, h, depth, radius);
    return true;
}

bool PosterCache::drawCoverRounded(const std::string& url, float x, float y, float w, float h, float depth, float radius) {
    if (url.empty()) return false;
    int i = slotFor(url);
    if (i < 0) return false;
    Slot& s = slots_[i];
    if (s.w <= 0 || s.h <= 0) return false;
    s.used = frame_;
    float k = std::max(w / s.w, h / s.h);
    float cw = w / k, ch = h / k;
    drawRoundedPart(&s.tex, (s.w - cw) / 2, (s.h - ch) / 2, cw, ch, x, y, w, h, depth, radius);
    return true;
}

bool PosterCache::drawCover(const std::string& url, float x, float y, float w, float h, float depth) {
    if (url.empty()) return false;
    int i = slotFor(url);
    if (i < 0) return false;
    Slot& s = slots_[i];
    if (s.w <= 0 || s.h <= 0) return false;
    s.used = frame_;
    // The part of the picture with the box's shape, centred (top row first in memory; v = 1 at the top).
    float k = std::max(w / s.w, h / s.h);
    float cw = w / k, ch = h / k, cx = (s.w - cw) / 2, cy = (s.h - ch) / 2;
    float tw = s.tex.width, th = s.tex.height;
    Tex3DS_SubTexture sub;
    sub.width = (u16)std::max(1.0f, cw);
    sub.height = (u16)std::max(1.0f, ch);
    sub.left = cx / tw;
    sub.right = (cx + cw) / tw;
    sub.top = 1.0f - cy / th;
    sub.bottom = 1.0f - (cy + ch) / th;
    C2D_Image img = {&s.tex, &sub};
    C2D_DrawImageAt(img, x, y, depth, nullptr, w / sub.width, h / sub.height);
    return true;
}

void PosterCache::threadMain(void* arg) {
    WorkerArg* a = static_cast<WorkerArg*>(arg);
    a->self->run(a->index);
}

void PosterCache::run(int index) {
    uint16_t* work = (uint16_t*)malloc(kBigTexW * kBigTexH * 2);
    Ready& out = ready_[index];
    while (!quit_ && work) {
        threads::parkWhileAway();  // (the HOME Menu has the console)
        // The most important wanted poster that isn't loaded, failed, waiting or being fetched.
        std::string url;
        LightLock_Lock(&lock_);
        bool busy = out.fresh;
        for (const std::string& u : wanted_) {
            if (busy) break;
            if (std::find(loaded_.begin(), loaded_.end(), u) != loaded_.end()) continue;
            if (std::find(busy_.begin(), busy_.end(), u) != busy_.end()) continue;
            auto f = std::find_if(failed_.begin(), failed_.end(), [&](const Failure& x) { return x.url == u; });
            if (f != failed_.end() && (f->tries >= kMaxTries || osGetTime() - f->at < kRetryMs)) continue;
            bool pending = false;
            for (const Ready& r : ready_)
                if (r.fresh && r.url == u) pending = true;
            if (pending) continue;
            url = u;
            busy_.push_back(u);
            break;
        }
        LightLock_Unlock(&lock_);
        if (url.empty()) {
            svcSleepThread(20000000LL);
            continue;
        }

        int w = 0, h = 0;
        bool ok = false;
        const int kind = kindOf(url);
        const int maxW = kind == Big ? kBigW : kind == Logo ? kLogoW : kMaxW;
        const int maxH = kind == Big ? kBigH : kind == Logo ? kLogoH : kMaxH, tw = texWOf(kind);
        const std::string src = kind == Big ? url.substr(4) : kind == Logo ? url.substr(5) : url;
        std::string key = "poster2:" + url, disk;
        if (storage::cacheGet(key, kDiskMaxAge, disk) && disk.size() > 8) {
            // "<w> <h>\n" + tile rows
            if (sscanf(disk.c_str(), "%d %d", &w, &h) == 2 && w > 0 && h > 0 && w <= maxW && h <= maxH) {
                size_t nl = disk.find('\n');
                size_t bytes = (size_t)tw * ((h + 7) / 8 * 8) * 2;
                if (nl != std::string::npos && disk.size() - nl - 1 == bytes) {
                    memcpy(work, disk.data() + nl + 1, bytes);
                    ok = true;
                }
            }
        }
        if (!ok) {
            // through the PC helper when that's on: fetched on the PC and shrunk to this size there, so a few KB of
            // plain-HTTP JPEG instead of a big HTTPS WebP/JPEG for the 3DS to download and shrink
            std::string base = http::proxyBase();
            u64 t0 = osGetTime();
            http::Response r;
            if (!base.empty() && (src.compare(0, 7, "http://") == 0 || src.compare(0, 8, "https://") == 0)) {
                r = http::get(base + "/img?u=" + http::escape(src) + "&w=" + std::to_string(maxW) +
                              "&h=" + std::to_string(maxH) + (kind == Logo ? "&a=1" : ""));
                if (r.status == 0 && !quit_) r = http::get(src);  // helper gone: straight there
            } else {
                r = http::get(src);
            }
            if (quit_) break;
            {  // every 20 downloaded pictures: how long they took (to compare loading through the PC or not)
                static int n = 0, bytes = 0, ms = 0;
                n++, bytes += r.body.size(), ms += osGetTime() - t0;
                if (n == 20) {
                    applog::log("pictures: 20 in %d ms each, %d KB each%s", ms / 20, bytes / 20 / 1024,
                                base.empty() ? "" : " via PC");
                    n = bytes = ms = 0;
                }
            }
            if (r.ok) {
                LightLock_Lock(&decodeLock_);
                ok = decode(r.body, work, w, h, maxW, maxH, tw, kind == Logo);
                LightLock_Unlock(&decodeLock_);
            }
            if (!ok)
                applog::log("poster: %s (%s)", r.ok ? "can't decode" : r.error.c_str(), http::forLog(url).c_str());
            if (ok) {
                size_t bytes = (size_t)tw * ((h + 7) / 8 * 8) * 2;
                char head[32];
                snprintf(head, sizeof head, "%d %d\n", w, h);
                storage::cachePut(key, std::string(head) + std::string((const char*)work, bytes));
            }
        }

        LightLock_Lock(&lock_);
        busy_.erase(std::remove(busy_.begin(), busy_.end(), url), busy_.end());
        if (ok) {
            memcpy(out.pixels, work, (size_t)tw * ((h + 7) / 8 * 8) * 2);
            out.kind = kind;
            out.url = url;
            out.w = w;
            out.h = h;
            out.fresh = true;
            failed_.erase(std::remove_if(failed_.begin(), failed_.end(), [&](const Failure& x) { return x.url == url; }),
                          failed_.end());
        } else {
            auto f = std::find_if(failed_.begin(), failed_.end(), [&](const Failure& x) { return x.url == url; });
            if (f == failed_.end()) {
                if (failed_.size() >= kFailedMax) failed_.erase(failed_.begin());
                failed_.push_back(Failure());
                f = failed_.end() - 1;
                f->url = url;
            }
            f->at = osGetTime();
            ++f->tries;
        }
        LightLock_Unlock(&lock_);
    }
    free(work);
}

// RGB of pixel (x, y) for the formats JPEG/PNG decode to; false if unsupported.
static bool pixelRGB(const AVFrame* f, int x, int y, int& r, int& g, int& b, int* alpha = nullptr) {
    if (alpha) *alpha = 255;
    switch (f->format) {
        case AV_PIX_FMT_YUVJ420P:
        case AV_PIX_FMT_YUVJ422P:
        case AV_PIX_FMT_YUVJ444P:
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUV422P:
        case AV_PIX_FMT_YUV444P:
        case AV_PIX_FMT_YUVA420P: {
            const AVPixFmtDescriptor* d = av_pix_fmt_desc_get((AVPixelFormat)f->format);
            int Y = f->data[0][y * f->linesize[0] + x];
            int cx = x >> d->log2_chroma_w, cy = y >> d->log2_chroma_h;
            int U = f->data[1][cy * f->linesize[1] + cx] - 128;
            int V = f->data[2][cy * f->linesize[2] + cx] - 128;
            bool full = f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P || f->format == AV_PIX_FMT_YUVJ444P ||
                        f->color_range == AVCOL_RANGE_JPEG;
            float fy = full ? Y : (Y - 16) * 1.164f;
            float k = full ? 1.0f : 1.138f;
            r = (int)(fy + 1.402f * k * V);
            g = (int)(fy - 0.344f * k * U - 0.714f * k * V);
            b = (int)(fy + 1.772f * k * U);
            if (alpha && f->format == AV_PIX_FMT_YUVA420P) *alpha = f->data[3][y * f->linesize[3] + x];
            break;
        }
        case AV_PIX_FMT_GRAY8:
            r = g = b = f->data[0][y * f->linesize[0] + x];
            break;
        case AV_PIX_FMT_YA8:
            r = g = b = f->data[0][y * f->linesize[0] + x * 2];
            if (alpha) *alpha = f->data[0][y * f->linesize[0] + x * 2 + 1];
            break;
        case AV_PIX_FMT_RGB24: {
            const uint8_t* p = f->data[0] + y * f->linesize[0] + x * 3;
            r = p[0], g = p[1], b = p[2];
            break;
        }
        case AV_PIX_FMT_RGBA: {
            const uint8_t* p = f->data[0] + y * f->linesize[0] + x * 4;
            int a = p[3];  // blend onto the dark background
            if (alpha) {
                r = p[0], g = p[1], b = p[2], *alpha = a;
                break;
            }
            r = p[0] * a / 255 + 0x16 * (255 - a) / 255;
            g = p[1] * a / 255 + 0x13 * (255 - a) / 255;
            b = p[2] * a / 255 + 0x2b * (255 - a) / 255;
            break;
        }
        case AV_PIX_FMT_ARGB: {  // lossless WebP
            const uint8_t* p = f->data[0] + y * f->linesize[0] + x * 4;
            int a = p[0];
            if (alpha) {
                r = p[1], g = p[2], b = p[3], *alpha = a;
                break;
            }
            r = p[1] * a / 255 + 0x16 * (255 - a) / 255;
            g = p[2] * a / 255 + 0x13 * (255 - a) / 255;
            b = p[3] * a / 255 + 0x2b * (255 - a) / 255;
            break;
        }
        case AV_PIX_FMT_PAL8: {
            uint32_t c = ((const uint32_t*)f->data[1])[f->data[0][y * f->linesize[0] + x]];
            r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
            if (alpha) *alpha = (c >> 24) & 0xFF;
            break;
        }
        default:
            return false;
    }
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return true;
}

static inline int tiledIndex(int x, int y, int texW) {
    int tile = (y >> 3) * (texW >> 3) + (x >> 3);
    int m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    return tile * 64 + m;
}

// Decodes and shrinks into out (tiled RGB565, top row first). Each output pixel
// is the average of the source pixels it covers (sharp, no shimmer).
bool PosterCache::decode(const std::string& data, uint16_t* out, int& w, int& h, int maxW, int maxH, int texW, bool alpha) {
    if (data.size() < 8) return false;
    const unsigned char* d = (const unsigned char*)data.data();
    AVCodecID id = (d[0] == 0xFF && d[1] == 0xD8) ? AV_CODEC_ID_MJPEG
                 : (d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') ? AV_CODEC_ID_PNG
                 : (data.size() > 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) ? AV_CODEC_ID_WEBP
                                                                                 : AV_CODEC_ID_NONE;
    if (id == AV_CODEC_ID_NONE) return false;
    const AVCodec* codec = avcodec_find_decoder(id);
    if (!codec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    AVPacket* pkt = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    bool ok = false;
    std::string buf(data.size() + AV_INPUT_BUFFER_PADDING_SIZE, '\0');
    memcpy(&buf[0], data.data(), data.size());
    if (ctx && pkt && f) {
        pkt->data = (uint8_t*)&buf[0];
        pkt->size = (int)data.size();
    }
    int r, g, b;
    if (ctx && pkt && f && avcodec_open2(ctx, codec, nullptr) >= 0 && avcodec_send_packet(ctx, pkt) >= 0 &&
        avcodec_receive_frame(ctx, f) >= 0 && f->width > 0 && f->height > 0 && pixelRGB(f, 0, 0, r, g, b)) {
        float s = std::min(1.0f, std::min((float)maxW / f->width, (float)maxH / f->height));
        w = std::max(1, (int)(f->width * s));
        h = std::max(1, (int)(f->height * s));
        memset(out, 0, (size_t)texW * kTexH * 2);
        static int sumR[kBigW], sumG[kBigW], sumB[kBigW], sumA[kBigW], cnt[kBigW];  // under decodeLock_
        int sx0[kBigW + 1];
        for (int x = 0; x <= w; ++x) sx0[x] = std::min(f->width, (int)((long long)x * f->width / w));
        for (int y = 0; y < h; ++y) {
            int y0 = (int)((long long)y * f->height / h), y1 = std::max(y0 + 1, (int)((long long)(y + 1) * f->height / h));
            for (int x = 0; x < w; ++x) sumR[x] = sumG[x] = sumB[x] = sumA[x] = cnt[x] = 0;
            for (int sy = y0; sy < y1 && sy < f->height; ++sy) {
                for (int x = 0; x < w; ++x) {
                    int x1 = std::max(sx0[x] + 1, sx0[x + 1]);
                    for (int sx = sx0[x]; sx < x1 && sx < f->width; ++sx) {
                        int a = 255;
                        pixelRGB(f, sx, sy, r, g, b, alpha ? &a : nullptr);
                        sumR[x] += r * a, sumG[x] += g * a, sumB[x] += b * a, sumA[x] += a, ++cnt[x];
                    }
                }
            }
            for (int x = 0; x < w; ++x) {
                int n = std::max(1, cnt[x]), wa = std::max(1, sumA[x]);
                int R = sumR[x] / wa, G = sumG[x] / wa, B = sumB[x] / wa;  // alpha-weighted
                if (alpha) {
                    int A = sumA[x] / n;
                    out[tiledIndex(x, y, texW)] = (uint16_t)(((R >> 4) << 12) | ((G >> 4) << 8) | ((B >> 4) << 4) | (A >> 4));
                } else {
                    out[tiledIndex(x, y, texW)] = (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
                }
            }
        }
        ok = true;
    }
    av_frame_free(&f);
    if (pkt) pkt->data = nullptr;
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return ok;
}
