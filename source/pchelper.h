// Finds and talks to the STREDS Helper running on a PC (or later a phone)
// on the same network. The helper downloads a source (torrent or link),
// converts it to 400x240 H.264/AAC and streams that to the 3DS.
// Protocol: see pc-helper/src/main.go.
#pragma once
#include <string>
#include <vector>

namespace pchelper {

void start();  // background thread: finds the helper, keeps checking it's there
void stop();

bool available();       // found and answering, and able to convert videos (has FFmpeg)
bool foundNoFFmpeg();
std::string name();     // the PC's name, "" if none
std::string baseUrl();  // "http://<the PC's address>:11477"
// The stream's format part of /stream (3D, Old 3DS format, rate): this console's, or another's while set (a watch
// party guest playing the host's stream: the same conversion). "" clears it.
std::string formatQuery(bool sbs);
void setFormatOverride(const std::string& q);
std::string liteQuery();                  // this console's Old 3DS format part ("&lite=1&vc=mobiclip")
void setLiteForce(const std::string& q);  // a New 3DS party host: stream in an Old 3DS guest's format ("" = own)
bool formatOverridden();
bool canRelayVideo();   // this helper passes YouTube's videos on to the 3DS (/yt)
bool canProxy();        // this helper can load addon data and pictures for the 3DS (/get, /img)

// Asks the helper to get a source ready. Blocking (short); returns its id.
bool prepare(const std::string& src, std::string& id, std::string& err);

// An audio track of the source (the converted stream carries one of them).
struct AudioTrack {
    std::string lang, title, codec;
    int channels = 0;
};

struct Status {
    std::string state;  // "preparing", "ready", "error"
    std::string text;   // progress line for the screen
    std::string error;
    double duration = 0;
    std::vector<AudioTrack> audio;  // known once ready
    // Old 3DS MobiClip: where the picture sits inside the black bars of each 400x240 eye (x, y, w, h; w 0 = not
    // said), for 2D and for 3D streams.
    int pic2d[4] = {0, 0, 0, 0}, pic3d[4] = {0, 0, 0, 0};
    int width = 0, height = 0;  // the picture as shown (its shape), 0 = not said (an older helper)
};
bool status(const std::string& id, Status& out, std::string& err);

// Converted stream starting at second t (timestamps are movie time), with
// audio track `audio` of the source (-1 = the helper's default).
std::string streamUrl(const std::string& id, double t, int audio = -1, bool sbs = false);
void setOldFormat(int f);  // Old 3DS streams: 0 MobiClip, 1 MPEG-2 (Settings)
void setVideoKbps(int k);  // the video bitrate asked for (Settings), 0 = the helper's own choice
// 2D to 3D on the helper (side-by-side 800x240 streams): ready, and the setup's progress line.
bool sbsReady();
std::string sbsText();
// The PC's drive for the helper's temporary files (videos kept while they play): free MB (-1 = unknown) and its name.
int diskFreeMB(std::string* drive = nullptr);
void setup3d();  // asks the helper to download what it needs (in the background)
// The helper's depth models (Big Top's): 0 = MiDaS (lightest), 322 / 392 / 448 = Distill-Any-Depth (finer, slower).
struct Depth {
    bool autoPick = true;    // the speed test's pick
    int model = 392;         // picked by hand
    int best = -1;
    int inUse = 392;
    std::string results;     // "Distill 448 120 fps, ..."
    std::string testing;     // what the test is doing, "" = not running
};
Depth depth();
void setDepthModel(int model);  // -1 = auto (the test's pick)
void testDepth();               // downloads every model and times them on the PC

// Offline downloads (pc-helper/src/offline.go): the helper converts the whole video into a file on the PC, which
// the 3DS downloads. canOffline: this helper can (an older one can't).
bool canOffline();
// It can also convert to 3D for offline (sbs: two eyes side by side; needs its 2D-to-3D set up, sbsReady()).
bool canOffline3d();
bool offlineStart(const std::string& id, int audio, std::string& key, std::string& err, bool sbs = false);
struct OfflineStatus {
    std::string state;  // "converting", "ready", "error"; "gone" = the helper doesn't know it (restarted)
    std::string error;
    double done = 0, duration = 0;  // seconds converted, of
    long long size = 0;             // bytes so far
};
bool offlineStatus(const std::string& key, OfflineStatus& out, std::string& err);
std::string offlineFileUrl(const std::string& key);
void offlineDelete(const std::string& key);

// While a helper video plays, the background thread polls its progress.
void setActive(const std::string& id);  // "" = none
std::string activeText();               // latest progress line for the active video

}  // namespace pchelper
