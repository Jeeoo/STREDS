#pragma once
#ifdef __cplusplus
extern "C" {
#endif
/* Swipe typing and word suggestions for the keyboard. Plain C, no 3DS calls: the same file is built on the PC for
   accuracy tests (tools/kbtest) and on the 3DS. Dictionary: romfs:/kb/words.bin (tools/kbdict.py; words + how common
   each is, wordfreq data, CC-BY-SA 4.0). Swipe: the stylus path is compared with each likely word's ideal path (the
   line through its letters' key centres) - by where it lies on the keyboard and by its shape - and weighed by how
   common the word is and how often you have used it. Only words that start near where the swipe starts and end near
   where it ends, and whose letters the swipe passes close to in order, are compared at all (a few hundred at most).
   */
#include <stdint.h>

#define KBM_MAXW   24          /* longest word */
#define KBM_NS     32          /* points a path is resampled to */

typedef struct { float x, y; } KbmPt;

int   kbm_load(const uint8_t* data, uint32_t size);               /* returns the number of words (0 = failed) */
void  kbm_free(void);
void  kbm_set_keys(const KbmPt centre[26], float keyW, float keyH); /* letter key centres a..z, key size (pixels) */
int   kbm_count(void);
const char* kbm_word(int i);
int   kbm_find(const char* w);                                     /* index or -1 */
int   kbm_add(const char* w);                                      /* a new word (you typed it): index, or -1 */
void  kbm_use(int i, int n);                                       /* you used word i n more times (learning) */
int   kbm_uses(int i);
int   kbm_offensive(int i);
/* best words for a swipe: n points (pixels, in the order drawn). Fills up to max indexes, best first; returns how many */
int   kbm_swipe(const KbmPt* pts, int n, int* out, float* score, int max);
/* most likely words starting with prefix (letters only, any case), best first */
int   kbm_complete(const char* prefix, int* out, int max);
/* statistics of the last kbm_swipe: words looked at, words fully compared, microseconds are measured by the caller */
void  kbm_last_stats(int* looked, int* compared);

#ifdef __cplusplus
}
#endif
