// SRT / WebVTT subtitle parsing and lookup.
#pragma once
#include <string>
#include <vector>

struct SubtitleCue {
    double start, end;  // seconds
    std::string text;   // plain text, lines joined with '\n'
};

// Removes <i>, {\an8} style markup; decodes &amp; and friends.
std::string subtitleCleanText(const std::string& in);

class SubtitleTrack {
public:
    bool parse(const std::string& data);  // SRT or WebVTT; false if no cues found
    const std::string* at(double t) const;  // cue text showing at time t, or nullptr
    bool empty() const { return cues_.empty(); }

private:
    std::vector<SubtitleCue> cues_;
};
