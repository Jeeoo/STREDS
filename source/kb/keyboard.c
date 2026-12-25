/* The keyboard, see keyboard.h */
#include "keyboard.h"
#include "kbdraw.h"
#include "kbmatch.h"
#include "kbsound.h"
#include "kbdebug.h"
#include "kbpaths.h"
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define KB_MAX     300
#define TEXT_H     44.0f                 /* text box: 0..44 */
#define SUG_Y      44.0f                 /* suggestions: 44..70 */
#define SUG_H      26.0f
#define KEYS_Y     72.0f                 /* four rows of keys below */
#define ROW_H      42.0f
#define KEY_W      32.0f
#define WORDS_FILE DIR_ROOT "/keyboard_words.txt"
#define PAIRS_FILE DIR_ROOT "/keyboard_pairs.txt"

enum { K_CHAR, K_SHIFT, K_BACK, K_PAGE, K_SPACE, K_ENTER };
/* STREDS: pages of keys. A key types s (UTF-8: one character); a page key's c is the page it opens. */
enum { PG_ABC, PG_123, PG_SYM, PG_LATIN1, PG_LATIN2, PG_CYR, PG_GREEK, PG_N };
typedef struct { float x, y, w, h; int type; char c; char s[5]; char label[12]; } Key;
static Key s_key[PG_N][44]; static int s_nkey[PG_N];

static int   s_ready, s_open, s_result, s_page, s_shift, s_max;
static char  s_text[KB_MAX + 1], s_hint[64], s_sent[KB_MAX + 1];
static int   s_len;
static int   s_private;                                       /* 1 = address or link, 2 = password (kb_set_private) */
/* the stylus */
static int   s_down, s_swiping, s_press = -1, s_zone;         /* zone: 0 keys, 1 suggestions, 3 text, 10-13 text-bar buttons */
static KbmPt s_pts[512]; static int s_np;
static float s_trail = 0;                                      /* trail fades out after the stylus lifts */
static float s_backT; static double s_lastT, s_shiftT;        /* (double: the clock in seconds is too big for a float) */
/* the text bar: a tap places the cursor, double tap selects a word, hold then drag selects, drag scrolls */
static int s_tMode, s_tScroll0, s_lastTapPos = -1; static double s_tDownT, s_lastTapT;
#define BTN_X 260.0f                                             /* buttons right of the text: undo redo / expand cancel */
/* suggestions: 1 = what a swipe could have meant, 2 = completions of the word being typed, 3 = the next word */
static int   s_sugMode, s_sug[3], s_nsug;
static int   s_swStart = -1, s_swLen, s_alt[8], s_nalt, s_altPick;
/* learning: word pairs (which word followed which) */
typedef struct { int a, b; unsigned short n; } Pair;
static Pair* s_pair; static int s_npair, s_pairCap;
static C2D_TextBuf s_tb;

/* ---------------------------------------------------------------- layout */
static void add(int pg, float x, float y, float w, int type, char c, const char* label)
{
    Key* k = &s_key[pg][s_nkey[pg]++];
    k->x = x; k->y = y; k->w = w; k->h = ROW_H; k->type = type; k->c = c;
    k->s[0] = type == K_CHAR ? c : 0; k->s[1] = 0;
    snprintf(k->label, sizeof(k->label), "%s", label ? label : (char[2]){ c, 0 });
}
static int u8len(const char* p) { unsigned char c = (unsigned char)*p; return c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4; }
/* a row of character keys (UTF-8 string), evenly across x0..x1 */
static void add_chars(int pg, float x0, float x1, float y, const char* chars)
{
    int n = 0; for (const char* p = chars; *p; p += u8len(p)) n++;
    float w = (x1 - x0) / n, x = x0;
    for (const char* p = chars; *p; p += u8len(p), x += w) {
        Key* k = &s_key[pg][s_nkey[pg]++]; int L = u8len(p);
        k->x = x; k->y = y; k->w = w; k->h = ROW_H; k->type = K_CHAR; k->c = L == 1 ? *p : 0;
        memcpy(k->s, p, L); k->s[L] = 0; memcpy(k->label, p, L); k->label[L] = 0;
    }
}
/* the bottom row of every page but the letters': back to ABC, comma, space, the next language page, full stop, send */
static void add_bottom(int pg, float y, int next, const char* nextLabel)
{
    add(pg, 0, y, 48, K_PAGE, PG_ABC, "ABC"); add(pg, 48, y, 32, K_CHAR, ',', NULL);
    add(pg, 80, y, 128, K_SPACE, ' ', "space"); add(pg, 208, y, 32, K_PAGE, (char)next, nextLabel);
    add(pg, 240, y, 32, K_CHAR, '.', NULL); add(pg, 272, y, 48, K_ENTER, 0, "send");
}

