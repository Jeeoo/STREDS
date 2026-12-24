#pragma once
// Speed changes that keep the pitch: WSOLA time stretching of 16-bit stereo. Pieces of the sound (40 ms) are taken
// from the input a little closer together (faster) or further apart (slower) than they are played, each one placed
// where it best continues the last (a search over +-12 ms) and cross-faded into it (10 ms). Integers only, the
// search on every 4th sample: cheap enough for an Old 3DS. At speed 1 it holds nothing: the samples go past it
// untouched.
#include <cstdint>
#include <vector>

class Stretch {
public:
    void reset(int sampleRate);
    // Feeds frames (interleaved L R) whose first is at media time pts (seconds), played at speed rate.
    // At speed 1 with nothing held, returns false and keeps nothing: the caller plays the frames as they are.
    bool feed(const int16_t* in, int frames, double pts, double rate);
    bool holding() const { return haveTail_ || !fifo_.empty(); }
    // At speed 1 again: everything held goes to out (the caller then goes on with the plain samples).
    void drain();
    // The stretched sound ready to play (the caller empties it after each feed / drain), the media time of its first
    // frame and how much media time a played frame stands for (the speed it was made at).
    std::vector<int16_t> out;
    double outPts = -1, outRate = 1.0;

private:
    int sr_ = 44100, seq_ = 0, ovl_ = 0, win_ = 0;
    std::vector<int16_t> fifo_;   // input not used yet (from search start ip - win)
    double fifoPts_ = -1;         // media time of fifo_[0]
    double ipF_ = 0;              // where the next piece starts in fifo_ (frames), before the search moves it
    std::vector<int16_t> tail_;   // the last piece's end, cross-faded into the next
    int tailEnd_ = 0;             // the frame after the tail in fifo_
    bool haveTail_ = false;
    std::vector<int32_t> tailMono_;
    void append(const int16_t* p, int frames, double pts, double rate);
    int bestOffset(int ip);
    void process(double rate);
};
