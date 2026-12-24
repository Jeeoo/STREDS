// Which pictures a slow decoder leaves out so that the others come on time (H.264 in software: the Old 3DS at 360p,
// the New 3DS at 480p).
//
#pragma once
#include <algorithm>

// H.264: no other picture is made from this one (its first slice says so). lengthBytes: how many bytes say how long each
// unit is (MP4), 0: start codes instead (TS).
inline bool sparePicture(const unsigned char* d, int n, int lengthBytes) {
    int at = 0;
    while (at + lengthBytes < n) {
        unsigned len = 0;
        if (lengthBytes) {
            for (int k = 0; k < lengthBytes; ++k) len = len << 8 | d[at + k];
            at += lengthBytes;
            if (!len || len > (unsigned)(n - at)) return false;
        } else {
            while (at + 3 < n && !(d[at] == 0 && d[at + 1] == 0 && d[at + 2] == 1)) ++at;
            at += 3;
            if (at >= n) return false;
        }
        const int type = d[at] & 31;
        if (type >= 1 && type <= 5) return type == 1 && !(d[at] & 0x60);
        at += len;
    }
    return false;
}

class KeepUp {
public:
    void reset() { strained_ = false, owed_ = 0; }
    // A picture about to go to the decoder. lead: seconds until it has to be on screen. spare: no other picture is made
    // from it. room: how many seconds of pictures fit in the bank. True: leave it out.
    bool leaveOut(double lead, bool spare, double room) {
        // (a bank that's full enough, or full: everything again)
        if (lead > std::min(0.8, room * 0.85)) strained_ = false, owed_ = 0;
        const double low = std::min(0.15, room * 0.45), high = std::min(0.6, room * 0.8);
        if (lead < low) strained_ = true;
        if (!spare || !strained_) return false;
        // Between low and high: a share of them, the more the closer it is. Where that settles, the pictures left out
        // are as evenly spread as they can be.
        owed_ += std::max(0.0, std::min(1.0, (high - lead) / (high - low)));
        if (owed_ < 1) return false;
        owed_ -= 1;
        return true;
    }
    bool strained() const { return strained_; }

private:
    bool strained_ = false;  // it fell short, and hasn't had a comfortable bank since
    double owed_ = 0;
};