static void layout(void)
{
    const char* r[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
    float y[4] = { KEYS_Y, KEYS_Y + ROW_H, KEYS_Y + ROW_H * 2, KEYS_Y + ROW_H * 3 };
    KbmPt centre[26];
    for (int j = 0; r[0][j]; j++) add(0, j * KEY_W, y[0], KEY_W, K_CHAR, r[0][j], NULL);
    for (int j = 0; r[1][j]; j++) add(0, 16 + j * KEY_W, y[1], KEY_W, K_CHAR, r[1][j], NULL);
    add(0, 0, y[2], 48, K_SHIFT, 0, "shift");
    for (int j = 0; r[2][j]; j++) add(0, 48 + j * KEY_W, y[2], KEY_W, K_CHAR, r[2][j], NULL);
    add(0, 272, y[2], 48, K_BACK, 0, "del");
    add(0, 0, y[3], 48, K_PAGE, PG_123, "?123"); add(0, 48, y[3], 32, K_CHAR, ',', NULL);
    add(0, 80, y[3], 128, K_SPACE, ' ', "space"); add(0, 208, y[3], 32, K_PAGE, PG_LATIN1, "\xc3\xa0\xc3\xa9");
    add(0, 240, y[3], 32, K_CHAR, '.', NULL); add(0, 272, y[3], 48, K_ENTER, 0, "send");
    for (int i = 0; i < s_nkey[0]; i++) {
        Key* k = &s_key[0][i];
        if (k->type == K_CHAR && k->c >= 'a' && k->c <= 'z') { centre[k->c - 'a'].x = k->x + k->w / 2; centre[k->c - 'a'].y = k->y + k->h / 2; }
    }
    kbm_set_keys(centre, KEY_W, ROW_H);
    /* numbers and symbols */
    add_chars(PG_123, 0, 320, y[0], "1234567890");
    add_chars(PG_123, 0, 320, y[1], "@#$%&-+()/");
    add(PG_123, 0, y[2], 48, K_PAGE, PG_SYM, "#+=");
    add_chars(PG_123, 48, 272, y[2], "*\"':;!?");
    add(PG_123, 272, y[2], 48, K_BACK, 0, "del");
    add_bottom(PG_123, y[3], PG_LATIN1, "\xc3\xa0\xc3\xa9");
    /* more symbols */
    add_chars(PG_SYM, 0, 320, y[0], "~`|\\{}[]<>");
    add_chars(PG_SYM, 0, 320, y[1], "^_=\xe2\x82\xac\xc2\xa3\xc2\xa5\xc2\xa2\xc2\xa7\xc2\xb0\xe2\x80\xa2");   /* ^ _ = euro pound yen cent section degree bullet */
    add(PG_SYM, 0, y[2], 48, K_PAGE, PG_123, "123");
    add_chars(PG_SYM, 48, 272, y[2], "\xc2\xa9\xc2\xae\xe2\x84\xa2\xc2\xbf\xc2\xa1\xc2\xab\xc2\xbb");   /* (c) (R) TM inverted ? ! guillemets */
    add(PG_SYM, 272, y[2], 48, K_BACK, 0, "del");
    add_bottom(PG_SYM, y[3], PG_LATIN1, "\xc3\xa0\xc3\xa9");
    /* other languages' letters: shift and the sentence start make them capitals too */
    static const struct { int pg; const char* r0; const char* r1; const char* r2; int next; const char* nextLabel; } lang[] = {
        { PG_LATIN1, "àáâäãåæçèé", "êëìíîïñòóô", "öõøùúûü", PG_LATIN2, "ąč" },
        { PG_LATIN2, "ßýÿœðþąćęł", "ńśźżčďěňřš", "ťůžőűğş", PG_CYR, "абв" },
        { PG_CYR, "йцукенгшщзхъ", "фывапролджэё", "ячсмитьбю", PG_GREEK, "αβγ" },
        { PG_GREEK, "ςερτυθιοπάέή", "ασδφγηξκλίόύ", "ζχψωβνμώ", PG_LATIN1, "àé" },
    };
    for (int i = 0; i < 4; i++) {
        add_chars(lang[i].pg, 0, 320, y[0], lang[i].r0);
        add_chars(lang[i].pg, 0, 320, y[1], lang[i].r1);
        add(lang[i].pg, 0, y[2], 48, K_SHIFT, 0, "shift");
        add_chars(lang[i].pg, 48, 272, y[2], lang[i].r2);
        add(lang[i].pg, 272, y[2], 48, K_BACK, 0, "del");
        add_bottom(lang[i].pg, y[3], lang[i].next, lang[i].nextLabel);
    }
}

static int hit(float x, float y)
{
    for (int i = 0; i < s_nkey[s_page]; i++) { Key* k = &s_key[s_page][i]; if (x >= k->x && x < k->x + k->w && y >= k->y && y < k->y + k->h) return i; }
    return -1;
}

/* ---------------------------------------------------------------- learning */
static int pair_find(int a, int b) { for (int i = 0; i < s_npair; i++) if (s_pair[i].a == a && s_pair[i].b == b) return i; return -1; }
static int pair_count(int a, int b) { int i = a < 0 || b < 0 ? -1 : pair_find(a, b); return i < 0 ? 0 : s_pair[i].n; }
static void pair_add(int a, int b, int n)
{
    if (a < 0 || b < 0) return;
    int i = pair_find(a, b);
    if (i < 0) {
        if (s_npair == s_pairCap) {
            if (s_pairCap >= 8192) { int w = 0; for (int k = 1; k < s_npair; k++) if (s_pair[k].n < s_pair[w].n) w = k; i = w; s_pair[i].a = a; s_pair[i].b = b; s_pair[i].n = 0; goto have; }
            int nc = s_pairCap ? s_pairCap * 2 : 512; Pair* np = (Pair*)realloc(s_pair, sizeof(Pair) * nc); if (!np) return; s_pair = np; s_pairCap = nc;
        }
        i = s_npair++; s_pair[i].a = a; s_pair[i].b = b; s_pair[i].n = 0;
    }
have:
    s_pair[i].n = (unsigned short)(s_pair[i].n + n > 60000 ? 60000 : s_pair[i].n + n);
}

static void save_learned(void)
{
    FILE* f = fopen(WORDS_FILE, "w");
    if (f) { for (int i = 0; i < kbm_count(); i++) if (kbm_uses(i)) fprintf(f, "%s %d\n", kbm_word(i), kbm_uses(i)); fclose(f); }
    f = fopen(PAIRS_FILE, "w");
    if (f) { for (int i = 0; i < s_npair; i++) fprintf(f, "%s %s %d\n", kbm_word(s_pair[i].a), kbm_word(s_pair[i].b), s_pair[i].n); fclose(f); }
}

static void load_learned(void)
{
    char a[64], b[64]; int n, words = 0, pairs = 0;
    FILE* f = fopen(WORDS_FILE, "r");
    if (f) { while (fscanf(f, "%63s %d", a, &n) == 2) { int i = kbm_find(a); if (i < 0) i = kbm_add(a); kbm_use(i, n); words++; } fclose(f); }
    f = fopen(PAIRS_FILE, "r");
    if (f) { while (fscanf(f, "%63s %63s %d", a, b, &n) == 3) { pair_add(kbm_find(a), kbm_find(b), n); pairs++; } fclose(f); }
    dbg_log("keyboard: learned %d words, %d word pairs", words, pairs);
}

static void measure_chars(void);
static void load_settings(void);
void kb_init(void)
{
    s_tb = C2D_TextBufNew(1024);
    FILE* f = fopen("romfs:/kb/words.bin", "rb");
    if (!f) { dbg_log("keyboard: romfs:/kb/words.bin missing - typing works, swiping and suggestions do not"); }
    else {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t* d = (uint8_t*)malloc(n);
        if (d && fread(d, 1, n, f) == (size_t)n) dbg_log("keyboard: %d words", kbm_load(d, (uint32_t)n));
        free(d); fclose(f);
    }
    layout();
    measure_chars();
    load_settings();
    load_learned();
    s_ready = 1;
}

void kb_exit(void) { if (s_ready) save_learned(); kbm_free(); free(s_pair); s_pair = NULL; if (s_tb) C2D_TextBufDelete(s_tb); s_tb = NULL; }

/* ---------------------------------------------------------------- text (a cursor and a selection; every edit
   happens at the cursor, typing over a selection replaces it) */
static int s_cur, s_anchor = -1;                                 /* cursor; selection = anchor..cursor when anchor >= 0 */
static int is_wc(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '\''; }
static int is_cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }            /* a UTF-8 character's 2nd+ byte */
static int is_wcu(char c) { return is_wc(c) || ((unsigned char)c & 0x80); }       /* a word's letter, other languages' too */
static int prev_char(int p) { if (p > 0) p--; while (p > 0 && is_cont(s_text[p])) p--; return p; }
static int has_sel(void) { return s_anchor >= 0 && s_anchor != s_cur; }
static void sel_range(int* a, int* b) { *a = s_anchor < s_cur ? s_anchor : s_cur; *b = s_anchor < s_cur ? s_cur : s_anchor; }
static void del_range(int a, int b)
{
    if (a < 0) a = 0;
    if (b > s_len) b = s_len;
    if (b <= a) { s_anchor = -1; return; }
    memmove(s_text + a, s_text + b, s_len - b + 1); s_len -= b - a; s_cur = a; s_anchor = -1;
}
static void put(const char* s)                                   /* insert at the cursor (over the selection) */
{
    if (has_sel()) { int a, b; sel_range(&a, &b); del_range(a, b); }
    s_anchor = -1;
    int n = (int)strlen(s); if (s_len + n > s_max) { n = s_max - s_len; while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--; } if (n <= 0) return;
    memmove(s_text + s_cur + n, s_text + s_cur, s_len - s_cur + 1); memcpy(s_text + s_cur, s, n);
    s_len += n; s_cur += n;
}
static int word_start(void) { int p = s_cur; while (p > 0 && is_wc(s_text[p - 1])) p--; return p; }   /* the word at the cursor */
static int word_end(void) { int p = s_cur; while (p < s_len && is_wc(s_text[p])) p++; return p; }
static int sentence_start(int at)
{
    if (s_private) return 0;
    int p = at; while (p > 0 && s_text[p - 1] == ' ') p--;
    return p == 0 || s_text[p - 1] == '.' || s_text[p - 1] == '!' || s_text[p - 1] == '?';
}
static int s_lrHeld, s_lrUsed, s_shiftFresh;                    /* fresh: shift was the last thing pressed */
static int s_lrHeldDummy;                                   /* L / R held = shift held; used = a key went in while held */
static int caps_now(void) { return s_shift || s_lrHeld || sentence_start(has_sel() ? (s_anchor < s_cur ? s_anchor : s_cur) : s_cur); }

