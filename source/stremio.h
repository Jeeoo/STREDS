// Stremio account + addon protocol client.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "json.h"
#include "streamfilter.h"

namespace stremio {

struct Addon {
    std::string transportUrl;
    std::string baseUrl;   // transportUrl without "/manifest.json"
    std::string name;
    Json manifest;
    Json flags;            // the account's flags for it ({"official":true,"protected":true}), kept as they were

    bool isProtected() const { return flags["protected"].boolean(false); }

    bool provides(const std::string& resource, const std::string& type, const std::string& id) const;
};

// The addon list: one copy for everyone. Every job on a thread took a whole copy of it, manifests and all (a few
// hundred KB each), and the checker kept five more. A list is never changed once it's here: a new one replaces it,
// and jobs still using the old one keep it alive (shared()).
typedef std::shared_ptr<const std::vector<Addon>> AddonsPtr;
class AddonList {
public:
    AddonList() : p_(std::make_shared<const std::vector<Addon>>()) {}
    AddonList& operator=(std::vector<Addon> v) {
        p_ = std::make_shared<const std::vector<Addon>>(std::move(v));
        return *this;
    }
    const std::vector<Addon>& list() const { return *p_; }
    operator const std::vector<Addon>&() const { return *p_; }
    const AddonsPtr& shared() const { return p_; }
    const Addon& operator[](size_t i) const { return (*p_)[i]; }
    size_t size() const { return p_->size(); }
    bool empty() const { return p_->empty(); }
    std::vector<Addon>::const_iterator begin() const { return p_->begin(); }
    std::vector<Addon>::const_iterator end() const { return p_->end(); }
    void clear() { *this = std::vector<Addon>(); }

private:
    AddonsPtr p_;
};

struct Catalog {
    size_t addon;          // index into the addon list
    std::string type, id, name;
    std::vector<std::string> genres;  // values for the "genre" filter, if offered
    bool genreRequired = false;       // must pick a genre before listing
    bool hasSkip = false;             // supports loading more pages
};

struct MetaItem {
    std::string id, type, name, year, description, poster;
    std::string background, logo;  // wide picture and text logo (title pages, the banner)
    std::string resumeVideoId;  // library / history: the video last watched
    double resumeSeconds = 0;
    double durationSeconds = 0;  // library: length of the video last watched
    std::string lastWatched;     // library: ISO time, "" = never
    int timesWatched = 0;        // library
    bool watched = false;        // library: marked watched or finished at least once
    std::vector<std::string> genres;  // when the catalog's answer names them (Cinemeta's search doesn't)
};

struct SubtitleInfo {
    std::string lang, url, addonName;
};

struct Episode {
    std::string id, title;
    int season = 0, episode = 0;
    std::string thumbnail, overview, released;
};

// A title's page: what the addon's meta says about it.
struct MetaDetails {
    std::string description, background, poster, logo, releaseInfo, runtime, rating;
    std::vector<std::string> genres, cast;
    std::string trailer;  // YouTube ids, best first, comma separated ("" = none): the helper tries each
    std::vector<Episode> episodes;  // series: regular seasons in order, specials last
};

struct Stream {
    std::string addonName, label, url;
    int resolution = 0;    // 0 = not named (moflex only)
    std::string format;    // short tag for the list, e.g. "720p MP4" or "MOFLEX"
    bool torrent = false;  // url is a magnet link, played from peers
    int seeders = -1;      // from the label (torrents), -1 = unknown
    bool needsHelper = false;  // only playable converted by the PC helper
    bool check = false;        // no resolution in its labels: the app checks the file (probe.h)
    std::string checked;       // what the check found ("720p", "1080p HEVC"), shown after the name
};

struct StreamResult {
    std::vector<Stream> accepted;
    int rejected[(int)StreamVerdict::VerdictCount] = {};  // count per rejection reason
    int totalRejected = 0;
    int asked = 0;  // addons asked (errors: those that didn't answer)
    int missing = 0;  // ... of those, the ones that usually answer: the list isn't whole without them
    std::vector<std::string> errors;
};

// Account
bool login(const std::string& email, const std::string& password, std::string& authKey, std::string& err);
bool fetchAccountAddons(const std::string& authKey, std::vector<Addon>& out, std::string& err);
// Used when not signed in: Cinemeta only (catalogs + metadata, no streams).
bool fetchDefaultAddons(std::vector<Addon>& out, std::string& err);
// An addon from its link, as addon websites give it: "https://host/.../manifest.json", "stremio://host/...", or
// the address without "/manifest.json" or "https://". False (err set) if it isn't a Stremio addon.
bool fetchAddonByLink(const std::string& link, Addon& out, std::string& err);
// Stremio's published addon lists: official (kOfficialAddons) and community (kCommunityAddons).
extern const char* const kOfficialAddons;
extern const char* const kCommunityAddons;
bool fetchAddonList(const std::string& url, std::vector<Addon>& out, std::string& err);
// Replaces the account's addon list (AddonCollectionSet), then reads it back to check: if it doesn't match, the
// list from before is put back and false returned.
bool setAccountAddons(const std::string& authKey, const std::vector<Addon>& addons, const std::vector<Addon>& before,
                      std::string& err);
// Addons on stremio-addons.net (a directory of 500+, most not in Stremio's lists): a search ("" = all, most
// popular first), 10 a page from 1. manifest is what the site shows (name, description, types, catalogs...);
// the install link comes from webAddonLink.
struct WebAddon {
    std::string slug;
    Json manifest;
};
// adult: the site's "Show adult (18+) addons" on for this request (off: the site leaves them out).
// category: one of the site's ("nsfw" = its adult addons only).
bool searchWebAddons(const std::string& query, int page, bool adult, std::vector<WebAddon>& out, std::string& err,
                     const std::string& category = "");
bool webAddonLink(const std::string& slug, std::string& manifestUrl, std::string& err);
// The site's categories ("anime", "subtitles", "tv shows"...), as its filter lists them (asked once a run; a built-in
// list when the site can't be reached). An addon can be in several: each category's search finds it.
std::vector<std::string> webAddonCategories();
// Needs setting up on its own website before it can be added (behaviorHints.configurationRequired).
bool needsSetup(const Json& manifest);
// Addon list <-> JSON text (saved on the SD card for a fast start).
std::string addonsToJson(const std::vector<Addon>& addons);
bool addonsFromJson(const std::string& text, std::vector<Addon>& out);
// The account's Stremio library (read-only), newest first.
bool fetchLibrary(const std::string& authKey, std::vector<MetaItem>& out, std::string& err);
// Adds a title to the account library, or removes it (removed: true, as the
// Stremio apps do). The item's watch state is kept.
bool librarySet(const std::string& authKey, const MetaItem& m, bool add, std::string& err);
// Out of Continue watching on the account: the position goes back to 0 (as the Stremio apps' "remove").
bool libraryRewind(const std::string& authKey, const MetaItem& m, std::string& err);
// Watch progress into the title's library item (state.timeOffset, video_id,
// ...). A title not in the library gets a hidden "temp" item, as the Stremio
// apps do, so it shows in Continue watching everywhere.
bool librarySaveProgress(const std::string& authKey, const MetaItem& m, const std::string& videoId, double position,
                         double duration, std::string& err);

// Addon protocol
std::vector<Catalog> listCatalogs(const std::vector<Addon>& addons);

// "Show NSFW content". Off: adult addons provide nothing (no catalogs, sources, subtitles, title info:
// Addon::provides), and titles marked adult (the meta's "adult", or an adult genre) are left out of every list.
void setShowAdult(bool on);
bool adultHidden();
bool adultAddon(const Addon& a);  // its manifest says adult (behaviorHints.adult), or its name / id does (porn, xxx, nsfw, ...)
bool adultGenre(const std::string& g);
// Hidden now: marked adult by its genres, or only adult addons know its id.
bool hiddenAdultTitle(const std::vector<Addon>& addons, const MetaItem& m);
// genre: "" for none. skip: items already loaded (paging). Appends to out.
bool fetchCatalog(const std::vector<Addon>& addons, const Catalog& c, const std::string& genre, int skip,
                  std::vector<MetaItem>& out, std::string& err);
// Searches every catalog that supports search; results grouped by catalog.
bool search(const std::vector<Addon>& addons, const std::string& query, std::vector<MetaItem>& out, std::string& err);
// The same, one catalog at a time (so several can be asked at once): how many, and one of them.
size_t searchCatalogCount(const std::vector<Addon>& addons);
// The catalogs that can search, in the order searchCatalog counts them (Search tab's Type / Catalog / Genre).
struct SearchCatalogInfo {
    size_t addon;
    std::string type, id, name;
    bool genreExtra = false;          // takes a genre with the search (the addon may still ignore it)
    bool canSearch = false;           // takes a name ("search=")
    bool canBrowse = false;           // lists titles with no name (nothing but a genre required)
    bool genreRequired = false;       // browsing it needs a genre
    std::vector<std::string> genres;  // the genres it offers, if any
};
std::vector<SearchCatalogInfo> searchCatalogList(const std::vector<Addon>& addons);
// genre: "" for none; sent only to a catalog that takes one. query "": browses the catalog (its first page).
bool searchCatalog(const std::vector<Addon>& addons, size_t index, const std::string& query, std::vector<MetaItem>& out,
                   std::string& err, const std::string& genre = "");
bool hasSearch(const std::vector<Addon>& addons);
bool fetchEpisodes(const std::vector<Addon>& addons, const MetaItem& item, std::vector<Episode>& out, std::string& err);
// Details and (series) episodes. Series need episodes to succeed.
// Stremio's image server ("poster", "background", "logo") for an IMDb id ("tt..."), else "".
std::string metahubImage(const char* kind, const std::string& id);
bool fetchDetails(const std::vector<Addon>& addons, const MetaItem& item, MetaDetails& out, std::string& err);
// Includes the sources only the PC helper can play (needsHelper), whether or not it is there.
StreamResult fetchStreams(const std::vector<Addon>& addons, const std::string& type, const std::string& videoId,
                          bool requireKnownAudio,
                          const std::function<bool()>& stop = nullptr);
std::vector<SubtitleInfo> fetchSubtitles(const std::vector<Addon>& addons, const std::string& type, const std::string& videoId);

}  // namespace stremio
