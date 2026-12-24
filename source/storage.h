// Files on the SD card: settings, sign-in token, watch history.
#pragma once
#include "brand.h"
#include <string>
#include <vector>

namespace storage {

extern const char* kDir;  // sdmc:/3ds/STREDS

// readFile sees what writeFile has queued and not yet written. (A file caught between the two steps of its last write
// by a power cut or a pulled card is read from its new copy, path + ".tmp".)
std::string readFile(const std::string& path);
// Queued: a thread of its own writes it (their SD card took seconds for a small file, and the app stood still each
// time: /22). The newest content of a path wins; flushFiles() (quitting) writes what waits. True when queued.
bool writeFile(const std::string& path, std::string content);
void removeFile(const std::string& path);  // (queued too, after the writes before it)
void flushFiles();

struct Settings {
    bool hardwareDecoding = true;   // New 3DS H.264 decoder
    bool requireKnownAudio = false; // reject sources whose audio codec isn't named
    std::string subtitleLang;       // ISO 639-2 code ("eng"), "" = off
    bool autoResume = true;
    bool onlyPlayable = true;       // hide titles without playable sources
    bool pcHelper = true;           // use a STREDS Helper found on the network
    std::string audioLang;          // preferred audio track language ("eng"), "" = the file's default
    int pictureMode = 0;            // PictureMode (Fit, Fill, Stretch, Original)
    int flip = 0;                   // PictureFlip (None, Vertical, Horizontal, Both)
    int rotate = 0;                 // picture turned clockwise in quarter turns (0-3): vertical videos, console held sideways
    int subSize = 1;                // 0 small, 1 medium, 2 large
    bool showInfo = true;           // title bar and messages over the video
    float volume = 1.0f;            // 0..4
    int brightness = 0;             // 0 = leave the console's; 1..5 = system levels; 6..10 = level 1 and dimmer still
    bool subBackground = true;      // dark box behind subtitles
    int ambient = 0;  // ambient light: 0 off, 1 subtle, 2 medium, 3 strong
    bool autoTrailers = true;
    bool faceTilt = true;
    bool loadViaHelper = false;     // addon data and pictures come through the PC helper (when it's found)
    int oldVideo = 0;               // Old 3DS: the PC helper's video format, 0 MobiClip (as Big Top), 1 MPEG-2
    int videoKbps = 0;              // PC helper video bitrate in kbit/s (2D; 3D gets 1.4x), 0 = automatic
    bool to3dVertical = false;      // ... vertical (portrait) videos too (off: they stay 2D)
    bool to3d = false;              // PC helper: 2D videos streamed in 3D (side by side)           // New 3DS: the picked poster turns to face you (face tracking)
    int posterSize = 2;             // home rows: 0 small, 1 normal, 2 large
    int fontSize = 1;               // 0 small, 1 normal, 2 large       // title pages play the trailer behind (needs the PC helper)           // light the black bars with the picture's edge colours
    bool uiSounds = true;           // menu sounds and the intro
    bool showAdult = false;         // adult (18+) addons shown in Settings > Addons' lists
    bool addonSync = true;          // addon changes made on the 3DS go to the Stremio account (off: a list of its own)
    bool wide800 = false;           // top screen 800 pixels across (while the 3D slider is down; not on an Old 2DS)
    // Source list: sort and filters (the sources page's X, or Settings).
    int srcSort = 0;                // 0 best (the app's order), 1 name A-Z, 2 Z-A, 3 most seeders, 4 highest, 5 lowest resolution, 6 addon
    int srcMinRes = 0, srcMaxRes = 0;  // vertical resolution range, 0 = no limit (sources with none named still show)
    int srcFormats = 0x7F;          // allowed kinds, bits: MP4, MKV, HLS, YouTube, AVI, MOFLEX, other
    bool srcHideOff = false;        // hide sources only the PC helper plays while it isn't there (the grayed-out ones)
    bool srcNoHelper = false;       // only sources the 3DS plays by itself, even when the helper is there
    bool srcNoTorrents = false;     // no torrents (P2P)
    // The whole app turned (the console held sideways like a book, as phones are held upright):
    // 0 landscape (as usual), 1 portrait with the top screen on the left, 2 portrait with it on the right,
    // 3 automatic (the console's motion sensor picks; the setting itself stays "automatic").
    std::string theme = APP_NAME;  // the colours (Settings > Themes): a built-in theme's name or one of the user's
    std::string partyName;            // name in watch parties ("" = the console's)
    unsigned partyColor = 0;              // the name's colour in chat: 0x1RRGGBB (bit 24: chosen), 0 = none
    std::string partyRooms;           // the rooms service's address (worker/), "" = not set
    bool partyReactions = true;       // reactions rise over the video
    bool partyWait = true;            // host: a new video plays once everyone has loaded it
    bool partyShare = true;
    bool bgSound = true;            // browsing while a video plays, the video hidden: its sound plays on (off: muted)
    int skipIntro = 0;              // 0 a Skip intro button, 1 skipped by itself, 2 off
    int nextEpisode = 0;            // 0 Next episode at the credits and it starts when one ends, 1 only the button, 2 off
    int nextWait = 15;              // ... seconds from its button to its start (5-30)
    bool ytAutoplay = true;         // YouTube: the next video (related) plays when one ends
    bool partyOneFormat = true;       // host: one stream format for everyone on its helper (an Old 3DS guest's)           // guest: play the host's PC helper stream (same helper) instead of one's own
    bool bottomInfo = false;  // the bottom screen shows the picked title's details instead of the page going on
    // what the Circle Pad / C-stick do (Settings > Navigation): 0 scroll (and move as the D-pad), 1 the cursor, 2 nothing
    int circlePad = 0, cStick = 0;
    int cursorSpeed = 5;
    int ytHeight = 0;     // YouTube's version to play: its height (240..1080), 0 = Auto (480p; on the Old 3DS itself 360p)  // the cursor's sensitivity, 1 (slow) .. 10 (fast)
    // the sticks' calibration (Settings > Navigation > Calibrate): centre x, y, then the reach left, right, down,
    // up as read; "" = none (as the system reads them)
    std::string calCircle, calCstick;
    int uiTurn = 0;  // 0 landscape, 1 portrait (top screen left), 2 portrait (right), 3 automatic, 4 upside down
    bool gestures = true;           // Shorts: swipe up/down for the next / previous, tap to pause, double tap to like
};
Settings loadSettings();
void saveSettings(const Settings& s);  // (written in the background)
void settingsFlush();  // quitting: waits until the settings are on the card

std::string loadAuthKey();
void saveAuthKey(const std::string& key);
void clearAuthKey();

struct HistoryEntry {
    std::string metaId, type, name;  // the movie / series
    std::string videoId, label;      // the movie or episode played
    double position = 0, duration = 0;
    long long updated = 0;           // unix seconds
};
std::vector<HistoryEntry> loadHistory();   // newest first
void saveProgress(const HistoryEntry& e);  // insert or update by videoId
void removeHistory(const std::string& metaId);  // forget every position of that movie / series
void clearHistory();
double resumePosition(const std::string& videoId);

// SD-card cache of addon responses (catalog pages, episode lists, ...).
// cacheGet: false if missing or older than maxAgeSeconds.
bool cacheGet(const std::string& key, long long maxAgeSeconds, std::string& body);
void cachePut(const std::string& key, const std::string& body);
// The same, written later by the queue's thread: whoever asked for the answer doesn't wait for the card (1-2 s for a
// list). Not at all if the app quits first. Written at once when a lot waits already.
void cachePutLater(const std::string& key, const std::string& body);
void cachePruneStart(long long maxAgeSeconds);  // deletes old entries in the background, at most once a day
void cachePruneStop();                         // (at exit: stops it)
long long now();  // unix seconds

}  // namespace storage
