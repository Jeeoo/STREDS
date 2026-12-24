// Watch parties: 3DS consoles watching the same show at the same time, each from a source of its own choosing.
// One console hosts; any number join. Only the show and the time are shared (and chat and reactions): everyone picks
// their own source, so a New 3DS through the PC helper in 3D and an Old 3DS in software 2D can watch together.
// The host's pause, play and seeks move everyone (to the same frame when paused).
//
// Three ways to find each other (all on one UDP socket, kPort):
//  - the same Wi-Fi: the host announces itself (broadcast) and the party shows up in Join;
//  - codes: STUN (Google's, Cloudflare's) tells each console the address the internet sees; its code (XXXXX-XXXXX-X,
//    Crockford base 32 of address, port and a check) is typed by the other; both then send to each other at once
//    (hole punching). A guest types the host's code; the host may type a guest's code too ("Let someone in"), needed
//    with stricter routers;
//  - room codes: a small rooms service (worker/, a Cloudflare Worker; its address in Settings) swaps everyone's
//    addresses for a 6-letter code, so nobody types long codes.
// The host relays chat and reactions to everyone. No video passes between consoles.
#pragma once

#include <3ds.h>

#include <string>
#include <utility>
#include <vector>

namespace party {

enum class Role { None, Host, Guest };

struct Show {
    std::string type, metaId, videoId, name, label, poster;
    std::vector<std::pair<std::string, std::string>> addons;  // addons that have sources for it: name, link to add it
    // The host's PC helper stream: a guest on the same helper plays this very stream (one conversion)
    std::string helper, helperId, fmt;  // the helper's address, its video's id there, the stream's format (query part)
    bool picking = false;  // the host sent it and is picking a source (guests on its helper wait for its pick)
    bool empty() const { return videoId.empty(); }
};

struct Msg {
    std::string name, text;  // text empty: a reaction
    int react = -1;          // kReactions index
    bool mine = false;
    u32 color = 0;           // the sender's name colour, 0x1RRGGBB (bit 24: chosen; 0: none)
};

struct Found {  // a party on the same Wi-Fi
    std::string host, title;
    u32 ip = 0;
    u16 port = 0;
};

static const int kReactions = 6;  // heart, laugh, wow, sad, fire, clap (drawn by main.cpp)

void begin(const std::string& name);  // opens the socket and its thread (once); asks STUN for this console's code
void setColor(u32 rgb);  // this console's name colour in chat (0x1RRGGBB, bit 24: chosen; 0: none)
void leave();                         // leaves / closes the party (the socket stays, for finding parties)
void shutdown();

Role role();
bool connected();            // a guest the host has answered (a host: always)
std::string status();        // what's happening, for the party page
std::string myCode();        // this console's code ("" while STUN is asked, "-" if it couldn't be found)
std::vector<Found> found();  // parties on this Wi-Fi (recent announces)
void look();                 // the Watch party tab is open: ask this Wi-Fi for parties (every 5 s while called)
std::vector<std::string> members();
std::string hostName();

// Hosting
void host();
bool letIn(const std::string& code);  // false: not a code
// Joining
void joinFound(const Found& f);
bool joinCode(const std::string& code);  // false: not a code
// Rooms service (worker/): host gets a code; join with one. Both run on a thread; status() tells.
void roomHost(const std::string& serviceUrl);
void roomJoin(const std::string& serviceUrl, const std::string& code);
std::string roomCode();

// The host tells what it plays (every frame while in a party).
void setShow(const Show& s);
void setPlayback(bool playing, double seconds, bool loading = false);  // loading: not paused, waiting for video
// A guest reads the host's: the show, and where the host is now (estimated: the last report plus the time since and
// half the round trip). false: nothing heard yet.
bool hostShow(Show& out);
bool hostPlayback(bool& playing, double& seconds, bool* loading = nullptr);
int roundTripMs();

// Everyone loaded before the video plays: a guest tells the host which video it has open and whether it has loaded;
// the host's notReady() names those who haven't loaded the host's video yet.
void setMyState(const std::string& videoId, bool ready);
std::vector<std::string> notReady();
// One format: a guest says which PC helper it shares the host's stream through and the format it needs ("helper|lite
// query", "" = none); the host reads the one for its own helper.
void setMyFormat(const std::string& f);
std::string guestLite(const std::string& helper);

// Suggestions: a guest suggests a video to watch next; the host sees them and accepts (into its queue) or rejects.
struct Suggestion {
    std::string from;
    Show show;
};
void suggest(const Show& s);              // guest
std::vector<Suggestion> suggestions();    // host: waiting for an answer
void dropSuggestion(const std::string& videoId);
int takeNewSuggestions();                 // host: how many came since the last call

void say(const std::string& text);
void react(int k);
std::vector<Msg> takeNew();  // what arrived since the last call (own messages included, marked mine)

}  // namespace party
