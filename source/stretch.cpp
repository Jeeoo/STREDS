#include "stretch.h"

#include <algorithm>
#include <cmath>
#include <cstring>

void Stretch::reset(int sampleRate) {
    sr_ = sampleRate > 0 ? sampleRate : 44100;
    seq_ = sr_ * 40 / 1000;  // a piece
    ovl_ = sr_ * 10 / 1000;  // its cross-fade into the last
    win_ = sr_ * 12 / 1000;  // how far either way it may move to fit
    fifo_.clear();
    tail_.clear();
    tailMono_.clear();
    haveTail_ = false;
    fifoPts_ = -1;
    ipF_ = 0;
    tailEnd_ = 0;
    out.clear();
    outPts = -1;
    outRate = 1.0;
}

void Stretch::append(const int16_t* p, int frames, double pts, double rate) {
    if (frames <= 0) return;
    if (out.empty()) outPts = pts;
    outRate = rate;
    out.insert(out.end(), p, p + frames * 2);
}

bool Stretch::feed(const int16_t* in, int frames, double pts, double rate) {
    const bool one = std::fabs(rate - 1.0) < 0.004;
    if (one && !holding()) return false;
    if (one) {  // speed 1 again: what's held, then these as they are
        drain();
        append(in, frames, pts, 1.0);
        return true;
    }
    if (fifo_.empty()) fifoPts_ = pts, ipF_ = 0;
    fifo_.insert(fifo_.end(), in, in + frames * 2);
    process(rate);
    return true;
}

void Stretch::drain() {
    int from = (int)ipF_;
    if (haveTail_) {
        append(tail_.data(), ovl_, fifoPts_ + (tailEnd_ - ovl_) / (double)sr_, 1.0);
        from = tailEnd_;
    }
    const int frames = (int)fifo_.size() / 2;
    if (from < frames) append(&fifo_[from * 2], frames - from, fifoPts_ + from / (double)sr_, 1.0);
    fifo_.clear();
    tail_.clear();
    haveTail_ = false;
    ipF_ = 0;
    tailEnd_ = 0;
}

// Where near ip the next piece best continues the last one's tail: the most alike (normalised correlation of the
// two channels' sum, every 4th sample, every 4th offset, then the offsets either side of the best).
int Stretch::bestOffset(int ip) {
    const int kmin = std::max(-win_, -ip), kmax = win_;
    const int m = (int)tailMono_.size();
    auto score = [&](int k) {
        const int16_t* s = &fifo_[(ip + k) * 2];
        int64_t corr = 0, energy = 0;
        for (int j = 0; j < m; ++j) {
            const int32_t f = ((int32_t)s[8 * j] + s[8 * j + 1]) >> 4;
            corr += (int64_t)tailMono_[j] * f;
            energy += (int64_t)f * f;
        }
        return (float)corr / sqrtf((float)energy + 1.0f);
    };
    int best = 0;
    float bestScore = -1e30f;
    for (int k = kmin; k <= kmax; k += 4) {
        const float v = score(k);
        if (v > bestScore) bestScore = v, best = k;
    }
    const int lo = std::max(kmin, best - 3), hi = std::min(kmax, best + 3);
    for (int k = lo; k <= hi; ++k) {
        if (k == best) continue;
        const float v = score(k);
        if (v > bestScore) bestScore = v, best = k;
    }
    return best;
}

void Stretch::process(double rate) {
    const int S = seq_, L = ovl_, W = win_, n = S - L;
    for (;;) {
        const int ip = (int)ipF_;
        if (ip + W + S > (int)fifo_.size() / 2) break;  // (room to search either way and take a whole piece)
        const int s0 = ip + (haveTail_ ? bestOffset(ip) : 0);
        const int16_t* src = &fifo_[s0 * 2];
        const size_t at = out.size();
        if (out.empty()) outPts = fifoPts_ + s0 / (double)sr_;
        outRate = rate;
        out.resize(at + n * 2);
        int16_t* o = &out[at];
        if (haveTail_) {  // cross-fade from the last piece's tail into this one
            for (int j = 0; j < L; ++j) {
                const int a = L - j, b = j;
                o[2 * j] = (int16_t)(((int32_t)tail_[2 * j] * a + (int32_t)src[2 * j] * b) / L);
                o[2 * j + 1] = (int16_t)(((int32_t)tail_[2 * j + 1] * a + (int32_t)src[2 * j + 1] * b) / L);
            }
        } else {
            memcpy(o, src, L * 4);
        }
        memcpy(o + L * 2, src + L * 2, (S - 2 * L) * 4);
        tail_.assign(src + (S - L) * 2, src + S * 2);
        tailEnd_ = s0 + S;
        haveTail_ = true;
        tailMono_.resize(L / 4);
        for (int j = 0; j < (int)tailMono_.size(); ++j) tailMono_[j] = ((int32_t)tail_[8 * j] + tail_[8 * j + 1]) >> 4;
        ipF_ += n * rate;  // (faster: the next piece starts further on in the input than this one's length)
        const int drop = (int)ipF_ - W;  // (kept: the search window before the next piece, and the tail's end)
        if (drop > 0) {
            fifo_.erase(fifo_.begin(), fifo_.begin() + drop * 2);
            ipF_ -= drop;
            tailEnd_ -= drop;
            fifoPts_ += drop / (double)sr_;
        }
    }
}
