// Poster cache: a background thread downloads JPEG/PNG posters, decodes them
// with FFmpeg, shrinks them with area averaging and keeps them in a set of
// small GPU textures (least recently used goes first). Shrunk posters are also
// kept on the SD card, so lists show their posters at once next time.
#pragma once
#include <3ds.h>
#include <citro2d.h>

#include <string>
#include <vector>

class PosterCache {
public:
    bool start();
    void stop();

    // Main thread, every frame: the posters wanted, most important first (the
    // ones on screen, then the ones to fetch ahead). Replaces the last list.
    void want(const std::vector<std::string>& urls);
    // Main thread, before drawing: moves a finished poster into a texture.
    void update();
    // Draws the poster fitted into the box (centred) if it is loaded.
    // rect (optional, 4 floats) gets the drawn x, y, w, h.
    bool draw(const std::string& url, float x, float y, float maxW, float maxH, float depth = 0.5f, float* rect = nullptr,
              bool alignLeft = false);
    // Fills the box (cropping the top and bottom of a tall picture), for backgrounds.
    bool drawCover(const std::string& url, float x, float y, float w, float h, float depth);
    // draw() with round corners cut from the picture itself (no masks: whatever is behind shows).
    // drawCover() with round corners cut from the picture.
    bool drawCoverRounded(const std::string& url, float x, float y, float w, float h, float depth, float radius);
    bool drawRounded(const std::string& url, float x, float y, float maxW, float maxH, float depth, float radius,
                     float* rect = nullptr);
    // draw() turned in space about its centre: yaw > 0 turns its face to the right (the left edge
    // comes out), pitch > 0 turns it down (the top edge comes out), radians. parK: extra x per
    // pixel it comes out (stereo depth of the turned picture).
    bool drawTilted(const std::string& url, float x, float y, float maxW, float maxH, float depth, float yaw, float pitch,
                    float parK, float* rect = nullptr, float* corners = nullptr,  // corners: 8 floats, TL TR BR BL
                    float radius = 0);                                            // round corners
    // Loaded and ready to draw.
    bool has(const std::string& url);

    static const int kMaxW = 104, kMaxH = 156;  // largest size kept
    // A url starting "big:" (e.g. "big:" + backdrop url) is kept up to screen size, in one of a
    // few big textures (title pages).
    static const int kBigW = 400, kBigH = 240;
    static std::string big(const std::string& url) { return url.empty() ? url : "big:" + url; }
    // "logo:" + url: a title's text logo, kept with its transparency (up to kLogoW x kLogoH).
    static const int kLogoW = 256, kLogoH = 100;
    static std::string logo(const std::string& url) { return url.empty() ? url : "logo:" + url; }

    // See-through for the draws that follow (1 = solid): cross-fades.
    static void setAlpha(float a);
    // Width of the screen being drawn (400 top, 320 bottom), for the turned posters' 3D.
    static void setScreenWidth(float w);

private:
    static void threadMain(void* arg);
    void run(int index);
    bool decode(const std::string& data, uint16_t* out, int& w, int& h, int maxW, int maxH, int texW, bool alpha);
    int slotFor(const std::string& url);

    static const int kTexW = 128, kTexH = 256;
    static const int kBigTexW = 512, kBigTexH = 256;
    static const int kLogoTexW = 256, kLogoTexH = 128;
    static const int kSmallSlots = 24, kBigSlots = 4, kLogoSlots = 4, kSlots = kSmallSlots + kBigSlots + kLogoSlots;
    enum Kind { Small, Big, Logo };
    static Kind kindOf(const std::string& url) {
        return url.compare(0, 4, "big:") == 0 ? Big : url.compare(0, 5, "logo:") == 0 ? Logo : Small;
    }
    static int texWOf(int kind) { return kind == Big ? kBigTexW : kind == Logo ? kLogoTexW : kTexW; }

    struct Slot {
        C3D_Tex tex;
        bool ok = false;
        int kind = Small;
        std::string url;
        int w = 0, h = 0;
        u32 used = 0;  // frame last drawn (LRU)
    };
    Slot slots_[kSlots];
    u32 frame_ = 0;

    static const int kWorkers = 2;  // posters downloaded at the same time
    struct WorkerArg {
        PosterCache* self;
        int index;
    };
    WorkerArg args_[kWorkers];
    LightLock lock_;
    LightLock decodeLock_;  // decode() uses static buffers
    Thread threads_[kWorkers] = {};
    volatile bool quit_ = false;
    std::vector<std::string> wanted_;  // guarded by lock_
    struct Failure {
        std::string url;
        u64 at = 0;
        int tries = 0;
    };
    std::vector<Failure> failed_;      // guarded by lock_ (retried after a while, a few times)
    std::vector<std::string> loaded_;  // urls in slots, for the workers (guarded by lock_)
    std::vector<std::string> busy_;    // urls being fetched (guarded by lock_)
    // Each worker's finished poster waiting for update() (guarded by lock_).
    struct Ready {
        uint16_t* pixels = nullptr;  // tiled RGB565, kBigTexW x kBigTexH (small ones use kTexW)
        bool fresh = false;
        int kind = Small;
        std::string url;
        int w = 0, h = 0;
    };
    Ready ready_[kWorkers];
};
