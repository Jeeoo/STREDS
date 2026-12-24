// Where FFmpeg's decoding threads run (see threads.cpp).
#pragma once

namespace threads {
void init();          // once at start-up: finds the cores the app may use
// Before a video's decoder opens: asks for more of core 1, measures what each core gives and picks the ones that make
// decoding fastest. How many threads (`most` at most) to ask FFmpeg for. endDecoding(): core 1's share as it was.
int prepareDecoding(int most);
void endDecoding();
// The HOME Menu / sleep (main.cpp onApt): background loops park while the app is away, so the app asks nothing of
// the network, the SD card or core 1 while the HOME Menu has the console (HOME froze the console with no video open;
// the poster loaders and the party's network loop kept polling, 50-125 times a second).
void setAway(bool away);
bool away();
void parkWhileAway();  // returns once the app is back (or closing)
}  // namespace threads
