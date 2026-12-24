// Background check of which titles / episodes have playable sources. Worker threads query the stream addons for the
// items on screen, in order, and remember each answer for this session. The source lists themselves are kept for the
// newest titles only (kStreamsKept*): a title can have hundreds of sources, 1-1.5 KB each, and browsing Discover
// checks hundreds of titles (they were all kept, tens of MB). A list that was let go is asked for again when its
// title is opened.
#pragma once
#include <3ds.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "stremio.h"

class SourceChecker {
public:
    enum State { Unknown, Checking, Playable, NotPlayable };  // (Unknown: not asked, or nobody answered yet)

    struct Job {
        std::string key;       // from movieKey / seriesKey / videoKey
        std::string type, id;  // meta id (series) or video id
        bool series = false;   // check the first episode of a series
    };

    static std::string seriesKey(const std::string& type, const std::string& id) { return "s|" + type + "|" + id; }
    static std::string videoKey(const std::string& type, const std::string& id) { return "v|" + type + "|" + id; }

    bool start(int threads);  // also loads answers saved on the SD card
    void stop();              // saves answers

    // New addon list or filter setting. Answers are kept unless the stream
    // addons or the audio setting changed.
    void setAddons(const stremio::AddonsPtr& addons, bool requireKnownAudio, bool helperMode);
    void forgetStreams(const std::string& type, const std::string& videoId);  // force a fresh source list
    // Replaces what to check (first = most urgent). Answers already known are kept.
    void setWanted(const std::vector<Job>& jobs);
    // Paused while a video starts or plays: each check asks addons and YouTube over the network (2-13 s a YouTube
    // video on a channel's page), which slowed the video's own connections.
    void setPaused(bool paused) { paused_ = paused; }

    State state(const std::string& key);
    // Source list found for a movie / episode, if checked recently.
    bool cachedStreams(const std::string& type, const std::string& videoId, stremio::StreamResult& out);
    // Progress over the current wanted list.
    void progress(int& total, int& done, int& playable);
    unsigned version();  // changes whenever an answer arrives

    // Why sources were turned down, over the wanted items checked this session.
    struct Summary {
        int titles = 0, sources = 0, accepted = 0, titlesWithErrors = 0;
        int rejected[(int)StreamVerdict::VerdictCount] = {};
    };
    void summary(Summary& out);
    // The log and /state: titles answered, source lists kept and their size.
    void kept(int& titles, int& lists, unsigned& kb);

private:
    struct Entry {
        State state = Unknown;
        std::shared_ptr<const stremio::StreamResult> streams;  // for video entries; none: not kept (any more)
        unsigned streamBytes = 0;
        u64 when = 0;
        int tries = 0;        // checks in a row no addon answered (Unknown: tried again after a while)
        bool unsure = false;  // "no sources" with an addon that didn't answer: asked again sooner, not saved
        // Counts from this session's check (not saved).
        bool counted = false;
        int found = 0, rejectedTotal = 0, failedAddons = 0;
        int rejected[(int)StreamVerdict::VerdictCount] = {};
    };

    static void threadMain(void* arg);
    void run();
    void load();
    void saveIfDue(bool force);
    bool expired(const Entry& e, u64 now) const;
    // (lock_ held)
    void setStreams(Entry& e, std::shared_ptr<const stremio::StreamResult> r);
    std::map<std::string, Entry>::iterator drop(std::map<std::string, Entry>::iterator it);  // the next one
    void letGo(const std::string& keep);  // the oldest source lists go until they fit

    LightLock lock_;
    std::vector<Thread> threads_;
    volatile bool quit_ = false;
    volatile bool paused_ = false;
    stremio::AddonsPtr addons_;
    unsigned addonsGen_ = 0;
    bool requireKnownAudio_ = false, helperMode_ = false;
    std::vector<Job> wanted_;
    std::map<std::string, Entry> results_;
    size_t streamBytes_ = 0, streamBudget_ = 4u << 20;
    int streamLists_ = 0;
    unsigned version_ = 0;
    unsigned workGen_ = 1;  // changes when there may be something new to check
    std::string signature_;  // stream addons + audio setting the answers belong to
    bool dirty_ = false, saving_ = false;
    u64 lastSave_ = 0;
};