static int prev_word(int before)                                  /* dictionary index of the word before 'before' */
{
    int e = before; while (e > 0 && !is_wc(s_text[e - 1])) { if (s_text[e - 1] == '.' || s_text[e - 1] == '!' || s_text[e - 1] == '?') return -1; e--; }
    int s = e; while (s > 0 && is_wc(s_text[s - 1])) s--;
    if (e - s < 1 || e - s > KBM_MAXW) return -1;
    char w[KBM_MAXW + 1]; memcpy(w, s_text + s, e - s); w[e - s] = 0;
    return kbm_find(w);
}

static void cased(const char* w, int cap, char* out)
{
    snprintf(out, KBM_MAXW + 1, "%s", w);
    if (cap && out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
    if (s_shift == 2) for (char* p = out; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;
}

static void suggest(void)
{
    s_nsug = 0;
    if (s_private) { s_sugMode = 0; return; }
    if (s_sugMode == 1) { for (int i = 0; i < s_nalt && s_nsug < 3; i++) s_sug[s_nsug++] = s_alt[i]; return; }
    if (has_sel()) { s_sugMode = 0; return; }
    int ws = word_start();
    if (ws < s_cur) {                                              /* completions of the word up to the cursor */
        char pre[KBM_MAXW + 1]; int L = s_cur - ws; if (L > KBM_MAXW) L = KBM_MAXW;
        memcpy(pre, s_text + ws, L); pre[L] = 0;
        s_sugMode = 2; s_nsug = kbm_complete(pre, s_sug, 3);
        return;
    }
    int pw = prev_word(s_cur);                                     /* the next word: what usually followed */
    s_sugMode = 3;
    if (pw < 0) return;
    int best[3] = { -1, -1, -1 }, bn[3] = { 0, 0, 0 };
    for (int i = 0; i < s_npair; i++) if (s_pair[i].a == pw) {
        int n = s_pair[i].n, at = 3; while (at > 0 && bn[at - 1] < n) at--;
        if (at < 3) { for (int k = 2; k > at; k--) { best[k] = best[k - 1]; bn[k] = bn[k - 1]; } best[at] = s_pair[i].b; bn[at] = n; }
    }
    for (int k = 0; k < 3; k++) if (best[k] >= 0) s_sug[s_nsug++] = best[k];
}

/* undo / redo: the text and cursor before each edit; typing letters is grouped by word */
#define UNDO_N 40
typedef struct { char t[KB_MAX + 1]; int len, cur; } Snap;
static Snap s_undo[UNDO_N], s_redo[UNDO_N]; static int s_nu, s_nr, s_lastKind; static double s_lastSnapT;
static void snap_push(Snap* st, int* n)
{
    if (*n == UNDO_N) { memmove(st, st + 1, sizeof(Snap) * (UNDO_N - 1)); (*n)--; }
    Snap* q = &st[(*n)++]; memcpy(q->t, s_text, s_len + 1); q->len = s_len; q->cur = s_cur;
}
static void snap_take(Snap* q) { memcpy(s_text, q->t, q->len + 1); s_len = q->len; s_cur = q->cur; s_anchor = -1; s_swStart = -1; }
static void undo_point(int kind)                                  /* kind 1 = typing a letter, 2 = deleting (both grouped), 0 = other */
{
    double now = osGetTime() / 1000.0;
    int group = kind && kind == s_lastKind && now - s_lastSnapT < 2.0 && !has_sel() &&
                !(kind == 1 && s_cur > 0 && s_text[s_cur - 1] == ' ');   /* letters group by word, deletes group too */
    s_lastKind = kind; s_lastSnapT = now;
    if (group) return;
    snap_push(s_undo, &s_nu); s_nr = 0;
}
static void edited(void);
static void do_undo(void) { s_shiftFresh = 0; if (!s_nu) return; snap_push(s_redo, &s_nr); snap_take(&s_undo[--s_nu]); s_lastKind = 0; edited(); }
static void do_redo(void) { s_shiftFresh = 0; if (!s_nr) return; snap_push(s_undo, &s_nu); snap_take(&s_redo[--s_nr]); s_lastKind = 0; edited(); }

static void delete_word(void)                                     /* like Ctrl + Backspace: the whole previous word */
{
    if (has_sel()) { int a, b; sel_range(&a, &b); del_range(a, b); return; }
    int p = s_cur;
    while (p > 0 && s_text[p - 1] == ' ') p--;
    if (p > 0 && is_wcu(s_text[p - 1])) { while (p > 0 && is_wcu(s_text[p - 1])) p--; }
    else while (p > 0 && s_text[p - 1] != ' ' && !is_wcu(s_text[p - 1])) p--;   /* a run of punctuation */
    del_range(p, s_cur);
}

static void ensure_visible(void);
static void edited(void) { s_sugMode = 0; suggest(); ensure_visible(); }

static void type_char(char c)
{
    s_shiftFresh = 0;
    undo_point(((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '\'') ? 1 : 0);
    if (c >= 'a' && c <= 'z' && caps_now()) c -= 32;
    if ((c == '.' || c == ',' || c == '!' || c == '?') && !has_sel() && s_cur > 0 && s_text[s_cur - 1] == ' ' && s_sugMode == 3) del_range(s_cur - 1, s_cur);   /* "word ." -> "word." */
    char b[2] = { c, 0 }; put(b);
    if (s_lrHeld) s_lrUsed = 1;                                   /* held like shift: no tap when it is let go */
    else if (s_shift == 1 && c != ' ') s_shift = 0;
    s_swStart = -1;
    edited();
}

/* STREDS: the capital of a letter from the language pages (Latin-1, Latin Extended-A, Greek, Cyrillic) */
static unsigned upper_cp(unsigned c)
{
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 0x20;
    if (c == 0xFF) return 0x178;
    if (c >= 0x100 && c <= 0x17F && c != 0x131 && c != 0x138) {
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c : c - 1;   /* (these pairs start odd) */
        return (c & 1) ? c - 1 : c;
    }
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 0x20;
    if (c == 0x3AC) return 0x386;
    if (c >= 0x3AD && c <= 0x3AF) return c - 0x25;
    if (c == 0x3CC) return 0x38C;
    if (c == 0x3CD || c == 0x3CE) return c - 0x3F;
    if (c >= 0x430 && c <= 0x44F) return c - 0x20;
    if (c >= 0x450 && c <= 0x45F) return c - 0x50;
    return c;
}
static unsigned u8dec(const char* p)
{
    const unsigned char* u = (const unsigned char*)p;
    if (u[0] < 0x80) return u[0];
    if (u[0] < 0xE0) return ((u[0] & 0x1F) << 6) | (u[1] & 0x3F);
    if (u[0] < 0xF0) return ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
    return '?';
}
static void u8enc(unsigned c, char* o) {
    if (c < 0x80) { o[0] = (char)c; o[1] = 0; } else if (c < 0x800) { o[0] = (char)(0xC0 | (c >> 6)); o[1] = (char)(0x80 | (c & 0x3F)); o[2] = 0; }
    else { o[0] = (char)(0xE0 | (c >> 12)); o[1] = (char)(0x80 | ((c >> 6) & 0x3F)); o[2] = (char)(0x80 | (c & 0x3F)); o[3] = 0; } }
static void type_utf8(const char* ch)                              /* one character from a symbol or language page */
{
    if (!ch[1]) { type_char(ch[0]); return; }
    s_shiftFresh = 0;
    unsigned c = u8dec(ch), up = upper_cp(c);
    undo_point(up != c ? 1 : 0);
    char b[5]; u8enc(up != c && caps_now() ? up : c, b);
    put(b);
    if (s_lrHeld) s_lrUsed = 1;
    else if (s_shift == 1 && up != c) s_shift = 0;
    s_swStart = -1;
    edited();
}

static int s_wordDel;                                             /* L / R held: deleting takes whole words */
static void backspace(void)
{
    s_shiftFresh = 0;
    if (!s_len) return;
    undo_point(s_wordDel ? 0 : 2);
    if (s_wordDel) { s_lrUsed = 1; delete_word(); s_swStart = -1; edited(); return; }
    if (has_sel()) { int a, b; sel_range(&a, &b); del_range(a, b); }
    else if (s_swStart >= 0 && s_swStart + s_swLen == s_cur) {     /* a word just swiped: all of it (and its space) */
        int a = s_swStart; if (a > 0 && s_text[a - 1] == ' ') a--;
        del_range(a, s_cur);
    } else if (s_cur > 0) del_range(prev_char(s_cur), s_cur);    /* (a whole character, also one of several bytes) */
    s_swStart = -1;
    edited();
}

static void kb_send(void)
{
    if (!s_len) return;
    /* learn: every word used once more (new ones added), and which word followed which */
    int prev = -1, p = 0;
    while (p < s_len && !s_private) {
        while (p < s_len && !is_wc(s_text[p])) { if (s_text[p] == '.' || s_text[p] == '!' || s_text[p] == '?') prev = -1; p++; }
        int s = p; while (p < s_len && is_wc(s_text[p])) p++;
        int mixed = (s > 0 && ((unsigned char)s_text[s - 1] & 0x80)) || (p < s_len && ((unsigned char)s_text[p] & 0x80));
        if (mixed) { while (p < s_len && is_wcu(s_text[p])) p++; prev = -1; continue; }   /* a word with other letters: not learned */
        if (p - s >= 1 && p - s <= KBM_MAXW) {
            char w[KBM_MAXW + 1]; memcpy(w, s_text + s, p - s); w[p - s] = 0;
            int i = kbm_find(w); if (i < 0 && p - s >= 2) i = kbm_add(w);
            if (i >= 0) { kbm_use(i, 1); pair_add(prev, i, 1); }
            prev = i;
        }
    }
    if (!s_private) save_learned();
    dbg_log("keyboard: sent, %d characters", s_len);   /* (never the text: people share their logs) */
    snprintf(s_sent, sizeof(s_sent), "%s", s_text);
    s_result = 1; s_open = 0; snd_scratch(-2);
}

static void pick(int slot)
{
    s_shiftFresh = 0;
    if (slot >= s_nsug) return;
    undo_point(0);
    int w = s_sug[slot]; char cw[KBM_MAXW + 1];
    if (s_sugMode == 1 && s_swStart >= 0) {                        /* swap the swiped word for another reading */
        int cap = s_swStart < s_len && s_text[s_swStart] >= 'A' && s_text[s_swStart] <= 'Z';
        cased(kbm_word(w), cap, cw);
        s_anchor = s_swStart; s_cur = s_swStart + s_swLen; put(cw); s_swLen = (int)strlen(cw);
        kbm_use(w, 2); s_altPick = slot;                           /* a correction: a strong hint */
        ensure_visible();
        return;
    }
    if (s_sugMode == 2) {                                          /* finish the word at the cursor */
        int ws = word_start(), we = word_end(); int cap = ws < s_len && s_text[ws] >= 'A' && s_text[ws] <= 'Z';
        cased(kbm_word(w), cap || sentence_start(ws), cw); s_anchor = ws; s_cur = we; put(cw);
        if (s_cur >= s_len || s_text[s_cur] != ' ') put(" "); else s_cur++;
    } else {                                                       /* the next word */
        if (s_cur > 0 && s_text[s_cur - 1] != ' ') put(" ");
        cased(kbm_word(w), sentence_start(s_cur), cw); put(cw);
        if (s_cur >= s_len || s_text[s_cur] != ' ') put(" "); else s_cur++;
    }
    s_swStart = -1; edited();
}

static void finish_swipe(void)
{
    s_shiftFresh = 0;
    int out[8]; float sc[8];
    u64 t0 = svcGetSystemTick();
    int n = kbm_swipe(s_pts, s_np, out, sc, 8);
    float ms = (svcGetSystemTick() - t0) / (float)SYSCLOCK_ARM11 * 1000.0f;
    int pw = prev_word(has_sel() ? (s_anchor < s_cur ? s_anchor : s_cur) : s_cur);
    for (int i = 0; i < n; i++) sc[i] += 1.0f * logf(1.0f + pair_count(pw, out[i]));   /* what usually follows the last word */
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && sc[j] > sc[j - 1]; j--) { float t = sc[j]; sc[j] = sc[j - 1]; sc[j - 1] = t; int q = out[j]; out[j] = out[j - 1]; out[j - 1] = q; }
    int looked, compared; kbm_last_stats(&looked, &compared);
    dbg_log("keyboard: swipe of %d points -> %s (%s, %s) - %d words compared of %d, %.1f ms",
            s_np, n ? kbm_word(out[0]) : "nothing", n > 1 ? kbm_word(out[1]) : "-", n > 2 ? kbm_word(out[2]) : "-", compared, looked, ms);
    if (!n) return;
    undo_point(0);
    if (has_sel()) { int a, b; sel_range(&a, &b); del_range(a, b); }   /* a swipe over a selection replaces it */
    if (s_cur > 0 && s_text[s_cur - 1] != ' ' && s_text[s_cur - 1] != '(' && s_text[s_cur - 1] != '"') put(" ");
    char cw[KBM_MAXW + 1]; cased(kbm_word(out[0]), caps_now(), cw);
    s_swStart = s_cur; put(cw); s_swLen = (int)strlen(cw);
    if (s_cur < s_len && is_wc(s_text[s_cur])) { put(" "); s_cur--; }   /* swiped into the middle of text: keep words apart */
    if (s_lrHeld) s_lrUsed = 1; else if (s_shift == 1) s_shift = 0;
    s_nalt = n < 8 ? n : 8; for (int i = 0; i < s_nalt; i++) s_alt[i] = out[i];
    s_altPick = 0; s_sugMode = 1; suggest(); ensure_visible();
    snd_play(SND_SNAP);
}

/* ---------------------------------------------------------------- text layout: wrapped lines, cursor <-> position */
#define MAX_LINES 64
typedef struct { float x, y, w, h, sc, lh; int first, n; int start[MAX_LINES + 1]; } Box;
static Box s_bot = { 10, 6, 246, 32, 0.5f, 16.0f, 0, 0, { 0 } };       /* in the text bar: 2 lines, scrolls */
static Box s_top = { 12, 30, 376, 202, 0.6f, 19.0f, 0, 0, { 0 } };     /* on the top screen when expanded */
static float s_cw[96];                                             /* character widths at scale 1 (measured once) */
static const int s_expand = 0;                                     /* (the text on the top screen: its button was removed) */

static float cw(char c) { return (c >= 32 && c < 127) ? s_cw[c - 32] : s_cw[0]; }
/* the width of the character starting at s_text[i] (a UTF-8 character's later bytes: 0), other letters measured once */
static struct { unsigned cp; float w; } s_cwu[160]; static int s_ncwu;
static float cwAt(int i)
{
    unsigned char c = (unsigned char)s_text[i];
    if (s_private == 2) return is_cont((char)c) ? 0 : cw('*');
    if (c < 0x80) return cw((char)c);
    if (is_cont((char)c)) return 0;
    unsigned cp = u8dec(s_text + i);
    for (int k = 0; k < s_ncwu; k++) if (s_cwu[k].cp == cp) return s_cwu[k].w;
    char b[5]; u8enc(cp, b);
    C2D_TextBuf tb = C2D_TextBufNew(8); C2D_Text t; C2D_TextParse(&t, tb, b);
    float w = 0; C2D_TextGetDimensions(&t, 1, 1, &w, NULL); C2D_TextBufDelete(tb);
    if (w <= 0) w = s_cw['a' - 32];
    if (s_ncwu < 160) { s_cwu[s_ncwu].cp = cp; s_cwu[s_ncwu].w = w; s_ncwu++; }
    return w;
}
static void measure_chars(void)
{
    C2D_TextBuf b = C2D_TextBufNew(64);
    for (int c = 33; c < 127; c++) {
        char s[2] = { (char)c, 0 }; C2D_Text t; C2D_TextBufClear(b); C2D_TextParse(&t, b, s);
        float w = 0; C2D_TextGetDimensions(&t, 1, 1, &w, NULL); s_cw[c - 32] = w;
    }
    { C2D_Text t; float w1 = 0, w2 = 0; C2D_TextBufClear(b); C2D_TextParse(&t, b, "a a"); C2D_TextGetDimensions(&t, 1, 1, &w1, NULL);
      C2D_TextBufClear(b); C2D_TextParse(&t, b, "aa"); C2D_TextGetDimensions(&t, 1, 1, &w2, NULL); s_cw[0] = w1 - w2 > 2 ? w1 - w2 : 8; }
    C2D_TextBufDelete(b);
}
static void wrap(Box* B)                                           /* whole words onto lines that fit */
{
    int n = 0, i = 0; B->start[0] = 0;
    while (i < s_len && n < MAX_LINES) {
        float w = 0; int j = i, lastSp = -1;
        while (j < s_len) { float c = cwAt(j) * B->sc; if (w + c > B->w && j > i) break; w += c; if (s_text[j] == ' ') lastSp = j; j++; }
        if (j < s_len && lastSp >= i) j = lastSp + 1;              /* break after the last space that fit */
        B->start[++n] = j; i = j;
    }
    if (n == 0 || (s_len > 0 && s_text[s_len - 1] == ' ' && 0)) n = n ? n : 1;
    if (n == 0) { n = 1; B->start[1] = 0; }
    B->n = n;
}
static int line_of(Box* B, int pos) { for (int l = 0; l < B->n; l++) if (pos < B->start[l + 1] || l == B->n - 1) return l; return 0; }
static float x_of(Box* B, int pos) { int l = line_of(B, pos); float x = 0; for (int i = B->start[l]; i < pos && i < s_len; i++) x += cwAt(i) * B->sc; return x; }
static int pos_at(Box* B, float x, float y)                        /* the character gap nearest a point */
{
    int l = B->first + (int)floorf((y - B->y) / B->lh); if (l < 0) l = 0; if (l >= B->n) l = B->n - 1;
    int a = B->start[l], e = (l == B->n - 1) ? s_len : B->start[l + 1];
    if (l < B->n - 1 && e > a && s_text[e - 1] == ' ') e--;        /* not past a line's last space */
    float px = x - B->x, acc = 0;
    for (int i = a; i < e; i++) { if (is_cont(s_text[i])) continue; float c = cwAt(i) * B->sc; if (px < acc + c / 2) return i; acc += c; }
    return e;
}
static void ensure_visible(void)
{
    Box* bs[2] = { &s_bot, &s_top };
    for (int k = 0; k < 2; k++) {
        Box* B = bs[k]; wrap(B);
        int vis = (int)(B->h / B->lh); if (vis < 1) vis = 1;
        int l = line_of(B, s_cur);
        if (l < B->first) B->first = l;
        if (l >= B->first + vis) B->first = l - vis + 1;
        if (B->first > B->n - vis) B->first = B->n - vis;
        if (B->first < 0) B->first = 0;
    }
}
static void select_word_at(int p)
{
    int a = p, b = p; while (a > 0 && is_wcu(s_text[a - 1])) a--; while (b < s_len && is_wcu(s_text[b])) b++;
    if (b > a) { s_anchor = a; s_cur = b; }
}
static void load_settings(void) {}

static void shift_tap(void)                                        /* once = next letter capital, twice (nothing typed between) = caps lock, again = off */
{
    double now = osGetTime() / 1000.0;
    /* off -> next letter capital -> (tapped again before any key) caps lock -> off; no time limit */
    s_shift = (s_shift == 1 && s_shiftFresh) ? 2 : s_shift ? 0 : 1;
    s_shiftFresh = 1;
    s_shiftT = now;
}

static void press_key(int ki)
{
    if (ki < 0) return;
    Key* k = &s_key[s_page][ki];
    switch (k->type) {
    case K_CHAR:  type_utf8(k->s); break;
    case K_SPACE: type_char(' '); break;
    case K_SHIFT: shift_tap(); break;
    case K_PAGE:  s_page = k->c; break;
    case K_ENTER: kb_send(); break;
    }
}

/* ---------------------------------------------------------------- open / input */
static int s_owner;                               /* Build 100: who opened it (0 = the chat); only they get the text */
void kb_open(const char* hint, int maxLen) { kb_open_for(hint, maxLen, 0); }
void kb_open_for(const char* hint, int maxLen, int owner)
{
    s_owner = owner;
    snprintf(s_hint, sizeof(s_hint), "%s", hint ? hint : "");
    s_max = maxLen > 0 && maxLen < KB_MAX ? maxLen : KB_MAX;
    s_len = 0; s_text[0] = 0; s_cur = 0; s_anchor = -1; s_bot.first = s_top.first = 0; s_nu = s_nr = 0; s_lastKind = 0; s_page = 0; s_shift = 0; s_down = 0; s_np = 0; s_swStart = -1; s_sugMode = 0; s_nsug = 0;
    s_result = 0; s_open = 1; s_trail = 0; s_private = 0;
    dbg_log("keyboard: open (%s)", s_hint);
}

int kb_active(void) { return s_open; }
const char* kb_text(void) { return s_text; }

int kb_result(char* out, int size) { return kb_result_for(0, out, size); }
int kb_result_for(int owner, char* out, int size)
{
    if (owner != s_owner) return 0;
    int r = s_result; s_result = 0;
    if (r == 1 && out) snprintf(out, size, "%s", s_sent);
    return r;
}

void kb_input(u32* down, u32* held, const touchPosition* tp)
{
    if (!s_open) return;
    u32 d = *down, h = *held; *down = 0; *held = 0;                /* while open, nothing else gets buttons or touches */
    double now = osGetTime() / 1000.0; float dt = s_lastT ? (float)(now - s_lastT) : 0; s_lastT = now; if (dt > 0.1f) dt = 0.1f;
    if (s_trail > 0) s_trail -= dt * 4.0f;
    if (d & KEY_A) { kb_send(); snd_scratch(-1); return; }
    /* L / R: a tap = shift (on release); held while deleting = whole words (like Ctrl + Backspace) */
    int lr = (h & (KEY_L | KEY_R)) != 0;
    if (d & (KEY_L | KEY_R)) s_lrUsed = 0;
    if (s_lrHeld && !lr && !s_lrUsed) { shift_tap(); snd_play(SND_KEY_SOFT); }
    s_lrHeld = lr; s_wordDel = lr;
    if (d & KEY_ZR) { s_page = (s_page + 1) % PG_N; snd_play(SND_KEY_SOFT); }       /* ZR / ZL: the next / previous page of keys */
    if (d & KEY_ZL) { s_page = (s_page + PG_N - 1) % PG_N; snd_play(SND_KEY_SOFT); }
    if (d & KEY_B) { backspace(); snd_play(SND_KEY_SOFT); s_backT = -0.40f; }
    else if (h & KEY_B) { s_backT += dt; while (s_backT > 0.06f) { backspace(); snd_play(SND_KEY_SOFT); s_backT -= 0.06f; } }
    if ((d & KEY_X) && s_len) {                                      /* STREDS: X = clear it all (undo brings it back) */
        undo_point(0); s_len = 0; s_text[0] = 0; s_cur = 0; s_anchor = -1; s_lastKind = 0; edited(); snd_play(SND_KEY_SOFT);
    }
    float x = tp->px, y = tp->py, scr = -1;                       /* scr: stylus movement for the pen sound, -1 = not swiping */
    if (d & KEY_TOUCH) {
        s_down = 1; s_np = 0; s_swiping = 0; s_press = -1;
        s_pts[s_np].x = x; s_pts[s_np].y = y; s_np++;
        if (y < TEXT_H) {
            if (x >= BTN_X) { s_zone = y < 22 ? (x < 288 ? 10 : 11) : 13; snd_play(SND_KEY_SOFT); }   /* 10 undo 11 redo 13 cancel */
            else { s_zone = 3; s_tMode = 0; s_tDownT = now; s_tScroll0 = s_bot.first; }
        }
        else if (y < SUG_Y + SUG_H) { s_zone = 1; snd_play(SND_KEY_SOFT); }
        else {
            s_zone = 0; s_press = hit(x, y);
            if (s_press >= 0) snd_play(s_key[s_page][s_press].type == K_CHAR ? SND_KEY : SND_KEY_SOFT);
            if (s_press >= 0 && s_key[s_page][s_press].type == K_BACK) { backspace(); s_backT = -0.40f; }   /* at once; holding repeats */
        }
    } else if ((h & KEY_TOUCH) && s_down) {
        KbmPt* last = &s_pts[s_np - 1];
        float mv = hypotf(x - last->x, y - last->y);
        if (mv >= 1.0f && s_np < 512) { s_pts[s_np].x = x; s_pts[s_np].y = y; s_np++; }
        if (!s_private && !s_swiping && s_zone == 0 && s_page == 0 && s_press >= 0 && s_key[0][s_press].type == K_CHAR &&
            s_key[0][s_press].c >= 'a' && s_key[0][s_press].c <= 'z' && hypotf(x - s_pts[0].x, y - s_pts[0].y) > 14.0f) s_swiping = 1;
        if (s_zone == 3) {
            float dx = x - s_pts[0].x, dy = y - s_pts[0].y;
            if (s_tMode == 0) {
                if (fabsf(dy) > 6 || fabsf(dx) > 10) s_tMode = 1;                       /* moved first: scroll */
                else if (now - s_tDownT > 0.35) {                                       /* held still: select from here */
                    s_tMode = 2; s_anchor = s_cur = pos_at(&s_bot, s_pts[0].x, s_pts[0].y); snd_play(SND_KEY_SOFT);
                }
            }
            if (s_tMode == 1) {
                int f = s_tScroll0 - (int)lroundf(dy / s_bot.lh), vis = (int)(s_bot.h / s_bot.lh);
                if (f > s_bot.n - vis) f = s_bot.n - vis;
                if (f < 0) f = 0;
                s_bot.first = f;
            } else if (s_tMode == 2) {
                static double lastAuto;                                                 /* dragging past the edge scrolls */
                if (now - lastAuto > 0.12) {
                    if (y < s_bot.y && s_bot.first > 0) { s_bot.first--; lastAuto = now; }
                    else if (y > s_bot.y + s_bot.h && s_bot.first < s_bot.n - (int)(s_bot.h / s_bot.lh)) { s_bot.first++; lastAuto = now; }
                }
                s_cur = pos_at(&s_bot, x, y);
            }
        }
        if (s_swiping) { scr = mv; s_trail = 1; }
        else if (s_zone == 0) {
            int k = hit(x, y);
            if (k != s_press && k >= 0) { s_press = k; snd_play(s_key[s_page][k].type == K_CHAR ? SND_KEY : SND_KEY_SOFT); }   /* slid onto another key */
            if (s_press >= 0 && s_key[s_page][s_press].type == K_BACK) { s_backT += dt; while (s_backT > 0.06f) { backspace(); snd_play(SND_KEY_SOFT); s_backT -= 0.06f; } }
        }
    } else if (!(h & KEY_TOUCH) && s_down) {                       /* lifted (the touch position reads 0,0 now: use the last point) */
        s_down = 0;
        KbmPt e = s_pts[s_np - 1];
        if (s_swiping) finish_swipe();
        else if (s_zone == 0) { int k = hit(e.x, e.y); if (k >= 0 && s_key[s_page][k].type != K_BACK) press_key(k); }   /* keys act on release (backspace did on touch) */
        else if (s_zone == 1) pick((int)(e.x / (320.0f / 3)));
        else if (s_zone == 3) {
            if (s_tMode == 0) {                                                         /* a tap: cursor here; twice = the word */
                int p = pos_at(&s_bot, s_pts[0].x, s_pts[0].y);
                if (now - s_lastTapT < 0.35 && abs(p - s_lastTapPos) <= 1) select_word_at(p);
                else { s_cur = p; s_anchor = -1; }
                s_lastTapT = now; s_lastTapPos = p; snd_play(SND_KEY_SOFT);
            }
            s_swStart = -1; s_sugMode = 0; suggest(); s_lastKind = 0;
        }
        else if (s_zone >= 10 && e.y < TEXT_H && e.x >= BTN_X && (e.y < 22 ? (e.x < 288 ? 10 : 11) : 13) == s_zone) {
            if (s_zone == 10) do_undo();
            else if (s_zone == 11) do_redo();
            else { s_open = 0; s_result = -1; snd_scratch(-2); dbg_log("keyboard: cancelled"); }
        }
        s_press = -1;
    }
    snd_scratch(scr);                                             /* every frame: the pen sound glides, never cuts */
}

/* ---------------------------------------------------------------- drawing */
static void text(const char* s, float x, float y, float sc, u32 col, int flags)
{
    C2D_Text t; C2D_TextParse(&t, s_tb, s); C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | flags, x, y, 0.5f, sc, sc, col);
}
static float twidth(const char* s, float sc) { C2D_Text t; C2D_TextParse(&t, s_tb, s); float w = 0; C2D_TextGetDimensions(&t, sc, sc, &w, NULL); return w; }

/* a box of wrapped text: the visible lines, the selection behind them, the blinking cursor */
static void draw_block(Box* B, C2D_TextBuf tb)
{
    wrap(B);
    int vis = (int)(B->h / B->lh); if (vis < 1) vis = 1;
    if (B->first > B->n - vis) B->first = B->n - vis;
    if (B->first < 0) B->first = 0;
    if (!s_len) { C2D_Text t; C2D_TextParse(&t, tb, s_hint); C2D_TextOptimize(&t);
                  C2D_DrawText(&t, C2D_WithColor, B->x, B->y, 0.5f, B->sc, B->sc, C2D_Color32(120, 130, 150, 255)); }
    int sa = -1, sb = -1; if (has_sel()) sel_range(&sa, &sb);
    for (int l = B->first; l < B->n && l < B->first + vis; l++) {
        int a = B->start[l], e = l == B->n - 1 ? s_len : B->start[l + 1];
        float y = B->y + (l - B->first) * B->lh;
        if (sa >= 0 && sb > a && sa < e) {                       /* the selected part of this line */
            int x0 = sa > a ? sa : a, x1 = sb < e ? sb : e; float px0 = 0, px1 = 0;
            for (int i = a; i < x1; i++) { float c = cwAt(i) * B->sc; if (i < x0) px0 += c; px1 += c; }
            C2D_DrawRectSolid(B->x + px0, y + 1, 0.5f, px1 - px0, B->lh - 1, C2D_Color32(60, 100, 180, 230));
        }
        char buf[KB_MAX + 1]; int n = e - a; if (n > KB_MAX) n = KB_MAX; memcpy(buf, s_text + a, n); buf[n] = 0;
        if (s_private == 2) { int w = 0; for (int i = 0; i < n; i++) if (!is_cont(buf[i])) buf[w++] = '*'; buf[w] = 0; }
        C2D_Text t; C2D_TextParse(&t, tb, buf); C2D_TextOptimize(&t);
        C2D_DrawText(&t, C2D_WithColor, B->x, y, 0.5f, B->sc, B->sc, C2D_Color32(235, 240, 250, 255));
    }
    int cl = line_of(B, s_cur);
    if (!has_sel() && cl >= B->first && cl < B->first + vis && (((int)(osGetTime() / 500)) & 1 || s_down))
        C2D_DrawRectSolid(B->x + x_of(B, s_cur), B->y + (cl - B->first) * B->lh + 1, 0.5f, 1.5f, B->lh - 2, C2D_Color32(140, 190, 255, 255));
    if (B->n > vis) {                                            /* a thin scroll bar */
        float h = B->h * vis / B->n, y = B->y + (B->h - h) * B->first / (float)(B->n - vis);
        C2D_DrawRectSolid(B->x + B->w + 2, y, 0.5f, 2, h, C2D_Color32(90, 110, 150, 255));
    }
}

static C2D_TextBuf s_tbTop;
void kb_draw_top(int eye)
{
    (void)eye;
    if (!s_open || !s_expand) return;
    if (!s_tbTop) s_tbTop = C2D_TextBufNew(1024);
    C2D_TextBufClear(s_tbTop);
    draw_rrect(4, 4, 392, 232, 8, C2D_Color32(14, 18, 28, 238));
    char head[96]; snprintf(head, sizeof(head), "%s  \xc2\xb7  %d / %d  \xc2\xb7  X clears", s_hint, s_len, s_max);
    C2D_Text t; C2D_TextParse(&t, s_tbTop, head); C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, 14, 9, 0.5f, 0.42f, 0.42f, C2D_Color32(130, 145, 170, 255));
    C2D_DrawRectSolid(12, 26, 0.5f, 376, 1, C2D_Color32(44, 52, 70, 255));
    draw_block(&s_top, s_tbTop);
}

