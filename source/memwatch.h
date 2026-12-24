#pragma once
// The app's memory (the heap): a spare piece given up when it runs out, and what used it all in the log.
#include <cstddef>
#include <string>

namespace memwatch {

// The first thing in main. A New 3DS sometimes starts the app with a 64 MB app's limit instead of its own 124 MB
// (the crash; seen right after installing with FBI): the installed app then starts itself again, once. May not
// return.
void checkGiven();
// The New 3DS gave the app too little, and starting again didn't help: smaller buffers, videos up to 360p.
bool shortGiven();
// Little memory to work with: every Old 3DS, and shortGiven().
bool tight();
void start();  // once, early: sets the spare piece aside
bool giveSpare();  // the spare piece is given up now (for FFmpeg, whose malloc can't ask for it); false: it's gone
// Room for `more` bytes at the end of s? Makes it, without the app ending when there's none (std::string would).
bool grow(std::string& s, size_t more);
// Main loop: logs the use when it has changed a lot, or when little is left (true: a line was logged); takes the
// spare piece back.
bool tick();
// KB used / left (free inside the heap + never handed out), and the line of /state and crash.txt.
void figures(unsigned& usedKB, unsigned& leftKB);
std::string line();

}  // namespace memwatch
