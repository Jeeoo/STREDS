/* Swipe typing and word suggestions, see kbmatch.h */
#include "kbmatch.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct {
    char     w[KBM_MAXW + 1];  /* as shown (may hold an apostrophe) */
    char     k[KBM_MAXW + 1];  /* the keys it is swiped over: letters only, repeated letters once ("hello" -> "helo") */
    uint8_t  nk, z, flags;     /* key count, zipf x 20 (how common), 1 = offensive */
    uint16_t uses;             /* how often you picked it */
} KWord;

static KWord* s_w; static int s_n, s_cap;
static int*   s_bucket;        /* word indexes grouped by first and last key: 26 x 26 lists */
static int    s_bstart[26 * 26 + 1];
static int    s_bucketDirty = 1;
static KbmPt  s_key[26]; static float s_kw = 32, s_kh = 42;
static int    s_looked, s_compared;

/* ---------------------------------------------------------------- dictionary */
static void make_keys(KWord* w)
{
    int n = 0; char last = 0;
    for (const char* p = w->w; *p && n < KBM_MAXW; p++) {
        char c = *p; if (c >= 'A' && c <= 'Z') c += 32;
        if (c < 'a' || c > 'z') continue;
        if (c == last) continue;
        w->k[n++] = c; last = c;
    }
    w->k[n] = 0; w->nk = (uint8_t)n;
}

static int grow(void)
{
    if (s_n < s_cap) return 1;
    int nc = s_cap ? s_cap + 1024 : 1024;
    KWord* nw = (KWord*)realloc(s_w, sizeof(KWord) * nc);
    if (!nw) return 0;
    s_w = nw; s_cap = nc; return 1;
}

int kbm_load(const uint8_t* d, uint32_t size)
{
    kbm_free();
    if (size < 8 || memcmp(d, "KBD1", 4)) return 0;
    uint32_t cnt; memcpy(&cnt, d + 4, 4);
    s_cap = (int)cnt + 2048; s_w = (KWord*)calloc(s_cap, sizeof(KWord));
    if (!s_w) { s_cap = 0; return 0; }
    uint32_t o = 8;
    for (uint32_t i = 0; i < cnt && o < size; i++) {
        int L = d[o++];
        if (L < 1 || L > KBM_MAXW || o + L + 2 > size) break;
        KWord* w = &s_w[s_n++];
        memcpy(w->w, d + o, L); w->w[L] = 0; o += L;
        w->z = d[o++]; w->flags = d[o++];
        if (!strcmp(w->w, "i")) strcpy(w->w, "I");               /* I, I'm, I'll ... */
        else if (w->w[0] == 'i' && w->w[1] == '\'') w->w[0] = 'I';
        make_keys(w);
    }
    s_bucketDirty = 1;
    return s_n;
}

void kbm_free(void) { free(s_w); s_w = NULL; s_n = s_cap = 0; free(s_bucket); s_bucket = NULL; s_bucketDirty = 1; }
int kbm_count(void) { return s_n; }
const char* kbm_word(int i) { return (i >= 0 && i < s_n) ? s_w[i].w : ""; }
int kbm_uses(int i) { return (i >= 0 && i < s_n) ? s_w[i].uses : 0; }
int kbm_offensive(int i) { return (i >= 0 && i < s_n) ? (s_w[i].flags & 1) : 0; }
void kbm_use(int i, int n) { if (i >= 0 && i < s_n) { int u = s_w[i].uses + n; s_w[i].uses = (uint16_t)(u > 60000 ? 60000 : u); } }

static int lower_eq(const char* a, const char* b)
{
    for (; *a && *b; a++, b++) { char x = *a, y = *b; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) return 0; }
    return *a == *b;
}
int kbm_find(const char* w) { for (int i = 0; i < s_n; i++) if (lower_eq(s_w[i].w, w)) return i; return -1; }

int kbm_add(const char* w)
{
    int L = (int)strlen(w); if (L < 1 || L > KBM_MAXW) return -1;
    int i = kbm_find(w); if (i >= 0) return i;
    if (!grow()) return -1;
    KWord* k = &s_w[s_n]; memset(k, 0, sizeof(*k));
    memcpy(k->w, w, L); k->w[L] = 0; k->z = 40;                /* zipf 2: rare, until you use it */
    make_keys(k);
    if (k->nk == 0) return -1;
    s_bucketDirty = 1;
    return s_n++;
}