void kb_draw_bottom(void)
{
    if (!s_open || !s_tb) return;
    C2D_TextBufClear(s_tb);
    C2D_DrawRectSolid(0, 0, 0.5f, 320, 240, C2D_Color32(12, 15, 22, 255));
    /* the text bar: wrapped lines (scrolls), the selection, the cursor; buttons on the right */
    draw_rrect(4, 4, 312, TEXT_H - 8, 6, C2D_Color32(28, 33, 46, 255));
    draw_block(&s_bot, s_tb);
    {   const char* lab[3] = { "undo", "redo", "x" };
        int ok[3] = { s_nu > 0, s_nr > 0, 1 }, zone[3] = { 10, 11, 13 };
        for (int i = 0; i < 3; i++) {
            float bx = BTN_X + 2 + (i == 1) * 28, by = 5 + (i == 2) * 17, bw = i == 2 ? 54 : 26;
            int pressed = s_down && s_zone == zone[i];
            u32 bg = i == 2 ? C2D_Color32(64, 40, 46, 255) : C2D_Color32(40, 47, 64, 255);
            if (pressed) bg = C2D_Color32(86, 106, 146, 255);
            draw_rrect(bx, by, bw, 15, 4, bg);
            text(lab[i], bx + bw / 2, by + 1, 0.36f, ok[i] ? C2D_Color32(225, 232, 244, 255) : C2D_Color32(110, 118, 134, 255), C2D_AlignCenter);
        }
    }
    /* suggestions */
    for (int i = 0; i < 3; i++) {
        float sx = i * (320.0f / 3);
        if (i) C2D_DrawRectSolid(sx, SUG_Y + 5, 0.5f, 1, SUG_H - 10, C2D_Color32(50, 58, 76, 255));
        if (i < s_nsug) {
            char cw[KBM_MAXW + 1];
            int cap = (s_sugMode == 2 && word_start() < s_cur && s_text[word_start()] >= 'A' && s_text[word_start()] <= 'Z') || (s_sugMode == 3 && sentence_start(s_cur));
            if (s_sugMode == 1 && s_swStart >= 0) cap = s_text[s_swStart] >= 'A' && s_text[s_swStart] <= 'Z';
            cased(kbm_word(s_sug[i]), cap, cw);
            int strong = s_sugMode == 1 ? i == s_altPick : i == 0;
            text(cw, sx + 53, SUG_Y + 5, strong ? 0.56f : 0.5f, strong ? C2D_Color32(255, 255, 255, 255) : C2D_Color32(170, 180, 200, 255), C2D_AlignCenter);
        }
    }
    /* keys */
    for (int i = 0; i < s_nkey[s_page]; i++) {
        Key* k = &s_key[s_page][i];
        int pressed = s_down && s_zone == 0 && i == s_press && !s_swiping;
        u32 bg = pressed ? C2D_Color32(86, 106, 146, 255) : k->type == K_CHAR ? C2D_Color32(42, 49, 66, 255) : C2D_Color32(30, 35, 48, 255);
        if (k->type == K_SHIFT && s_shift) bg = s_shift == 2 ? C2D_Color32(70, 120, 200, 255) : C2D_Color32(56, 80, 120, 255);
        if (k->type == K_ENTER) bg = pressed ? C2D_Color32(90, 160, 120, 255) : C2D_Color32(46, 104, 78, 255);
        draw_rrect(k->x + 1.5f, k->y + 2, k->w - 3, k->h - 4, 5, bg);
        char lab[12]; snprintf(lab, sizeof(lab), "%s", k->label);
        if (k->type == K_CHAR && caps_now()) u8enc(upper_cp(u8dec(k->s)), lab);
        float sc = k->type == K_CHAR ? (k->w < 30 ? 0.56f : 0.62f) : k->w < 40 ? 0.4f : 0.46f;
        text(lab, k->x + k->w / 2, k->y + (k->type == K_CHAR ? 9 : 12), sc, C2D_Color32(230, 236, 246, 255), C2D_AlignCenter);
    }
    /* the key under the stylus, shown bigger above it (you can see what you pressed under the stylus tip) */
    if (s_down && s_zone == 0 && !s_swiping && s_press >= 0 && s_key[s_page][s_press].type == K_CHAR) {
        Key* k = &s_key[s_page][s_press]; float bx = k->x + k->w / 2 - 22, by = k->y - 46;
        if (bx < 2) bx = 2;
        if (bx > 274) bx = 274;
        draw_rrect(bx, by, 44, 48, 8, C2D_Color32(98, 120, 164, 255));
        char lab[5]; u8enc(caps_now() ? upper_cp(u8dec(k->s)) : u8dec(k->s), lab);
        text(lab, bx + 22, by + 6, 0.95f, C2D_Color32(255, 255, 255, 255), C2D_AlignCenter);
    }
    /* the swipe trail: newest part brightest, fading behind the stylus and after it lifts */
    if ((s_swiping || s_trail > 0) && s_np > 1) {
        float f = s_down ? 1.0f : (s_trail > 0 ? s_trail : 0);
        int from = s_np > 90 ? s_np - 90 : 0;
        for (int i = from + 1; i < s_np; i++) {
            float age = (float)(i - from) / (s_np - from);
            u8 a = (u8)(230 * age * f);
            C2D_DrawLine(s_pts[i - 1].x, s_pts[i - 1].y, C2D_Color32(120, 190, 255, a), s_pts[i].x, s_pts[i].y, C2D_Color32(120, 190, 255, a), 2.0f + 3.0f * age, 0.6f);
        }
        if (s_down) draw_glow(s_pts[s_np - 1].x, s_pts[s_np - 1].y, 7, 150, 210, 255, 200);
    }
}

/* STREDS: close it from outside (B on an empty text), as the x button does */
void kb_cancel(void)
{
    if (!s_open) return;
    s_open = 0; s_result = -1; snd_scratch(-2);
}

void kb_set_private(int mode) { s_private = mode; }

void kb_set_text(const char* t)  /* STREDS: start with this text (cursor at its end) */
{
    if (!s_open || !t) return;
    snprintf(s_text, (size_t)s_max + 1 < sizeof(s_text) ? (size_t)s_max + 1 : sizeof(s_text), "%s", t);
    s_len = (int)strlen(s_text); s_cur = s_len; s_anchor = -1;
}
