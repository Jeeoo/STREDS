#include "party.h"
#include "threads.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <set>

#include "http.h"
#include "json.h"
#include "applog.h"

namespace party {

static const u16 kPort = 27016;      
static const char* kMagic = "S3DP1";   // every packet starts so; others are ignored
static const char kSep = '\x1f', kSub = '\x1d', kSub2 = '\x1e';

struct Peer {
    sockaddr_in addr;
    std::string name;
    int id = 0;
    u64 heard = 0;
    std::string video;   // (a guest) the video it has open, and whether it has loaded
    std::string fmt;     // (a guest) "helper|lite query" when it needs an Old 3DS format through that helper
    bool ready = false;
};
static std::string s_myVideo;  // a guest's own: the video open here, loaded or not (sent with each ping)
static bool s_myReady = false, s_myStateNew = false;
static std::string s_myFormat;
static std::vector<party::Suggestion> s_suggest;  // host: suggestions waiting for an answer
static int s_suggestNew = 0;
struct Target {  // an address being knocked on / greeted (hole punching), until it answers or time runs out
    sockaddr_in addr;
    u64 until = 0;
};
struct Resend {  // chat and reactions go out three times (UDP may lose one)
    std::string pkt;
    sockaddr_in to;
    u64 at = 0;
};

static LightLock s_lock;
static bool s_lockInit = false;
static Thread s_thread = nullptr;
static volatile bool s_quit = false;
static int s_sock = -1;

static std::string s_name = "3DS";
static u32 s_color = 0;  // the name's colour in chat (0x1RRGGBB: bit 24 = chosen; 0: none); sent with each message
static std::string colorField(u32 c) {
    char b[12];
    snprintf(b, sizeof b, "%06lX", (unsigned long)(c & 0xFFFFFF));
    return c ? std::string(b) : std::string();
}
static u32 colorRead(const std::vector<std::string>& f, size_t i) {
    return i < f.size() && f[i].size() == 6 ? (u32)strtoul(f[i].c_str(), nullptr, 16) | 0x1000000u : 0;  // (bit 24: set)
}
static Role s_role = Role::None;
static bool s_connected = false;
static std::string s_status;
static std::string s_code;  // "" asking, "-" none
static sockaddr_in s_pub{};
static bool s_hasPub = false;
static std::vector<Found> s_found;
static u64 s_lookUntil = 0;  // the Join list was shown lately: ask the Wi-Fi for parties (L) until then
static std::vector<u64> s_foundAt;
static std::vector<Peer> s_peers;  // host: the guests; guest: [0] = the host once it answered
static std::vector<Target> s_targets;
static std::string s_joinCode;  // the code a guest greets with (the host answers only its own, or none)
static int s_nextId = 1, s_myId = 0;
static std::vector<std::string> s_members;
static std::string s_hostName;
static std::deque<Resend> s_resend;
static std::vector<Msg> s_new;
static std::set<u32> s_seen;  // (from id << 16 | message id) already shown
static u16 s_msgId = 1;
static u64 s_lastHost = 0;  // guest: when the host was last heard

// show and time
static Show s_show;
static bool s_playing = false, s_loading = false;
static double s_pos = 0;
static u64 s_posAt = 0;      // host: when s_pos was true; guest: when the report arrived
static bool s_haveState = false;
static bool s_stateChanged = false;
static double s_rtt = 0.1;   // seconds
static std::string s_roomCode, s_roomKey, s_roomUrl;
static Thread s_roomThread = nullptr;
static volatile bool s_roomBusy = false;

static u64 now() { return osGetTime(); }
struct Lock {
    Lock() { LightLock_Lock(&s_lock); }
    ~Lock() { LightLock_Unlock(&s_lock); }
};

static std::string ipText(const sockaddr_in& a) {
    char b[32];
    u32 ip = ntohl(a.sin_addr.s_addr);
    snprintf(b, sizeof b, "%lu.%lu.%lu.%lu:%u", (unsigned long)(ip >> 24), (unsigned long)((ip >> 16) & 255),
             (unsigned long)((ip >> 8) & 255), (unsigned long)(ip & 255), (unsigned)ntohs(a.sin_port));
    return b;
}
static bool parseAddr(const std::string& s, sockaddr_in& a) {
    unsigned b0, b1, b2, b3, port;
    if (sscanf(s.c_str(), "%u.%u.%u.%u:%u", &b0, &b1, &b2, &b3, &port) != 5 || b0 > 255 || b1 > 255 || b2 > 255 ||
        b3 > 255 || !port || port > 65535)
        return false;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u16)port);
    a.sin_addr.s_addr = htonl(b0 << 24 | b1 << 16 | b2 << 8 | b3);
    return true;
}
static bool sameAddr(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}
static sockaddr_in localAddr() {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    a.sin_addr.s_addr = (u32)gethostid();
    return a;
}

