#pragma once
// The app's log (on the SD card and in Settings > View the log), the freeze watchman, the touch screen as the app
// sees it (turned, the pointer), and the console type.
#include <vector>
#include <3ds.h>
#include <citro2d.h>

#include <functional>
#include <string>

namespace applog {

void start(bool enabled);  // after the network is up
void stop();     // the server; the log goes on
void stopLog();  // quitting, last: the log written out and closed
bool running();

// Log lines go to APP_DIR/log.txt.
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
std::vector<std::string> recentLog(size_t n);  // the last n lines (the app's log viewer)
// Waits (up to 3 s) until everything logged so far is on the SD card: before a step that may take the app down.
void flushNow();
// Milliseconds the log writer has spent writing to the SD card, all told (each 1 s hardware decoder stall in a long
// video came with a ~1 s card write; the player's lines say how busy the card was that second).
unsigned cardBusyMs();

// Freeze watchman: the main loop names the step it is in and
// counts frames; with no new frame for 3 s the stuck step goes into the log.
void step(const char* name);  // a string literal (or a static buffer that stays as it is during the step)
void frameDone();

// Instead of hidTouchRead: the touch as the app sees it (turned; the pointer's press).
void readTouch(touchPosition& t);
// The cursor's press (main.cpp, Settings > Navigation): while on, readTouch answers with (x, y), as the app sees
// the bottom screen (already turned).
// (x, y) may lie off the bottom screen (the cursor held on the top one, or dragged over to it): readTouch gives it
// held to the screen's edges, touchExact as it is.
void fakeTouch(bool on, float x = 0, float y = 0);
// The touch as readTouch gives it, but the cursor's exactly (beyond the bottom screen's edges too).
void touchExact(float& x, float& y);
// The app turned (main.cpp s_rot: 0, 1 left, 3 right): the touch screen's points are given as turned, 240 x 320
void setTouchTurn(int rot);

// Main loop, before it touches the buttons or the screens: waits here for ever once abort() ends the app.
void parkIfEnding();
// An Old 3DS.
bool oldConsole();

}  // namespace applog