static void build_buckets(void)
{
    free(s_bucket); s_bucket = (int*)malloc(sizeof(int) * (s_n + 1));
    int cnt[26 * 26]; memset(cnt, 0, sizeof(cnt));
    for (int i = 0; i < s_n; i++) if (s_w[i].nk) cnt[(s_w[i].k[0] - 'a') * 26 + (s_w[i].k[s_w[i].nk - 1] - 'a')]++;
    s_bstart[0] = 0; for (int b = 0; b < 26 * 26; b++) s_bstart[b + 1] = s_bstart[b] + cnt[b];
    int at[26 * 26]; memcpy(at, s_bstart, sizeof(at));
    for (int i = 0; i < s_n; i++) if (s_w[i].nk) s_bucket[at[(s_w[i].k[0] - 'a') * 26 + (s_w[i].k[s_w[i].nk - 1] - 'a')]++] = i;
    s_bucketDirty = 0;
}

void kbm_set_keys(const KbmPt c[26], float keyW, float keyH) { memcpy(s_key, c, sizeof(s_key)); s_kw = keyW; s_kh = keyH; }

/* ---------------------------------------------------------------- paths */
static float plen(const KbmPt* p, int n) { float L = 0; for (int i = 1; i < n; i++) L += hypotf(p[i].x - p[i - 1].x, p[i].y - p[i - 1].y); return L; }

/* a path walked by distance into KBM_NS evenly spaced points */
static void resample2(const KbmPt* p, int n, KbmPt* out)
{
    float L = plen(p, n);
    if (n < 2 || L < 1e-3f) { for (int i = 0; i < KBM_NS; i++) out[i] = p[0]; return; }
    int seg = 1; float segStart = 0, segLen = hypotf(p[1].x - p[0].x, p[1].y - p[0].y);
    for (int i = 0; i < KBM_NS; i++) {
        float d = L * i / (KBM_NS - 1);
        while (seg < n - 1 && d > segStart + segLen) { segStart += segLen; seg++; segLen = hypotf(p[seg].x - p[seg - 1].x, p[seg].y - p[seg - 1].y); }
        float t = segLen > 1e-6f ? (d - segStart) / segLen : 0; if (t < 0) t = 0; if (t > 1) t = 1;
        out[i].x = p[seg - 1].x + (p[seg].x - p[seg - 1].x) * t;
        out[i].y = p[seg - 1].y + (p[seg].y - p[seg - 1].y) * t;
    }
}

static void normalise(const KbmPt* in, KbmPt* out)
{
    float cx = 0, cy = 0, x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int i = 0; i < KBM_NS; i++) { cx += in[i].x; cy += in[i].y; if (in[i].x < x0) x0 = in[i].x; if (in[i].x > x1) x1 = in[i].x; if (in[i].y < y0) y0 = in[i].y; if (in[i].y > y1) y1 = in[i].y; }
    cx /= KBM_NS; cy /= KBM_NS;
    float s = fmaxf(x1 - x0, y1 - y0); if (s < s_kw * 0.5f) s = s_kw * 0.5f;   /* tiny paths are not blown up */
    for (int i = 0; i < KBM_NS; i++) { out[i].x = (in[i].x - cx) / s; out[i].y = (in[i].y - cy) / s; }
}

/* tuning (tools/kbtest measures these on simulated sloppy swipes) */
static float W_LOC = 5.0f, W_SHAPE = 15.0f, W_FREQ = 1.2f, W_USE = 1.2f, R_PASS = 1.2f, R_END = 1.3f;