static void sendTo(const std::string& p, const sockaddr_in& to) {
    if (s_sock >= 0) sendto(s_sock, p.data(), p.size(), 0, (const sockaddr*)&to, sizeof to);
}
// To everyone on this Wi-Fi: the network's own broadcast address (from the console's settings) as well as
// 255.255.255.255.
static void sendAll(const std::string& p) {
    sockaddr_in bc{};
    bc.sin_family = AF_INET;
    bc.sin_port = htons(kPort);
    bc.sin_addr.s_addr = 0xFFFFFFFFu;
    sendTo(p, bc);
    struct in_addr ip, mask, net;
    if (SOCU_GetIPInfo(&ip, &mask, &net) == 0 && net.s_addr && net.s_addr != 0xFFFFFFFFu) {
        bc.sin_addr = net;
        sendTo(p, bc);
    }
}
static std::string pkt(char type, std::initializer_list<std::string> fields) {
    std::string p = kMagic;
    p += kSep;
    p += type;
    for (const std::string& f : fields) p += kSep, p += f;
    return p;
}
static std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out(1);
    for (char ch : s)
        if (ch == c) out.emplace_back();
        else out.back() += ch;
    return out;
}
static std::string clean(std::string s, size_t max) {  // no separators inside a field
    for (char& c : s)
        if (c == kSep || c == kSub || c == kSub2) c = ' ';
    if (s.size() > max) s.resize(max);
    return s;
}

// ---- STUN and codes ----

static const char kB32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
static std::string codeMake(const sockaddr_in& a) {
    u32 ip = ntohl(a.sin_addr.s_addr);
    u16 port = ntohs(a.sin_port);
    u32 chk = (ip ^ (ip >> 11) ^ ((u32)port * 7u) ^ 0x15u) & 31u;
    u64 v = (((u64)ip << 16 | port) << 5) | chk;
    std::string out;
    for (int i = 10; i >= 0; i--) {
        out += kB32[(v >> (i * 5)) & 31];
        if (i == 6 || i == 1) out += '-';
    }
    return out;
}
static bool codeRead(const std::string& in, sockaddr_in& a) {
    u64 v = 0;
    int n = 0;
    for (char ch : in) {
        int c = (unsigned char)ch, d = -1;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == 'O') c = '0';
        else if (c == 'I' || c == 'L') c = '1';
        else if (c == 'U') c = 'V';
        if (c == '-' || c == ' ') continue;
        for (const char* p = kB32; *p; p++)
            if (*p == c) {
                d = (int)(p - kB32);
                break;
            }
        if (d < 0) return false;
        v = v << 5 | (u64)d;
        n++;
    }
    if (n != 11) return false;
    u32 chk = (u32)(v & 31);
    u16 port = (u16)(v >> 5);
    u32 ip = (u32)(v >> 21);
    if (((ip ^ (ip >> 11) ^ ((u32)port * 7u) ^ 0x15u) & 31u) != chk || ip == 0 || port == 0) return false;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(ip);
    return true;
}

// The STUN request goes out of the party socket itself (the address the internet sees for it is what others need);
// its answer is picked out of what arrives (netThread).
static u8 s_stunTid[12];
static int s_stunServer = 0, s_stunTries = 0;
static u64 s_stunLast = 0;
static bool s_stunDone = false;
static sockaddr_in s_stunAddr{};
static bool s_stunResolved = false;

static void stunStep() {
    static const char* const kName[3] = {"stun.l.google.com", "stun.cloudflare.com", "stun1.l.google.com"};
    static const int kStunPort[3] = {19302, 3478, 19302};
    if (s_stunDone) return;
    if (s_stunServer >= 3) {
        s_stunDone = true;
        Lock l;
        s_code = "-";
        applog::log("party: STUN: no answer (no code: same Wi-Fi only)");
        return;
    }
    if (!s_stunResolved) {
        hostent* he = gethostbyname(kName[s_stunServer]);  // (blocks this thread a moment)
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            ++s_stunServer;
            return;
        }
        memset(&s_stunAddr, 0, sizeof s_stunAddr);
        s_stunAddr.sin_family = AF_INET;
        s_stunAddr.sin_port = htons((u16)kStunPort[s_stunServer]);
        memcpy(&s_stunAddr.sin_addr, he->h_addr_list[0], 4);
        s_stunResolved = true;
        s_stunTries = 0;
        for (int k = 0; k < 12; k++) s_stunTid[k] = (u8)(svcGetSystemTick() >> (k * 3));
    }
    if (now() - s_stunLast < 300) return;
    if (s_stunTries >= 5) {  // the next server
        ++s_stunServer;
        s_stunResolved = false;
        return;
    }
    u8 req[20] = {0x00, 0x01, 0, 0, 0x21, 0x12, 0xA4, 0x42};  // a Binding Request with the magic cookie
    memcpy(req + 8, s_stunTid, 12);
    sendto(s_sock, req, sizeof req, 0, (const sockaddr*)&s_stunAddr, sizeof s_stunAddr);
    s_stunLast = now();
    ++s_stunTries;
}

