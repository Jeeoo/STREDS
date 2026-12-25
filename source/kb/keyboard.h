#pragma once
/* The keyboard: our own, on the touch screen, replacing the system keyboard everywhere. Tap keys as usual, or swipe
   a word in one stroke - the stylus leaves a trail and the word is guessed from its path (kbmatch.c). Suggestions
   above the keys: the words a swipe could have meant, or words that complete what you are typing, or the word that
   usually comes next. It learns the words you use (keyboard_*.txt in the app's folder). Sounds: a tactile click per
   key, a snap when a swiped word lands, a pen-on-paper sound only while the stylus moves. Buttons while it is open:
   A = send, B = backspace (hold to repeat), L / R = shift (tap; twice = caps lock), L / R held while deleting =
   whole words, ZL / ZR = letters <-> symbols. Text bar: tap = cursor, double tap = word, hold + drag = select
   (typing / deleting replaces it), drag = scroll; buttons undo, redo, top (show the text on the top screen), x =
   cancel. */
#include <3ds.h>

#ifdef __cplusplus
extern "C" {
#endif

void kb_init(void);                              /* loads romfs:/kb/words.bin and what it learned */
void kb_exit(void);                              /* saves what it learned */
void kb_open(const char* hint, int maxLen);      /* shows it (empty text) */
int  kb_active(void);
void kb_input(u32* down, u32* held, const touchPosition* touch);   /* while open: takes all buttons and touches */
void kb_draw_bottom(void);                       /* draws it over the whole touch screen (call last) */
void kb_draw_top(int eye);                       /* (draws nothing: the top-screen copy was removed) */
int  kb_result(char* out, int size);
/* Build 100: the same for someone else than the chat (owner 1 = the creator's "Go to") */
void kb_open_for(const char* hint, int maxLen, int owner);
int  kb_result_for(int owner, char* out, int size);             /* 1 = sent (text in out), -1 = cancelled, 0 = nothing yet; once */
const char* kb_text(void);                        /* what is typed right now */
void kb_cancel(void);                             /* STREDS: closes it (result -1) */
/* STREDS, after kb_open_for: 1 = an address or link (no capitals by itself, no swiping or suggestions, nothing learned),
   2 = a password (that, and shown as stars) */
void kb_set_private(int mode);
void kb_set_text(const char* t);                  /* STREDS: start with this text (after kb_open) */

#ifdef __cplusplus
}
#endif
