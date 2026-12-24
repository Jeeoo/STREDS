// Finds out what a direct video link really holds (picture size and codec) when its labels don't say:
// reads only the file's header with HTTP range requests (an HLS playlist: the version the player would pick).
// Runs on a background thread over a queue of links.
#pragma once
#include <string>
#include <vector>

namespace probe {

struct Result {
    bool done = false, ok = false;
    int width = 0, height = 0;
    std::string codec;      // "h264", "hevc", ...
    std::string container;  // "MP4", "MKV", "TS", "HLS", ...
    std::string error;
    bool playable = false;  // the 3DS decodes it itself (H.264 up to 720p, or moflex)
};

// Replaces the queue (first = checked first). Links already checked keep their answer.
void request(const std::vector<std::string>& urls);
bool result(const std::string& url, Result& out);  // false while not checked yet
unsigned version();  // changes whenever an answer arrives
void stop();         // at exit

// Text for the list: "720p", "1080p HEVC", "?"...
std::string label(const Result& r);

}  // namespace probe