static bool stunAnswer(const u8* r, int n) {
    if (s_stunDone || n < 20 || r[0] != 0x01 || r[1] != 0x01 || memcmp(r + 8, s_stunTid, 12) != 0) return false;
    int len = (r[2] << 8) | r[3], at = 20;
    while (at + 4 <= 20 + len && at + 4 <= n) {
        int type = (r[at] << 8) | r[at + 1], alen = (r[at + 2] << 8) | r[at + 3];
        const u8* v = r + at + 4;
        if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01 && at + 4 + 8 <= n) {
            u16 port = (u16)((v[2] << 8) | v[3]);
            u32 ip = ((u32)v[4] << 24) | ((u32)v[5] << 16) | ((u32)v[6] << 8) | v[7];
            if (type == 0x0020) port ^= 0x2112, ip ^= 0x2112A442u;  // XOR-MAPPED-ADDRESS
            Lock l;
            memset(&s_pub, 0, sizeof s_pub);
            s_pub.sin_family = AF_INET;
            s_pub.sin_port = htons(port);
            s_pub.sin_addr.s_addr = htonl(ip);
            s_hasPub = true;
            s_code = codeMake(s_pub);
            s_stunDone = true;
            applog::log("party: STUN: this console's code is ready");  // (no address in the log)
            return true;
        }
        at += 4 + ((alen + 3) & ~3);
    }
    return true;
}

// ---- messages ----

static void sendMembers() {  // host: the list to everyone
    std::vector<std::string> names{s_name + " (host)"};
    for (const Peer& p : s_peers) names.push_back(p.name);
    s_members = names;
    std::string all;
    for (size_t i = 0; i < names.size(); ++i) all += (i ? std::string(1, kSub) : "") + clean(names[i], 24);
    std::string p = pkt('M', {all});
    for (const Peer& q : s_peers) sendTo(p, q.addr);
}

static std::string statePacket() {
    double pos = s_pos + (s_playing ? (now() - s_posAt) / 1000.0 : 0);
    std::string ad;
    for (size_t i = 0; i < s_show.addons.size() && i < 4; ++i)
        ad += (i ? std::string(1, kSub) : "") + clean(s_show.addons[i].first, 40) + kSub2 + clean(s_show.addons[i].second, 200);
    char ms[24];
    snprintf(ms, sizeof ms, "%lld", (long long)(pos * 1000));
    return pkt('S', {s_playing ? "1" : s_loading ? "2" : "0", ms, clean(s_show.type, 20), clean(s_show.metaId, 120), clean(s_show.videoId, 160),
                     clean(s_show.name, 80), clean(s_show.label, 80), clean(s_show.poster, 240), ad,
                     clean(s_show.helper, 60), clean(s_show.helperId, 40), clean(s_show.fmt, 80), s_show.picking ? "1" : "0"});
}

static void queueOut(const std::string& p, const sockaddr_in& to) {  // now, and twice more
    sendTo(p, to);
    s_resend.push_back({p, to, now() + 150});
    s_resend.push_back({p, to, now() + 450});
}

static void deliver(int from, u16 id, const std::string& name, const std::string& text, int react, u32 color, bool relay,
                    const sockaddr_in* src) {
    u32 key = (u32)from << 16 | id;
    if (s_seen.count(key)) return;
    s_seen.insert(key);
    if (s_seen.size() > 4000) s_seen.clear();
    Msg m;
    m.name = name, m.text = text, m.react = react, m.color = color;
    s_new.push_back(m);
    if (s_new.size() > 200) s_new.erase(s_new.begin());
    if (relay && s_role == Role::Host) {  // to the others
        char f[12], i[12], r[12];
        snprintf(f, sizeof f, "%d", from), snprintf(i, sizeof i, "%u", id), snprintf(r, sizeof r, "%d", react);
        std::string p = react >= 0 ? pkt('R', {f, i, clean(name, 24), r, colorField(color)})
                                   : pkt('C', {f, i, clean(name, 24), clean(text, 200), colorField(color)});
        for (const Peer& q : s_peers)
            if (!src || !sameAddr(q.addr, *src)) queueOut(p, q.addr);
    }
}

