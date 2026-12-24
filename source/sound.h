// Short menu sounds, made at start-up (no sound files). They play on their own
// DSP channel, so they never disturb the player's audio (channel 0).
#pragma once

namespace sound {

enum class Fx { Move, Select, Back, Tab, Error, Intro, Count };

void init();  // after Player::initAudio()
void exit();
void setEnabled(bool on);
void play(Fx fx);

}  // namespace sound