int kbm_swipe(const KbmPt* pts, int n, int* out, float* score, int max)
{
    s_looked = s_compared = 0;
    if (n < 2 || !s_n) return 0;
    if (s_bucketDirty) build_buckets();
    KbmPt S[KBM_NS], Sn[KBM_NS], W[KBM_NS], Wn[KBM_NS], ctr[KBM_MAXW];
    resample2(pts, n, S); normalise(S, Sn);
    float Ls = plen(pts, n);
    /* keys near the start and the end */
    int st[26], ns = 0, en[26], ne = 0;
    for (int k = 0; k < 26; k++) {
        float dx = (pts[0].x - s_key[k].x) / s_kw, dy = (pts[0].y - s_key[k].y) / s_kh;
        if (dx * dx + dy * dy < R_END * R_END) st[ns++] = k;
        dx = (pts[n - 1].x - s_key[k].x) / s_kw; dy = (pts[n - 1].y - s_key[k].y) / s_kh;
        if (dx * dx + dy * dy < R_END * R_END) en[ne++] = k;
    }
    int nout = 0;
    for (int a = 0; a < ns; a++) for (int b = 0; b < ne; b++) {
        int bk = st[a] * 26 + en[b];
        for (int q = s_bstart[bk]; q < s_bstart[bk + 1]; q++) {
            KWord* w = &s_w[s_bucket[q]];
            s_looked++;
            if ((w->flags & 1) && !w->uses) continue;
            if (w->nk < 2 && Ls > s_kw * 1.2f) continue;
            for (int i = 0; i < w->nk; i++) ctr[i] = s_key[w->k[i] - 'a'];
            float Lw = plen(ctr, w->nk);
            if (Lw > Ls * 2.0f + s_kw * 1.5f || Lw < Ls * 0.4f - s_kw * 1.5f) continue;
            /* every key of the word must be passed near, in order */
            int j = 0, ok = 1;
            for (int i = 0; i < w->nk && ok; i++) {
                int f = -1;
                for (int t = j; t < n; t++) {
                    float dx = (pts[t].x - ctr[i].x) / s_kw, dy = (pts[t].y - ctr[i].y) / s_kh;
                    if (dx * dx + dy * dy < R_PASS * R_PASS) { f = t; break; }
                }
                if (f < 0) ok = 0; else j = f;
            }
            if (!ok) continue;
            s_compared++;
            resample2(ctr, w->nk, W); normalise(W, Wn);
            float loc = 0, shp = 0;
            for (int i = 0; i < KBM_NS; i++) {
                loc += hypotf((S[i].x - W[i].x) / s_kw, (S[i].y - W[i].y) / s_kh);
                shp += hypotf(Sn[i].x - Wn[i].x, Sn[i].y - Wn[i].y);
            }
            loc /= KBM_NS; shp /= KBM_NS;
            float sc = -W_LOC * loc * loc * 4.0f - W_SHAPE * shp * shp * 4.0f + W_FREQ * (w->z / 20.0f) + W_USE * logf(1.0f + w->uses);
            /* keep the best max, sorted */
            int at = nout;
            while (at > 0 && score[at - 1] < sc) at--;
            if (at >= max) continue;
            int last = nout < max ? nout : max - 1;
            for (int m = last; m > at; m--) { out[m] = out[m - 1]; score[m] = score[m - 1]; }
            out[at] = s_bucket[q]; score[at] = sc;
            if (nout < max) nout++;
        }
    }
    return nout;
}

void kbm_last_stats(int* looked, int* compared) { if (looked) *looked = s_looked; if (compared) *compared = s_compared; }

int kbm_complete(const char* prefix, int* out, int max)
{
    char p[KBM_MAXW + 1]; int L = 0;
    for (const char* c = prefix; *c && L < KBM_MAXW; c++) { char x = *c; if (x >= 'A' && x <= 'Z') x += 32; p[L++] = x; }
    p[L] = 0;
    if (!L) return 0;
    float sc[16]; int n = 0; if (max > 16) max = 16;
    for (int i = 0; i < s_n; i++) {
        KWord* w = &s_w[i];
        if ((w->flags & 1) && !w->uses) continue;
        int m = 1;
        for (int c = 0; c < L; c++) { char x = w->w[c]; if (x >= 'A' && x <= 'Z') x += 32; if (x != p[c]) { m = 0; break; } }
        if (!m) continue;
        float s = w->z / 20.0f + 0.52f * logf(1.0f + w->uses) + (w->w[L] == 0 ? 0.3f : 0);   /* the word itself, a little ahead */
        int at = n; while (at > 0 && sc[at - 1] < s) at--;
        if (at >= max) continue;
        int last = n < max ? n : max - 1;
        for (int k = last; k > at; k--) { out[k] = out[k - 1]; sc[k] = sc[k - 1]; }
        out[at] = i; sc[at] = s; if (n < max) n++;
    }
    return n;
}

#ifdef KBM_TUNE
void kbm_tune(float loc, float shape, float freq, float pass, float end) { W_LOC = loc; W_SHAPE = shape; W_FREQ = freq; R_PASS = pass; R_END = end; }
#endif