static void handle(const std::string& data, const sockaddr_in& from) {
    std::vector<std::string> f = split(data, kSep);
    if (f.size() < 2 || f[0] != kMagic || f[1].size() != 1) return;
    const char t = f[1][0];
    Lock l;
    if (from.sin_addr.s_addr == (u32)gethostid() && (t == 'A' || t == 'L')) return;  // (our own broadcast)
    if (t == 'L') {  // someone on this Wi-Fi looking for parties: a host answers at once, to it alone
        if (s_role == Role::Host) sendTo(pkt('A', {clean(s_name, 24), clean(s_show.name, 60)}), from);
        return;
    }
    if (t == 'A') {  // a party on this Wi-Fi
        if (f.size() < 4) return;
        Found x;
        x.host = f[2], x.title = f[3], x.ip = from.sin_addr.s_addr, x.port = from.sin_port;
        for (size_t i = 0; i < s_found.size(); ++i)
            if (s_found[i].ip == x.ip) {
                s_found[i] = x, s_foundAt[i] = now();
                return;
            }
        s_found.push_back(x), s_foundAt.push_back(now());
        return;
    }
    if (s_role == Role::Host) {
        Peer* p = nullptr;
        for (Peer& q : s_peers)
            if (sameAddr(q.addr, from)) p = &q;
        if (t == 'H') {  // a guest greets (with the code it was given, or none on the same Wi-Fi)
            if (f.size() < 4) return;
            if (!f[3].empty() && f[3] != s_code && f[3] != s_roomCode) return;  // meant for another party
            bool fresh = !p;
            if (!p) {
                Peer q;
                q.addr = from, q.name = clean(f[2], 24), q.id = s_nextId++;
                s_peers.push_back(q);
                p = &s_peers.back();
                applog::log("party: %s joined (%d watching)", q.name.c_str(), (int)s_peers.size() + 1);
            }
            p->heard = now();
            char id[12];
            snprintf(id, sizeof id, "%d", p->id);
            sendTo(pkt('W', {id, clean(s_name, 24)}), from);
            sendTo(statePacket(), from);
            if (fresh) {
                sendMembers();
                Msg m;
                m.text = p->name + " joined.";
                s_new.push_back(m);
            }
            for (size_t i = 0; i < s_targets.size(); ++i)
                if (sameAddr(s_targets[i].addr, from)) s_targets.erase(s_targets.begin() + i--);
            return;
        }
        if (!p) return;
        p->heard = now();
        if (t == 'P' && f.size() >= 3) {
            sendTo(pkt('Q', {f[2]}), from);
            if (f.size() >= 4 && !f[3].empty() && clean(f[3], 24) != p->name) {  // the guest renamed themself
                p->name = clean(f[3], 24);
                sendMembers();
            }
            if (f.size() >= 6) p->video = f[4], p->ready = f[5] == "1";
            if (f.size() >= 7) p->fmt = f[6];
        }
        else if (t == 'C' && f.size() >= 6) deliver(p->id, (u16)atoi(f[3].c_str()), p->name, f[5], -1, colorRead(f, 6), true, &from);
        else if (t == 'R' && f.size() >= 6) deliver(p->id, (u16)atoi(f[3].c_str()), p->name, "", atoi(f[5].c_str()), colorRead(f, 6), true, &from);
        else if (t == 'G' && f.size() >= 8) {  // a suggestion
            Suggestion g;
            g.from = p->name;
            g.show.type = f[2], g.show.metaId = f[3], g.show.videoId = f[4], g.show.name = f[5], g.show.label = f[6], g.show.poster = f[7];
            bool have = g.show.videoId.empty() || g.show.videoId == s_show.videoId;
            for (const Suggestion& x : s_suggest) have = have || x.show.videoId == g.show.videoId;
            if (!have) {
                s_suggest.push_back(g);
                if (s_suggest.size() > 20) s_suggest.erase(s_suggest.begin());
                ++s_suggestNew;
            }
        } else if (t == 'B') {
            Msg m;
            m.text = p->name + " left.";
            s_new.push_back(m);
            s_peers.erase(s_peers.begin() + (p - s_peers.data()));
            sendMembers();
        }
        return;
    }
    if (s_role != Role::Guest) return;
    bool fromHost = !s_peers.empty() && sameAddr(s_peers[0].addr, from);
    if (t == 'W' && f.size() >= 4) {  // the host answered: this is its address from now on
        if (s_peers.empty()) {
            Peer h;
            h.addr = from;
            s_peers.push_back(h);
        } else if (!s_connected) {
            s_peers[0].addr = from;
        }
        s_peers[0].heard = s_lastHost = now();
        s_myId = atoi(f[2].c_str());
        s_hostName = s_peers[0].name = f[3];
        if (!s_connected) {
            s_connected = true;
            s_status = "In " + s_hostName + "'s party.";
            s_targets.clear();
            applog::log("party: joined %s's party", s_hostName.c_str());
        }
        return;
    }
    if (!fromHost) return;
    s_lastHost = now();
    if (t == 'S' && f.size() >= 11) {
        s_playing = f[2] == "1";
        s_loading = f[2] == "2";
        s_pos = atoll(f[3].c_str()) / 1000.0;
        s_posAt = now();
        Show sh;
        sh.type = f[4], sh.metaId = f[5], sh.videoId = f[6], sh.name = f[7], sh.label = f[8], sh.poster = f[9];
        if (!f[10].empty())
            for (const std::string& a : split(f[10], kSub)) {
                std::vector<std::string> nl = split(a, kSub2);
                if (nl.size() == 2) sh.addons.push_back({nl[0], nl[1]});
            }
        if (f.size() >= 14) sh.helper = f[11], sh.helperId = f[12], sh.fmt = f[13];
        if (f.size() >= 15) sh.picking = f[14] == "1";
        s_show = sh;
        s_haveState = true;
    } else if (t == 'Q' && f.size() >= 3) {
        double r = (now() - (u64)atoll(f[2].c_str())) / 1000.0;
        if (r >= 0 && r < 5) s_rtt = s_rtt * 0.7 + r * 0.3;
    } else if (t == 'M' && f.size() >= 3) {
        s_members = split(f[2], kSub);
        if (!s_members.empty()) {  // (the host's name, renamed or not: "<name> (host)")
            std::string h = s_members[0];
            if (h.size() > 7 && h.compare(h.size() - 7, 7, " (host)") == 0) s_hostName = h.substr(0, h.size() - 7);
        }
    } else if (t == 'C' && f.size() >= 6) {
        deliver(atoi(f[2].c_str()), (u16)atoi(f[3].c_str()), f[4], f[5], -1, colorRead(f, 6), false, nullptr);
    } else if (t == 'R' && f.size() >= 6) {
        deliver(atoi(f[2].c_str()), (u16)atoi(f[3].c_str()), f[4], "", atoi(f[5].c_str()), colorRead(f, 6), false, nullptr);
    } else if (t == 'B') {
        s_connected = false;
        s_status = "The host ended the party.";
        Msg m;
        m.text = s_status;
        s_new.push_back(m);
        s_role = Role::None;
        s_peers.clear();
    }
}

