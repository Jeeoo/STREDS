// Offline videos: downloaded to the SD card in the background, to play without a network.
// A source the 3DS plays by itself is downloaded as it is (YouTube: its picture and sound files; HLS: its pieces
// in one file; links and torrents: the file). One it can't play is converted whole by the PC helper into a file
// on the PC (pc-helper/src/offline.go), which the 3DS then downloads. Downloads go one at a time, resume after a
// restart (HTTP ranges), and pause while a video streams (the Wi-Fi is the video's then).
// Files and the list: sdmc:/3ds/STREDS/offline/ (index.json).
#pragma once
#include <string>
#include <vector>

namespace offline {

struct Entry {
    std::string key;                          // its own id (file names)
    std::string metaId, type, name, poster;   // the title
    std::string videoId, label;               // the episode (label "S1E2 - Name"; "" for a movie)
    std::string source, addonName, sourceLabel;  // what was downloaded: the stream's link and its list line
    bool viaHelper = false;                   // converted by the PC helper
    bool sbs = false;                         // converted to 3D by the PC helper (two eyes side by side)
    bool softwareOnly = false;                // play with software decoding (YouTube's files)
    std::string file, audioFile;              // on the SD card ("" = none)
    std::string state;                        // "queued", "preparing", "converting", "downloading", "done", "failed"
    std::string error;                        // why it failed / what it waits for
    std::string helperKey;                    // the helper's conversion
    double duration = 0, converted = 0;       // seconds (helper conversions)
    long long size = 0, got = 0;              // bytes (size 0 = not known)
    long long added = 0;                      // time added (newest first)
};

void start(bool network);  // loads the list; with a network, starts the download thread too
bool stop();  // false: its thread never ended (quitting goes on, the network stays up)

std::vector<Entry> list();  // newest first
int version();              // changes whenever the list or a download's progress changes
// Queues a download; false (msg) if it's already there.
bool add(Entry e, std::string& msg);
// A failed download: try it again.
void retry(const std::string& key);
// Stops its download if running and deletes its files from the SD card. true if it was there.
bool remove(const std::string& key);
// While a video streams, downloads wait.
void setPaused(bool paused);
// For playing a downloaded file: its separate sound file ("" if none), and whether it must be software decoded.
std::string audioFor(const std::string& file);
bool softwareOnly(const std::string& file);
bool sideBySide(const std::string& file);  // a 3D download
bool isOffline(const std::string& url);  // a file on the SD card
// One line about an entry for lists: "Ready, 74 MB", "Downloading 45% (34 of 75 MB)", ...
std::string statusText(const Entry& e);

}  // namespace offline
