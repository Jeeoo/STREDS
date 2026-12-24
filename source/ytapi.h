// YouTube's own pages for the YouTube tab: home feed, subscriptions, search, channels, Shorts, a video's page, and
// the account (sign-in, like, subscribe). Asked the way YouTube's apps ask its InnerTube API. Playing a video is
// youtube.h's job.
//
// Signed out (guest): home (the feed YouTube shows anyone), search, channels, playlists, Shorts, video pages and
// comments work; subscribing keeps the channels on the SD card (youtube_guest.json) and Subscriptions shows their
// new videos. Likes, commenting and the account's playlists need the account: signing in is Google's TV-style flow (the console shows a code; enter it at google.com/device on a
// phone or PC). The account's refresh token is kept in sdmc:/3ds/STREDS/youtube_account.json.
#pragma once
#include <string>
#include <vector>

namespace ytapi {

enum class Kind { Video, Short, Channel, Playlist };

struct Item {
    Kind kind = Kind::Video;
    std::string id;           // video id, channel id ("UC..."), or playlist id
    std::string title;
    std::string channel, channelId;
    std::string thumb;        // picture link
    std::string length;       // "12:34" ("" for Shorts, live, channels)
    std::string views;        // "478K views"; channels: "1.2M subscribers"
    std::string age;          // "6 days ago"
    std::string seq;          // Shorts: where a Shorts feed starting from it continues (sequenceParams)
};

struct Page {
    std::vector<Item> items;
    std::string next;         // continuation for more ("" = the end)
    std::string error;
};

// What a page continues from: kind of request (search / browse / reel) and the query/browse it started with.
// All blocking (network). cont: "" for the first page, else Page::next.
bool home(Page& out, const std::string& cont = "");               // the home feed (signed out: the one anyone gets)
bool subscriptions(Page& out, const std::string& cont = "");      // signed in: new videos from subscribed channels
bool subscribedChannels(Page& out);                                // signed in: the channels
// filter: 0 everything, 1 videos, 2 channels, 3 playlists, 4 Shorts
bool search(const std::string& query, int filter, Page& out, const std::string& cont = "");
// tab: 0 videos, 1 Shorts, 2 live
bool channel(const std::string& channelId, int tab, Page& out, const std::string& cont = "");
bool playlist(const std::string& playlistId, Page& out, const std::string& cont = "");
// Shorts one after another (YouTube's Shorts feed), starting from seq (an Item::seq), or "" (a start of its own).
bool shorts(Page& out, const std::string& cont = "");
// A Short's title and channel (the Shorts feed has none): YouTube's oEmbed answer. Blocking.
bool shortInfo(const std::string& id, std::string& title, std::string& channel);

struct Details {
    std::string id, title, channel, channelId, channelThumb, subs, views, age, likes, description;
    int likeStatus = 0;       // 1 liked, -1 disliked, 0 neither (or unknown)
    int subscribed = -1;      // 1 / 0, -1 unknown (signed out)
    std::vector<Item> related;
    std::string error;
};
bool details(const std::string& videoId, Details& out);
// Only the video YouTube would play next (the page's first related one).
bool upNext(const std::string& videoId, Item& out);

// ---- comments ----
struct Comment {
    std::string author, text, age, likes;
    std::string replies;      // where its replies are ("" = none)
    int replyCount = 0;
    // Signed in: what liking it takes (YouTube's performCommentAction strings; "" = not offered), and how it stands.
    std::string likeAct, unlikeAct, dislikeAct, undislikeAct;
    int myVote = 0;           // 1 liked, -1 disliked, 0 neither
    std::string replyParams;  // signed in: what replying to it takes (its thread's; "" = can't)
};
struct Comments {
    std::vector<Comment> items;
    std::string next, error;
    std::string createParams; // signed in: what posting a comment here needs ("" = can't)
};
// videoId's comments (cont "": the first page; else Comments::next, or a Comment::replies). Blocking.
bool comments(const std::string& videoId, Comments& out, const std::string& cont = "");
bool postComment(const std::string& createParams, const std::string& text, std::string& err);
// A reply in a comment's thread (Comment::replyParams). Blocking.
bool postReply(const std::string& replyParams, const std::string& text, std::string& err);
// One of a Comment's like / unlike / dislike / undislike actions (signed in). Blocking.
bool commentAction(const std::string& action, std::string& err);

// ---- live chat (a live stream's) ----
struct ChatMessage {
    std::string author, text;
    std::string amount;  // a paid message's ("" = an ordinary one)
};
struct LiveChat {
    std::vector<ChatMessage> items;  // oldest first
    std::string next;                // where the next ones are ("" = the chat is over)
    std::string sendParams;          // signed in: what sending a message needs ("" = can't)
    int waitMs = 10000;              // when to ask for the next ones
    std::string error;
};
// videoId's live chat (cont "": from the start, the latest messages; else LiveChat::next). Blocking.
bool liveChat(const std::string& videoId, const std::string& cont, LiveChat& out);
bool sendChat(const std::string& sendParams, const std::string& text, std::string& err);

// ---- playlists (signed in) ----
bool myPlaylists(Page& out);  // Watch later, Liked videos, then the account's own
struct SaveTarget {
    std::string id, title;
    bool contains = false;    // the video is in it
};
bool saveTargets(const std::string& videoId, std::vector<SaveTarget>& out, std::string& err);
bool playlistEdit(const std::string& playlistId, const std::string& videoId, bool add, std::string& err);
// privacy: 0 private, 1 unlisted, 2 public
bool playlistCreate(const std::string& title, const std::string& videoId, int privacy, std::string& err);

// ---- signed out: channels kept on the SD card ----
std::vector<Item> guestChannels();
bool guestSubscribed(const std::string& channelId);
void guestSubscribe(const Item& channel, bool on);

// ---- watch history ---- Every video played is kept on the SD card (newest first, 200 at most), signed in or not.
// history(): signed in, the account's own history from YouTube (its first page; cont for more), else (or when
// YouTube gives none) this 3DS's list. fromYoutube says which it was.
void historyAdd(const Item& video);
void historyClear();  // this 3DS's list
bool history(Page& out, const std::string& cont, bool& fromYoutube);
bool guestFeed(Page& out);  // their newest videos, newest first

// ---- account ----
bool signedIn();
std::string accountName();  // "" until known
// Starts signing in: the code to show and where to enter it. interval: seconds between polls.
bool signInStart(std::string& userCode, std::string& verifyUrl, int& interval, std::string& err);
// 1 signed in, 0 not yet (keep polling every interval seconds), -1 failed (err; start again).
int signInPoll(std::string& err);
void signOut();
// The account's access token for youtube.cpp's player request ("" signed out). Blocking (may refresh it).
std::string playerToken();
// how: 1 like, -1 dislike, 0 neither
bool like(const std::string& videoId, int how, std::string& err);
bool subscribe(const std::string& channelId, bool on, std::string& err);

}  // namespace ytapi