static void netThread(void*) {
    u64 lastAnnounce = 0, lastState = 0, lastPing = 0, lastKnock = 0, lastLook = 0;
    std::vector<u8> buf(2048);
    while (!s_quit) {
        threads::parkWhileAway();  // (the HOME Menu has the console)
        stunStep();
        for (;;) {  // everything that arrived
            sockaddr_in from;
            socklen_t fl = sizeof from;
            int n = recvfrom(s_sock, buf.data(), buf.size(), 0, (sockaddr*)&from, &fl);
            if (n <= 0) break;
            if (stunAnswer(buf.data(), n)) continue;
            handle(std::string((const char*)buf.data(), n), from);
        }
        const u64 t = now();
        {
            Lock l;
            for (size_t i = 0; i < s_found.size(); ++i)  // parties not heard for 7 s are gone (asked every 5 s)
                if (t - s_foundAt[i] > 7000) s_found.erase(s_found.begin() + i), s_foundAt.erase(s_foundAt.begin() + i--);
            while (!s_resend.empty() && s_resend.front().at <= t) {
                sendTo(s_resend.front().pkt, s_resend.front().to);
                s_resend.pop_front();
            }
            // the Watch party tab is open, not in a party: ask this Wi-Fi for parties every 5 s
            if (t >= s_lookUntil) lastLook = 0;  // (the tab opened again: ask at once)
            if (s_role == Role::None && t < s_lookUntil && (lastLook == 0 || t - lastLook >= 5000)) {
                sendAll(pkt('L', {}));
                lastLook = t;
            }
            if (s_role == Role::Host) {
                if (t - lastAnnounce >= 1000) {  // on this Wi-Fi
                    sendAll(pkt('A', {clean(s_name, 24), clean(s_show.name, 60)}));
                    lastAnnounce = t;
                }
                if (t - lastState >= 250 || s_stateChanged) {  // the show and the time, 4 a second (at once on a change)
                    std::string p = statePacket();
                    for (const Peer& q : s_peers) sendTo(p, q.addr);
                    lastState = t;
                    s_stateChanged = false;
                }
                bool gone = false;
                for (size_t i = 0; i < s_peers.size(); ++i)
                    if (t - s_peers[i].heard > 20000) {
                        Msg m;
                        m.text = s_peers[i].name + " lost connection.";
                        s_new.push_back(m);
                        s_peers.erase(s_peers.begin() + i--);
                        gone = true;
                    }
                if (gone) sendMembers();
            } else if (s_role == Role::Guest) {
                if (s_connected && (t - lastPing >= 1000 || s_myStateNew)) {
                    char ms[24];
                    snprintf(ms, sizeof ms, "%llu", (unsigned long long)t);
                    // (and the name: a rename shows within 1 s; and the video it has open, loaded or not: at once on a change)
                    sendTo(pkt('P', {ms, clean(s_name, 24), clean(s_myVideo, 160), s_myReady ? "1" : "0", clean(s_myFormat, 120)}), s_peers[0].addr);
                    lastPing = t;
                    s_myStateNew = false;
                }
                if (s_connected && t - s_lastHost > 15000) {
                    s_connected = false;
                    s_status = "Lost the host: trying again...";
                    Target g;
                    g.addr = s_peers[0].addr, g.until = t + 60000;
                    s_targets.push_back(g);
                }
            }
            if (t - lastKnock >= 200 && !s_targets.empty()) {  // hole punching: greet / knock every 0.2 s
                std::string p = s_role == Role::Guest ? pkt('H', {clean(s_name, 24), s_joinCode}) : pkt('K', {clean(s_name, 24)});
                for (size_t i = 0; i < s_targets.size(); ++i) {
                    if (t > s_targets[i].until) {
                        s_targets.erase(s_targets.begin() + i--);
                        if (s_targets.empty() && s_role == Role::Guest && !s_connected) s_status = "No answer from the host.";
                        continue;
                    }
                    sendTo(p, s_targets[i].addr);
                }
                if (s_role == Role::Guest && !s_connected) {  // and on this Wi-Fi (the host may be behind the same router)
                    sockaddr_in bc{};
                    bc.sin_family = AF_INET;
                    bc.sin_port = htons(kPort);
                    bc.sin_addr.s_addr = 0xFFFFFFFFu;
                    if (!s_joinCode.empty()) sendTo(p, bc);
                }
                lastKnock = t;
            }
        }
        svcSleepThread(8 * 1000000LL);
    }
}

