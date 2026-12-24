#include "subtitles.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

// "01:02:03,456" / "01:02:03.456" / "02:03.456" -> seconds; -1 on failure.
static double parseTime(const char* s, const char** endOut) {
    double parts[3] = {0, 0, 0};
    int n = 0;
    const char* p = s;
    while (*p == ' ') ++p;
    for (;;) {
        if (*p < '0' || *p > '9') return -1;
        double v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
        if (n >= 3) return -1;
        parts[n++] = v;
        if (*p == ':') { ++p; continue; }
        break;
    }
    double ms = 0;
    if (*p == ',' || *p == '.') {
        ++p;
        double scale = 0.1;
        while (*p >= '0' && *p <= '9') { ms += (*p++ - '0') * scale; scale /= 10; }
    }
    if (endOut) *endOut = p;
    double t = n == 3 ? parts[0] * 3600 + parts[1] * 60 + parts[2] : n == 2 ? parts[0] * 60 + parts[1] : parts[0];
    return t + ms;
}

// Removes <i>, </font ...>, {\an8} style markup and decodes a few entities.
std::string subtitleCleanText(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '<') {
            size_t close = in.find('>', i);
            if (close != std::string::npos) { i = close; continue; }
        }
        if (c == '{' && i + 1 < in.size() && in[i + 1] == '\\') {
            size_t close = in.find('}', i);
            if (close != std::string::npos) { i = close; continue; }
        }
        if (c == '&') {
            static const char* ents[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
                                            {"&#39;", "'"}, {"&nbsp;", " "}};
            bool done = false;
            for (auto& e : ents) {
                size_t len = strlen(e[0]);
                if (in.compare(i, len, e[0]) == 0) { out += e[1]; i += len - 1; done = true; break; }
            }
            if (done) continue;
        }
        if (c == '\r') continue;
        out += c;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

bool SubtitleTrack::parse(const std::string& raw) {
    cues_.clear();
    std::string data = raw;
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
        data.erase(0, 3);

    // Split into lines.
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= data.size()) {
        size_t nl = data.find('\n', start);
        if (nl == std::string::npos) nl = data.size();
        std::string line = data.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        start = nl + 1;
    }

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        size_t arrow = l.find("-->");
        if (arrow == std::string::npos) continue;
        double a = parseTime(l.c_str(), nullptr);
        double b = parseTime(l.c_str() + arrow + 3, nullptr);
        if (a < 0 || b < 0 || b < a) continue;
        std::string text;
        size_t j = i + 1;
        for (; j < lines.size() && !lines[j].empty(); ++j) {
            if (lines[j].find("-->") != std::string::npos) break;
            if (!text.empty()) text += '\n';
            text += lines[j];
        }
        i = j - 1;
        text = subtitleCleanText(text);
        if (!text.empty()) cues_.push_back({a, b, text});
    }
    std::stable_sort(cues_.begin(), cues_.end(), [](const SubtitleCue& x, const SubtitleCue& y) { return x.start < y.start; });
    return !cues_.empty();
}

const std::string* SubtitleTrack::at(double t) const {
    // Last cue starting at or before t.
    auto it = std::upper_bound(cues_.begin(), cues_.end(), t,
                               [](double v, const SubtitleCue& c) { return v < c.start; });
    // Overlapping cues are rare; look back a few for one still showing.
    for (int k = 0; k < 4 && it != cues_.begin(); ++k) {
        --it;
        if (t < it->end) return &it->text;
    }
    return nullptr;
}