// ---- the API ----

void begin(const std::string& name) {
    if (!s_lockInit) LightLock_Init(&s_lock), s_lockInit = true;
    {
        Lock l;
        if (!name.empty() && name != s_name) {
            s_name = name;
            if (s_role == Role::Host && !s_peers.empty()) sendMembers();  // (guests see the new name)
        }
    }
    if (s_thread) return;
    s_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_sock < 0) {
        s_status = "Couldn't open the network.";
        return;
    }
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons(kPort);
    me.sin_addr.s_addr = INADDR_ANY;
    if (bind(s_sock, (sockaddr*)&me, sizeof me) < 0) applog::log("party: couldn't bind port %u", (unsigned)kPort);
    int yes = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    fcntl(s_sock, F_SETFL, fcntl(s_sock, F_GETFL, 0) | O_NONBLOCK);
    s_quit = false;
    s_thread = threadCreate(netThread, nullptr, 48 * 1024, 0x30, 0, false);
}

static void sayBye() {
    std::string p = pkt('B', {});
    for (const Peer& q : s_peers) sendTo(p, q.addr);
}

void setColor(u32 rgb) {
    if (!s_lockInit) LightLock_Init(&s_lock), s_lockInit = true;
    Lock l;
    s_color = rgb;
}

void leave() {
    if (!s_lockInit) return;
    std::string url, code, key;
    {
        Lock l;
        sayBye();
        if (s_role == Role::Host && !s_roomCode.empty()) url = s_roomUrl, code = s_roomCode, key = s_roomKey;
        s_role = Role::None;
        s_connected = false;
        s_peers.clear(), s_targets.clear(), s_members.clear(), s_resend.clear(), s_suggest.clear();
        s_show = Show();
        s_haveState = false;
        s_roomCode.clear(), s_roomKey.clear(), s_joinCode.clear();
        s_status = "Not in a party.";
    }
    if (!url.empty()) http::postJson(url + "/v1/leave", "{\"code\":" + Json::quote(code) + ",\"key\":" + Json::quote(key) + "}");
}

void shutdown() {
    leave();
    s_quit = true;
    if (s_thread) threadJoin(s_thread, U64_MAX), threadFree(s_thread), s_thread = nullptr;
    if (s_roomThread) threadJoin(s_roomThread, U64_MAX), threadFree(s_roomThread), s_roomThread = nullptr;
    if (s_sock >= 0) closesocket(s_sock), s_sock = -1;
}

Role role() {
    if (!s_lockInit) return Role::None;
    Lock l;
    return s_role;
}
bool connected() {
    if (!s_lockInit) return false;
    Lock l;
    return s_role == Role::Host || s_connected;
}
std::string status() {
    if (!s_lockInit) return "";
    Lock l;
    return s_status;
}
std::string myCode() {
    if (!s_lockInit) return "";
    Lock l;
    return s_code;
}
std::vector<Found> found() {
    if (!s_lockInit) return {};
    Lock l;
    return s_found;
}
void look() {
    if (!s_lockInit) return;
    Lock l;
    s_lookUntil = now() + 2000;  // (kept up while the tab is open; parties are asked for while it is)
}
std::vector<std::string> members() {
    if (!s_lockInit) return {};
    Lock l;
    if (s_role == Role::Host) {
        std::vector<std::string> n{s_name + " (host)"};
        for (const Peer& p : s_peers) n.push_back(p.name);
        return n;
    }
    return s_members;
}
std::string hostName() {
    if (!s_lockInit) return "";
    Lock l;
    return s_role == Role::Host ? s_name : s_hostName;
}

void host() {
    Lock l;
    s_role = Role::Host;
    s_connected = true;
    s_peers.clear(), s_targets.clear();
    s_show = Show();
    s_status = "Hosting: others can join now.";
    applog::log("party: hosting");
}

bool letIn(const std::string& code) {
    sockaddr_in a;
    if (!codeRead(code, a)) return false;
    Lock l;
    Target g;
    g.addr = a, g.until = now() + 60000;
    s_targets.push_back(g);
    s_status = "Letting them in (both sides knock for a minute)...";
    return true;
}

static void startJoin(const std::vector<sockaddr_in>& addrs, const std::string& code) {
    s_role = Role::Guest;
    s_connected = false;
    s_peers.clear(), s_targets.clear(), s_members.clear();
    s_haveState = false;
    s_joinCode = code;
    for (const sockaddr_in& a : addrs) {
        Target g;
        g.addr = a, g.until = now() + 60000;
        s_targets.push_back(g);
    }
    Peer h;
    h.addr = addrs.empty() ? sockaddr_in{} : addrs[0];
    s_peers.push_back(h);
    s_status = "Asking the host to let you in...";
}

void joinFound(const Found& f) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = f.ip, a.sin_port = f.port;
    Lock l;
    startJoin({a}, "");
}

bool joinCode(const std::string& code) {
    sockaddr_in a;
    if (!codeRead(code, a)) return false;
    Lock l;
    std::string c;  // (normalised, as the host shows it)
    c = codeMake(a);
    startJoin({a}, c);
    return true;
}

// ---- the rooms service (worker/) ----

struct RoomJob {
    std::string url, code;
    bool hosting;
};
static std::string addrsJson() {
    std::string a = "[";
    if (s_hasPub) a += Json::quote(ipText(s_pub)) + ",";
    a += Json::quote(ipText(localAddr())) + "]";
    return a;
}
static void roomThread(void* arg) {
    RoomJob* j = (RoomJob*)arg;
    for (int k = 0; k < 50 && !s_stunDone; ++k) svcSleepThread(100 * 1000000LL);  // (the code first, if it comes)
    std::string name, addrs;
    {
        Lock l;
        name = s_name, addrs = addrsJson();
    }
    if (j->hosting) {
        http::Response r = http::postJson(j->url + "/v1/host", "{\"v\":1,\"name\":" + Json::quote(name) + ",\"addrs\":" + addrs + "}");
        Json js;
        if (!r.ok || !Json::parse(r.body, js) || js["code"].str().empty()) {
            Lock l;
            s_status = "The rooms service didn't give a room" + (r.error.empty() ? std::string(".") : ": " + r.error);
            delete j;
            s_roomBusy = false;
            return;
        }
        {
            Lock l;
            s_roomCode = js["code"].str(), s_roomKey = js["key"].str(), s_roomUrl = j->url;
            s_status = "Room code: " + s_roomCode;
        }
        std::set<std::string> known;
        while (!s_quit) {  // asks every 2 s who joined, and knocks on their addresses
            threads::parkWhileAway();  // (the HOME Menu has the console)
            std::string code, key;
            {
                Lock l;
                if (s_role != Role::Host || s_roomCode.empty()) break;
                code = s_roomCode, key = s_roomKey;
            }
            http::Response p = http::postJson(j->url + "/v1/poll", "{\"code\":" + Json::quote(code) + ",\"key\":" + Json::quote(key) + "}");
            Json pj;
            if (p.ok && Json::parse(p.body, pj)) {
                const Json& g = pj["guests"];
                for (size_t i = 0; i < g.size(); ++i) {
                    const Json& ad = g[i]["addrs"];
                    for (size_t k = 0; k < ad.size(); ++k) {
                        std::string s = ad[k].str();
                        sockaddr_in a;
                        if (known.count(s) || !parseAddr(s, a)) continue;
                        known.insert(s);
                        Lock l;
                        Target t;
                        t.addr = a, t.until = now() + 60000;
                        s_targets.push_back(t);
                    }
                }
            }
            for (int k = 0; k < 20 && !s_quit; ++k) svcSleepThread(100 * 1000000LL);
        }
    } else {
        http::Response r = http::postJson(j->url + "/v1/join", "{\"v\":1,\"code\":" + Json::quote(j->code) + ",\"name\":" +
                                                                    Json::quote(name) + ",\"addrs\":" + addrs + "}");
        Json js;
        std::vector<sockaddr_in> to;
        if (r.ok && Json::parse(r.body, js)) {
            const Json& ad = js["host"]["addrs"];
            for (size_t k = 0; k < ad.size(); ++k) {
                sockaddr_in a;
                if (parseAddr(ad[k].str(), a)) to.push_back(a);
            }
        }
        Lock l;
        if (to.empty()) {
            s_status = r.status == 404 ? "No room with that code (rooms last 6 hours)." : "The rooms service didn't answer" +
                                                                                             (r.error.empty() ? std::string(".") : ": " + r.error);
        } else {
            startJoin(to, j->code);
        }
    }
    delete j;
    s_roomBusy = false;
}
static void roomStart(const std::string& url, const std::string& code, bool hosting) {
    if (s_roomBusy) return;
    if (s_roomThread) threadJoin(s_roomThread, U64_MAX), threadFree(s_roomThread), s_roomThread = nullptr;
    std::string u = url;
    while (!u.empty() && u.back() == '/') u.pop_back();
    if (u.compare(0, 4, "http") != 0) u = "https://" + u;
    RoomJob* j = new RoomJob{u, code, hosting};
    s_roomBusy = true;
    {
        Lock l;
        s_status = hosting ? "Asking the rooms service for a room..." : "Looking up the room...";
    }
    s_roomThread = threadCreate(roomThread, j, 64 * 1024, 0x31, 0, false);
}
void roomHost(const std::string& serviceUrl) {
    host();
    roomStart(serviceUrl, "", true);
}
void roomJoin(const std::string& serviceUrl, const std::string& code) {
    std::string c;
    for (char ch : code)
        if (isalnum((unsigned char)ch)) c += (char)toupper((unsigned char)ch);
    roomStart(serviceUrl, c, false);
}
std::string roomCode() {
    if (!s_lockInit) return "";
    Lock l;
    return s_roomCode;
}

// ---- show and time ----

void setShow(const Show& s) {
    Lock l;
    if (s.videoId != s_show.videoId || s.helperId != s_show.helperId || s.picking != s_show.picking) s_stateChanged = true;
    s_show = s;
}
void setPlayback(bool playing, double seconds, bool loading) {
    Lock l;
    if (loading != s_loading) s_stateChanged = true;
    s_loading = loading;
    double expect = s_pos + (s_playing ? (now() - s_posAt) / 1000.0 : 0);
    if (playing != s_playing || fabs(seconds - expect) > 1.0) s_stateChanged = true;  // paused, played, a seek: at once
    s_playing = playing, s_pos = seconds, s_posAt = now();
}
bool hostShow(Show& out) {
    if (!s_lockInit) return false;
    Lock l;
    if (!s_haveState) return false;
    out = s_show;
    return true;
}
bool hostPlayback(bool& playing, double& seconds, bool* loading) {
    if (!s_lockInit) return false;
    Lock l;
    if (!s_haveState) return false;
    playing = s_playing;
    if (loading) *loading = s_loading;
    seconds = s_pos + (s_playing ? (now() - s_posAt) / 1000.0 + s_rtt / 2 : 0);
    return true;
}
int roundTripMs() {
    if (!s_lockInit) return 0;
    Lock l;
    return (int)(s_rtt * 1000);
}

static void sendMine(const std::string& text, int react) {
    Lock l;
    if (s_role == Role::None) return;
    u16 id = s_msgId++;
    Msg m;
    m.name = s_name, m.text = text, m.react = react, m.mine = true, m.color = s_color;
    s_new.push_back(m);
    int from = s_role == Role::Host ? 0 : s_myId;
    s_seen.insert((u32)from << 16 | id);
    char f[12], i[12], r[12];
    snprintf(f, sizeof f, "%d", from), snprintf(i, sizeof i, "%u", id), snprintf(r, sizeof r, "%d", react);
    std::string p = react >= 0 ? pkt('R', {f, i, clean(s_name, 24), r, colorField(s_color)})
                               : pkt('C', {f, i, clean(s_name, 24), clean(text, 200), colorField(s_color)});
    for (const Peer& q : s_peers) queueOut(p, q.addr);  // (a guest: to the host, who passes it on)
}
void setMyFormat(const std::string& f) {
    if (!s_lockInit) return;
    Lock l;
    if (f != s_myFormat) s_myStateNew = true;
    s_myFormat = f;
}
std::string guestLite(const std::string& helper) {
    if (!s_lockInit) return "";
    Lock l;
    if (s_role != Role::Host) return "";
    for (const Peer& p : s_peers) {
        size_t bar = p.fmt.find('|');
        if (bar != std::string::npos && p.fmt.compare(0, bar, helper) == 0) return p.fmt.substr(bar + 1);
    }
    return "";
}
void setMyState(const std::string& videoId, bool ready) {
    if (!s_lockInit) return;
    Lock l;
    if (videoId != s_myVideo || ready != s_myReady) s_myStateNew = true;
    s_myVideo = videoId, s_myReady = ready;
}
std::vector<std::string> notReady() {
    if (!s_lockInit) return {};
    Lock l;
    std::vector<std::string> n;
    if (s_role != Role::Host) return n;
    for (const Peer& p : s_peers)
        if (p.video != s_show.videoId || !p.ready) n.push_back(p.name);
    return n;
}

void suggest(const Show& s) {
    Lock l;
    if (s_role != Role::Guest || s_peers.empty()) return;
    queueOut(pkt('G', {clean(s.type, 20), clean(s.metaId, 120), clean(s.videoId, 160), clean(s.name, 60), clean(s.label, 60),
                       clean(s.poster, 300)}),
             s_peers[0].addr);
}
std::vector<Suggestion> suggestions() {
    if (!s_lockInit) return {};
    Lock l;
    return s_suggest;
}
void dropSuggestion(const std::string& videoId) {
    Lock l;
    for (size_t i = 0; i < s_suggest.size(); ++i)
        if (s_suggest[i].show.videoId == videoId) s_suggest.erase(s_suggest.begin() + i--);
}
int takeNewSuggestions() {
    if (!s_lockInit) return 0;
    Lock l;
    int n = s_suggestNew;
    s_suggestNew = 0;
    return n;
}

void say(const std::string& text) {
    if (!text.empty()) sendMine(text, -1);
}
void react(int k) {
    if (k >= 0 && k < kReactions) sendMine("", k);
}
std::vector<Msg> takeNew() {
    if (!s_lockInit) return {};
    Lock l;
    std::vector<Msg> out;
    out.swap(s_new);
    return out;
}

}  // namespace party
