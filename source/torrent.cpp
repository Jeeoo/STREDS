#include "torrent.h"
#include "brand.h"
#include "memwatch.h"

#include <3ds.h>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/sha1.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#include "bencode.h"

// ------------------------------------------------------------------ helpers --

namespace {

const int kBlock = 16 * 1024;           // request size (the BitTorrent norm)
const int kPipeline = 24;               // requests in flight per peer
const int kMaxPeers = 20;               // open peer connections
const int kMaxConnecting = 8;
const int64_t kMaxPieceLen = 8 << 20;
const u64 kOpenTimeoutMs = 180 * 1000;  // give up finding the file list
const uint16_t kOurPort = 6881;         // announced only; we don't listen

u64 nowMs() { return osGetTime(); }

uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }
void put32(std::string& s, uint32_t v) {
    s += (char)(v >> 24);
    s += (char)(v >> 16);
    s += (char)(v >> 8);
    s += (char)v;
}
void put16(std::string& s, uint16_t v) {
    s += (char)(v >> 8);
    s += (char)v;
}
void put64(std::string& s, uint64_t v) {
    put32(s, (uint32_t)(v >> 32));
    put32(s, (uint32_t)v);
}

uint32_t rnd32() {
    static uint32_t x = 0;
    if (!x) x = (uint32_t)(osGetTime() ^ svcGetSystemTick()) | 1;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hexVal(s[i + 1]) >= 0 && hexVal(s[i + 2]) >= 0) {
            out += (char)(hexVal(s[i + 1]) * 16 + hexVal(s[i + 2]));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string urlEncode(const uint8_t* p, size_t n) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = p[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}
std::string urlEncode(const std::string& s) { return urlEncode((const uint8_t*)s.data(), s.size()); }

// "urn:btih:" value: 40 hex characters or 32 base32 characters.
bool parseInfoHash(const std::string& v, uint8_t out[20]) {
    if (v.size() == 40) {
        for (int i = 0; i < 20; ++i) {
            int a = hexVal(v[2 * i]), b = hexVal(v[2 * i + 1]);
            if (a < 0 || b < 0) return false;
            out[i] = (uint8_t)(a * 16 + b);
        }
        return true;
    }
    if (v.size() == 32) {
        uint64_t acc = 0;
        int bits = 0, k = 0;
        for (char c : v) {
            int x = (c >= 'A' && c <= 'Z') ? c - 'A' : (c >= 'a' && c <= 'z') ? c - 'a' : (c >= '2' && c <= '7') ? c - '2' + 26 : -1;
            if (x < 0) return false;
            acc = acc << 5 | (uint64_t)x;
            bits += 5;
            if (bits >= 8) {
                bits -= 8;
                out[k++] = (uint8_t)(acc >> bits);
            }
        }
        return k == 20;
    }
    return false;
}

bool resolveHost(const std::string& host, uint16_t port, sockaddr_in& out) {
    memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) return true;
    addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    bool ok = false;
    for (addrinfo* a = res; a; a = a->ai_next)
        if (a->ai_family == AF_INET) {
            out.sin_addr = ((sockaddr_in*)a->ai_addr)->sin_addr;
            ok = true;
            break;
        }
    freeaddrinfo(res);
    return ok;
}

// "udp://host:port/announce" -> host, port
bool splitHostPort(const std::string& url, size_t schemeLen, std::string& host, uint16_t& port) {
    std::string rest = url.substr(schemeLen);
    size_t slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    size_t colon = rest.rfind(':');
    if (colon == std::string::npos) return false;
    host = rest.substr(0, colon);
    int p = atoi(rest.c_str() + colon + 1);
    if (host.empty() || p <= 0 || p > 65535) return false;
    port = (uint16_t)p;
    return true;
}

bool hasVideoExtension(const std::string& path) {
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = (char)tolower((unsigned char)c);
    return ext == "mp4" || ext == "m4v" || ext == "mkv" || ext == "moflex" || ext == "avi" || ext == "webm" ||
           ext == "mov" || ext == "ts";
}

const char* kDefaultTrackers[] = {
    "udp://tracker.opentrackr.org:1337/announce", "udp://open.demonii.com:1337/announce",
    "udp://open.stealth.si:80/announce",          "udp://tracker.torrent.eu.org:451/announce",
    "udp://exodus.desync.com:6969/announce",      "udp://explodie.org:6969/announce",
    "udp://tracker.dler.org:6969/announce",       "udp://tracker.openbittorrent.com:6969/announce",
};

struct HostPort {
    const char* host;
    uint16_t port;
};
const HostPort kDhtBootstrap[] = {
    {"router.bittorrent.com", 6881},
    {"router.utorrent.com", 6881},
    {"dht.transmissionbt.com", 6881},
    {"dht.libtorrent.org", 25401},
};

}  // namespace

namespace torrent {

std::string makeMagnet(const std::string& infoHashHex, int fileIdx, const std::vector<std::string>& trackers,
                       const std::string& name) {
    std::string m = "magnet:?xt=urn:btih:" + infoHashHex;
    if (fileIdx >= 0) m += "&so=" + std::to_string(fileIdx);
    if (!name.empty()) m += "&dn=" + urlEncode(name);
    for (const std::string& t : trackers) m += "&tr=" + urlEncode(t);
    return m;
}

bool isMagnet(const std::string& url) { return url.compare(0, 7, "magnet:") == 0; }

}  // namespace torrent

// ------------------------------------------------------------------- engine --

struct TorrentStream::Impl {
    struct Known {
        uint32_t ip = 0;  // network order
        uint16_t port = 0;
        int fails = 0;
        u64 retryAt = 0;
        bool connected = false;
    };
    struct Req {
        int piece, block;
        u64 at;
    };
    struct Peer {
        int fd = -1;
        uint64_t key = 0;
        uint32_t ip = 0;
        uint16_t port = 0;
        int state = 0;  // 0 connecting, 1 waiting for handshake, 2 active
        bool everActive = false;
        u64 since = 0, lastRecv = 0, lastSend = 0, chokedSince = 0;
        std::string in, out;
        size_t inPos = 0;
        int utMeta = 0, utPex = 0;  // their extension ids
        bool chokingUs = true, weInterested = false, interestedInUs = false, weChoking = true;
        bool haveAll = false;
        std::vector<uint8_t> bits;
        std::vector<Req> reqs;
        int metaPiece = -1;
        bool dead = false;
    };
    struct Partial {
        uint8_t* data = nullptr;
        int len = 0, blocks = 0, received = 0;
        std::vector<uint8_t> got, reqCount;
        std::vector<u64> reqAt;
    };
    struct Cached {
        uint8_t* data = nullptr;
        int len = 0;
        u64 lastUse = 0;
    };
    struct FileInfo {
        std::string path;
        int64_t length = 0, offset = 0;
    };

    TorrentStream* owner = nullptr;
    LightLock lock;
    CondVar cond;
    uint8_t hash[20];
    uint8_t peerId[20];
    std::vector<std::string> trackers;
    int wantFile = -1;
    volatile bool quit = false, aborted = false;
    bool failed = false;
    std::string error;

    // Torrent info ("metadata"), fetched from peers.
    bool haveMeta = false;
    std::string meta;
    int64_t metaSize = 0;
    std::vector<uint8_t> metaGot;
    std::vector<u64> metaReqAt;
    int64_t pieceLen = 0, totalLen = 0;
    int numPieces = 0;
    std::string pieceHashes;
    std::vector<FileInfo> files;
    int64_t fileOff = 0, fileLen = 0;
    std::string fileName;
    bool fileReady = false;

    // Pieces in RAM.
    std::map<int, Partial> partial;
    std::map<int, Cached> cache;
    int64_t memUsed = 0, memBudget = 0;
    u64 useCounter = 0;
    int winFirst = 0, winLast = -1;

    std::map<uint64_t, Known> known;
    std::vector<Peer*> peers;
    int peerLimit = kMaxPeers;

    uint64_t downloaded = 0, uploaded = 0, speedBytes = 0;
    u64 speedAt = 0, lastTick = 0, lastChokeRound = 0;
    int speedKBs = 0;

    Thread engineThread = nullptr, udpThread = nullptr, httpThread = nullptr;

    // ---- peers list ----

    void addPeer(uint32_t ip, uint16_t port) {
        if (!ip || !port || known.size() > 3000) return;
        uint64_t k = (uint64_t)ip << 16 | port;
        if (known.count(k)) return;
        Known& n = known[k];
        n.ip = ip;
        n.port = port;
    }
    void addCompactPeers(const std::string& s) {
        for (size_t i = 0; i + 6 <= s.size(); i += 6) {
            uint32_t ip;
            memcpy(&ip, s.data() + i, 4);
            addPeer(ip, rd16((const uint8_t*)s.data() + i + 4));
        }
    }
    int connectedCount() {
        int n = 0;
        for (Peer* p : peers)
            if (p->state == 2) ++n;
        return n;
    }

    // ---- pieces ----

    int pieceSize(int i) const { return i == numPieces - 1 ? (int)(totalLen - (int64_t)i * pieceLen) : (int)pieceLen; }
    static bool peerHas(const Peer& p, int i) {
        return p.haveAll || ((size_t)(i / 8) < p.bits.size() && (p.bits[i / 8] & (0x80 >> (i % 8))));
    }

    void updateWindow() {
        if (!haveMeta) return;
        int64_t abs = fileOff + std::min<int64_t>((int64_t)owner->pos_, fileLen > 0 ? fileLen - 1 : 0);
        winFirst = (int)(abs / pieceLen);
        int lastFilePiece = (int)((fileOff + fileLen - 1) / pieceLen);
        int64_t ahead = std::min<int64_t>(memBudget * 6 / 10, 16 << 20);
        int count = (int)std::max<int64_t>(3, ahead / pieceLen);
        winLast = std::min(lastFilePiece, winFirst + count - 1);
    }

    void freeCached(std::map<int, Cached>::iterator it) {
        memUsed -= it->second.len;
        free(it->second.data);
        cache.erase(it);
    }

    // Frees memory for `need` more bytes: kept pieces outside the window
    // (least recently used first), then idle partial pieces outside it.
    bool makeRoom(int64_t need) {
        while (memUsed + need > memBudget) {
            auto victim = cache.end();
            for (auto it = cache.begin(); it != cache.end(); ++it) {
                if (it->first >= winFirst - 1 && it->first <= winLast) continue;
                if (victim == cache.end() || it->second.lastUse < victim->second.lastUse) victim = it;
            }
            if (victim != cache.end()) {
                freeCached(victim);
                continue;
            }
            auto pv = partial.end();
            for (auto it = partial.begin(); it != partial.end(); ++it) {
                if (it->first >= winFirst && it->first <= winLast) continue;
                bool busy = false;
                for (uint8_t c : it->second.reqCount) busy = busy || c;
                if (!busy) { pv = it; break; }
            }
            if (pv == partial.end()) return false;
            memUsed -= pv->second.len;
            free(pv->second.data);
            partial.erase(pv);
        }
        return true;
    }

    Partial* getPartial(int i, bool create) {
        auto it = partial.find(i);
        if (it != partial.end()) return &it->second;
        if (!create) return nullptr;
        int len = pieceSize(i);
        if (!makeRoom(len)) return nullptr;
        uint8_t* data = (uint8_t*)malloc(len);
        if (!data) {
            memBudget = std::max<int64_t>(memUsed, pieceLen * 3);  // the heap is fuller than planned
            return nullptr;
        }
        Partial& p = partial[i];
        p.data = data;
        p.len = len;
        p.blocks = (len + kBlock - 1) / kBlock;
        p.got.assign(p.blocks, 0);
        p.reqCount.assign(p.blocks, 0);
        p.reqAt.assign(p.blocks, 0);
        memUsed += len;
        return &p;
    }

    void releaseReqs(Peer& p) {
        for (const Req& r : p.reqs) {
            auto it = partial.find(r.piece);
            if (it != partial.end() && it->second.reqCount[r.block]) --it->second.reqCount[r.block];
        }
        p.reqs.clear();
    }

    // ---- messages ----

    void sendMsg(Peer& p, uint8_t id, const std::string& payload = "") {
        put32(p.out, (uint32_t)payload.size() + 1);
        p.out += (char)id;
        p.out += payload;
    }
    void sendExt(Peer& p, uint8_t extId, const std::string& payload) {
        std::string s(1, (char)extId);
        s += payload;
        sendMsg(p, 20, s);
    }
    void sendInterested(Peer& p) {
        if (p.weInterested || p.state != 2) return;
        p.weInterested = true;
        sendMsg(p, 2);
    }

    void onHandshake(Peer& p) {
        p.state = 2;
        p.everActive = true;
        p.chokedSince = nowMs();
        known[p.key].fails = 0;
        std::string hs = "d1:md11:ut_metadatai1e6:ut_pexi2ee";
        if (haveMeta) hs += "13:metadata_sizei" + std::to_string(meta.size()) + "e";
        hs += "1:pi" + std::to_string(kOurPort) + "e4:reqqi250e1:v" APP_NAME_LEN ":" APP_NAME "e";
        sendExt(p, 0, hs);
        for (auto& kv : cache) {
            std::string s;
            put32(s, (uint32_t)kv.first);
            sendMsg(p, 4, s);
        }
        if (haveMeta) sendInterested(p);
    }

    void setBit(Peer& p, int i) {
        if (i < 0 || i > 1 << 22) return;
        if ((size_t)(i / 8) >= p.bits.size()) p.bits.resize(i / 8 + 1, 0);
        p.bits[i / 8] |= (uint8_t)(0x80 >> (i % 8));
    }

    void onBlock(Peer& p, int idx, int begin, const uint8_t* data, int len) {
        int b = begin / kBlock;
        for (size_t k = 0; k < p.reqs.size(); ++k)
            if (p.reqs[k].piece == idx && p.reqs[k].block == b) {
                auto it = partial.find(idx);
                if (it != partial.end() && it->second.reqCount[b]) --it->second.reqCount[b];
                p.reqs.erase(p.reqs.begin() + k);
                break;
            }
        auto it = partial.find(idx);
        if (it == partial.end()) return;
        Partial& pt = it->second;
        if (begin % kBlock || b >= pt.blocks || pt.got[b]) return;
        int expect = std::min(kBlock, pt.len - begin);
        if (len != expect) return;
        memcpy(pt.data + begin, data, len);
        pt.got[b] = 1;
        ++pt.received;
        downloaded += len;
        speedBytes += len;
        if (pt.received < pt.blocks) return;

        uint8_t sum[20];
        mbedtls_sha1_ret(pt.data, pt.len, sum);
        if (memcmp(sum, pieceHashes.data() + (size_t)idx * 20, 20) != 0) {
            // Bad data: fetch the piece again.
            std::fill(pt.got.begin(), pt.got.end(), 0);
            pt.received = 0;
            return;
        }
        Cached& c = cache[idx];
        c.data = pt.data;
        c.len = pt.len;
        c.lastUse = ++useCounter;
        partial.erase(it);
        CondVar_Broadcast(&cond);
        std::string have;
        put32(have, (uint32_t)idx);
        for (Peer* q : peers)
            if (q->state == 2) sendMsg(*q, 4, have);
    }

    void onMetadataMsg(Peer& p, const uint8_t* d, int n) {
        BValue msg;
        size_t used = bdecode((const char*)d, n, msg);
        if (!used) return;
        int type = (int)msg["msg_type"].num(-1);
        int piece = (int)msg["piece"].num(-1);
        if (type == 0) {  // they ask us
            if (haveMeta && piece >= 0 && (int64_t)piece * kBlock < (int64_t)meta.size()) {
                std::string body = meta.substr((size_t)piece * kBlock, kBlock);
                sendExt(p, (uint8_t)p.utMeta,
                        "d8:msg_typei1e5:piecei" + std::to_string(piece) + "e10:total_sizei" + std::to_string(meta.size()) +
                            "ee" + body);
            } else if (p.utMeta) {
                sendExt(p, (uint8_t)p.utMeta, "d8:msg_typei2e5:piecei" + std::to_string(piece) + "ee");
            }
            return;
        }
        if (p.metaPiece == piece) p.metaPiece = -1;
        if (type != 1 || haveMeta || metaSize <= 0 || piece < 0 || (size_t)piece >= metaGot.size()) return;
        int expect = (int)std::min<int64_t>(kBlock, metaSize - (int64_t)piece * kBlock);
        if ((int)(n - used) != expect || metaGot[piece]) return;
        memcpy(&meta[(size_t)piece * kBlock], d + used, expect);
        metaGot[piece] = 1;
        for (uint8_t g : metaGot)
            if (!g) return;

        uint8_t sum[20];
        mbedtls_sha1_ret((const uint8_t*)meta.data(), meta.size(), sum);
        if (memcmp(sum, hash, 20) != 0 || !parseInfo()) {
            metaSize = 0;  // wrong data: start over (maybe with another peer's size)
            metaGot.clear();
            meta.clear();
            return;
        }
    }

    bool parseInfo() {
        BValue info;
        if (!bdecode(meta.data(), meta.size(), info) || !info.isDict()) return false;
        pieceLen = info["piece length"].num();
        pieceHashes = info["pieces"].str();
        if (pieceLen <= 0 || pieceHashes.empty() || pieceHashes.size() % 20) return false;
        numPieces = (int)(pieceHashes.size() / 20);
        files.clear();
        totalLen = 0;
        const std::string& name = info["name"].str();
        if (info["files"].isList()) {
            for (const BValue& f : info["files"].list) {
                FileInfo fi;
                fi.length = f["length"].num();
                fi.offset = totalLen;
                fi.path = name;
                for (const BValue& part : f["path"].list) fi.path += "/" + part.str();
                totalLen += fi.length;
                files.push_back(fi);
            }
        } else {
            FileInfo fi;
            fi.length = info["length"].num();
            fi.path = name;
            totalLen = fi.length;
            files.push_back(fi);
        }
        if (files.empty() || totalLen <= 0 || (totalLen + pieceLen - 1) / pieceLen != numPieces) return false;

        haveMeta = true;
        if (pieceLen > kMaxPieceLen) {
            fail("this torrent's pieces are too big for the 3DS's memory");
            return true;
        }
        int pick = -1;
        if (wantFile >= 0 && wantFile < (int)files.size()) pick = wantFile;
        for (int pass = 0; pass < 2 && pick < 0; ++pass)
            for (int i = 0; i < (int)files.size(); ++i) {
                if (pass == 0 && !hasVideoExtension(files[i].path)) continue;
                if (pick < 0 || files[i].length > files[pick].length) pick = i;
            }
        if (pick < 0 || files[pick].length <= 0) {
            fail("no video file in this torrent");
            return true;
        }
        fileOff = files[pick].offset;
        fileLen = files[pick].length;
        fileName = files[pick].path;

        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        memBudget = std::max<int64_t>(memwatch::shortGiven() ? 8 << 20 : n3ds ? 40 << 20 : 14 << 20, pieceLen * 4);
        fileReady = true;
        for (Peer* p : peers) sendInterested(*p);
        CondVar_Broadcast(&cond);
        return true;
    }

    void fail(const std::string& why) {
        if (!failed) error = why;
        failed = true;
        CondVar_Broadcast(&cond);
    }

    bool onMessage(Peer& p, uint8_t id, const uint8_t* d, int n) {
        switch (id) {
            case 0:  // choke
                p.chokingUs = true;
                p.chokedSince = nowMs();
                releaseReqs(p);
                break;
            case 1: p.chokingUs = false; break;
            case 2: p.interestedInUs = true; break;
            case 3: p.interestedInUs = false; break;
            case 4:
                if (n >= 4) setBit(p, (int)rd32(d));
                break;
            case 5: p.bits.assign(d, d + n); break;
            case 6: {  // request: share pieces we keep
                if (n < 12 || p.weChoking || p.out.size() > (1u << 20)) break;
                int idx = (int)rd32(d), begin = (int)rd32(d + 4), len = (int)rd32(d + 8);
                auto it = cache.find(idx);
                if (it == cache.end() || len <= 0 || len > 2 * kBlock || begin < 0 || begin + len > it->second.len) break;
                std::string s;
                put32(s, 9 + len);
                s += (char)7;
                put32(s, idx);
                put32(s, begin);
                s.append((const char*)it->second.data + begin, len);
                p.out += s;
                uploaded += len;
                break;
            }
            case 7:
                if (n >= 8) onBlock(p, (int)rd32(d), (int)rd32(d + 4), d + 8, n - 8);
                break;
            case 0x0E: p.haveAll = true; break;
            case 20: {
                if (n < 1) break;
                if (d[0] == 0) {
                    BValue hs;
                    if (!bdecode((const char*)d + 1, n - 1, hs)) break;
                    p.utMeta = (int)hs["m"]["ut_metadata"].num();
                    p.utPex = (int)hs["m"]["ut_pex"].num();
                    int64_t size = hs["metadata_size"].num();
                    if (!haveMeta && metaSize == 0 && size > 0 && size < (10 << 20)) {
                        metaSize = size;
                        meta.assign((size_t)size, '\0');
                        metaGot.assign((size_t)((size + kBlock - 1) / kBlock), 0);
                        metaReqAt.assign(metaGot.size(), 0);
                    }
                } else if (d[0] == 1) {
                    onMetadataMsg(p, d + 1, n - 1);
                } else if (d[0] == 2) {
                    BValue pex;
                    if (bdecode((const char*)d + 1, n - 1, pex)) addCompactPeers(pex["added"].str());
                }
                break;
            }
            default: break;
        }
        return true;
    }

    bool parseInput(Peer& p) {
        for (;;) {
            size_t avail = p.in.size() - p.inPos;
            const uint8_t* d = (const uint8_t*)p.in.data() + p.inPos;
            if (p.state == 1) {
                if (avail < 68) break;
                if (d[0] != 19 || memcmp(d + 1, "BitTorrent protocol", 19) != 0 || memcmp(d + 28, hash, 20) != 0) return false;
                p.inPos += 68;
                onHandshake(p);
                continue;
            }
            if (avail < 4) break;
            uint32_t len = rd32(d);
            if (len > (1u << 20) + 64) return false;
            if (avail < 4 + (size_t)len) break;
            if (len > 0 && !onMessage(p, d[4], d + 5, (int)len - 1)) return false;
            p.inPos += 4 + len;
        }
        if (p.inPos == p.in.size()) {
            p.in.clear();
            p.inPos = 0;
        } else if (p.inPos > 256 * 1024) {
            p.in.erase(0, p.inPos);
            p.inPos = 0;
        }
        return true;
    }

    // ---- sockets ----

    void sendHandshake(Peer& p) {
        std::string hs;
        hs += (char)19;
        hs += "BitTorrent protocol";
        const char reserved[8] = {0, 0, 0, 0, 0, 0x10, 0, 0};  // extension protocol
        hs.append(reserved, 8);
        hs.append((const char*)hash, 20);
        hs.append((const char*)peerId, 20);
        p.out = hs + p.out;
        p.state = 1;
        p.since = nowMs();
    }

    void connectTo(Known& k, uint64_t key) {
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (fd < 0) {
            peerLimit = std::max(2, (int)peers.size());  // out of sockets
            return;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = k.ip;
        a.sin_port = htons(k.port);
        Peer* p = new Peer();
        p->fd = fd;
        p->key = key;
        p->ip = k.ip;
        p->port = k.port;
        p->since = p->lastRecv = p->lastSend = nowMs();
        k.connected = true;
        int r = connect(fd, (sockaddr*)&a, sizeof a);
        if (r == 0) sendHandshake(*p);
        else if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EALREADY) p->dead = true;
        peers.push_back(p);
    }

    void flush(Peer& p) {
        while (!p.out.empty()) {
            int n = send(p.fd, p.out.data(), std::min<size_t>(p.out.size(), 64 * 1024), 0);
            if (n > 0) {
                p.out.erase(0, n);
                p.lastSend = nowMs();
            } else {
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) p.dead = true;
                break;
            }
        }
    }

    void receive(Peer& p) {
        static uint8_t buf[32 * 1024];
        for (int i = 0; i < 16; ++i) {
            int n = recv(p.fd, buf, sizeof buf, 0);
            if (n > 0) {
                p.in.append((const char*)buf, n);
                p.lastRecv = nowMs();
                continue;
            }
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) p.dead = true;
            break;
        }
        if (!p.dead && !parseInput(p)) p.dead = true;
    }

    void dropPeer(Peer* p) {
        releaseReqs(*p);
        if (p->fd >= 0) closesocket(p->fd);
        auto it = known.find(p->key);
        if (it != known.end()) {
            Known& k = it->second;
            k.connected = false;
            if (!p->everActive) {
                ++k.fails;
                k.retryAt = nowMs() + 30000ULL * k.fails;
            } else {
                k.retryAt = nowMs() + 60000;
            }
        }
        delete p;
    }

    // ---- scheduling ----

    void requestBlocks(Peer& p, u64 now) {
        if (!haveMeta || !fileReady || p.state != 2 || p.chokingUs) return;
        for (int i = winFirst; i <= winLast && (int)p.reqs.size() < kPipeline; ++i) {
            if (cache.count(i) || !peerHas(p, i)) continue;
            Partial* pt = getPartial(i, true);
            if (!pt) break;  // no memory for more pieces right now
            bool urgent = i <= winFirst + 1;
            for (int b = 0; b < pt->blocks && (int)p.reqs.size() < kPipeline; ++b) {
                if (pt->got[b]) continue;
                bool ok = pt->reqCount[b] == 0;
                if (!ok && urgent && pt->reqCount[b] < 3 && now - pt->reqAt[b] > 4000) {
                    // Slow block the player is waiting for: ask another peer too.
                    ok = true;
                    for (const Req& r : p.reqs)
                        if (r.piece == i && r.block == b) ok = false;
                }
                if (!ok) continue;
                std::string s;
                put32(s, (uint32_t)i);
                put32(s, (uint32_t)(b * kBlock));
                put32(s, (uint32_t)std::min(kBlock, pt->len - b * kBlock));
                sendMsg(p, 6, s);
                ++pt->reqCount[b];
                pt->reqAt[b] = now;
                p.reqs.push_back({i, b, now});
            }
        }
    }

    void requestMetadata(Peer& p, u64 now) {
        if (haveMeta || metaSize <= 0 || p.state != 2 || !p.utMeta || p.metaPiece >= 0) return;
        for (size_t i = 0; i < metaGot.size(); ++i) {
            if (metaGot[i] || (metaReqAt[i] && now - metaReqAt[i] < 8000)) continue;
            metaReqAt[i] = now;
            p.metaPiece = (int)i;
            sendExt(p, (uint8_t)p.utMeta, "d8:msg_typei0e5:piecei" + std::to_string(i) + "ee");
            return;
        }
    }

    void tick(u64 now) {
        updateWindow();

        // Timeouts.
        for (Peer* p : peers) {
            if (p->dead) continue;
            if (p->state == 0 && now - p->since > 7000) p->dead = true;
            else if (p->state == 1 && now - p->since > 12000) p->dead = true;
            else if (p->state == 2) {
                if (now - p->lastRecv > 120000) p->dead = true;
                if (!p->reqs.empty() && now - p->reqs.front().at > 25000) p->dead = true;  // snubbed us
                if (p->metaPiece >= 0 && now - p->since > 20000 && !haveMeta) {
                    bool stale = metaReqAt.size() > (size_t)p->metaPiece && now - metaReqAt[p->metaPiece] > 8000;
                    if (stale) p->metaPiece = -1;
                }
                // Choking us for long while other peers wait to be tried.
                if (p->chokingUs && now - p->chokedSince > 60000 && (int)peers.size() >= peerLimit) p->dead = true;
                if (now - p->lastSend > 90000) put32(p->out, 0);  // keep-alive
            }
        }
        for (size_t i = 0; i < peers.size();) {
            if (peers[i]->dead) {
                dropPeer(peers[i]);
                peers.erase(peers.begin() + i);
            } else {
                ++i;
            }
        }

        // More connections.
        int connecting = 0;
        for (Peer* p : peers)
            if (p->state < 2) ++connecting;
        while ((int)peers.size() < peerLimit && connecting < kMaxConnecting) {
            Known* best = nullptr;
            uint64_t bestKey = 0;
            for (auto& kv : known) {
                Known& k = kv.second;
                if (k.connected || k.fails >= 4 || k.retryAt > now) continue;
                if (!best || k.fails < best->fails) {
                    best = &k;
                    bestKey = kv.first;
                    if (k.fails == 0) break;
                }
            }
            if (!best) break;
            size_t before = peers.size();
            connectTo(*best, bestKey);
            if (peers.size() == before) break;
            ++connecting;
        }

        // Sharing: unchoke up to 4 interested peers, every 10 s.
        if (now - lastChokeRound > 10000) {
            lastChokeRound = now;
            int unchoked = 0;
            for (Peer* p : peers) {
                if (p->state != 2) continue;
                bool want = p->interestedInUs && unchoked < 4 && !cache.empty();
                if (want) ++unchoked;
                if (want == !p->weChoking) continue;
                p->weChoking = !want;
                sendMsg(*p, want ? 1 : 0);
            }
        }

        for (Peer* p : peers) {
            requestMetadata(*p, now);
            requestBlocks(*p, now);
        }

        if (now - speedAt >= 1000) {
            speedKBs = (int)(speedBytes * 1000 / (now - speedAt) / 1024);
            speedBytes = 0;
            speedAt = now;
        }
    }

    void engineRun() {
        std::vector<pollfd> fds;
        std::vector<Peer*> order;
        LightLock_Lock(&lock);
        while (!quit) {
            fds.clear();
            order.clear();
            for (Peer* p : peers) {
                pollfd f;
                f.fd = p->fd;
                f.events = POLLIN;
                if (p->state == 0 || !p->out.empty()) f.events |= POLLOUT;
                f.revents = 0;
                fds.push_back(f);
                order.push_back(p);
            }
            LightLock_Unlock(&lock);
            if (fds.empty()) svcSleepThread(20000000LL);
            else poll(fds.data(), fds.size(), 20);
            LightLock_Lock(&lock);
            if (quit) break;

            u64 now = nowMs();
            for (size_t i = 0; i < order.size(); ++i) {
                Peer& p = *order[i];
                short ev = fds[i].revents;
                if (p.dead || !ev) continue;
                if (p.state == 0) {
                    if (ev & (POLLERR | POLLHUP | POLLNVAL)) { p.dead = true; continue; }
                    if (ev & POLLOUT) {
                        int err = 0;
                        socklen_t len = sizeof err;
                        if (getsockopt(p.fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err != 0) { p.dead = true; continue; }
                        sendHandshake(p);
                    }
                    continue;
                }
                if (ev & POLLIN) receive(p);
                if (!p.dead && (ev & (POLLERR | POLLNVAL))) p.dead = true;
                if (!p.dead && (ev & POLLHUP) && !(ev & POLLIN)) p.dead = true;
            }
            if (now - lastTick >= 100) {
                lastTick = now;
                tick(now);
            }
            for (Peer* p : peers)
                if (!p->dead && p->state > 0 && !p->out.empty()) flush(*p);
        }
        for (Peer* p : peers) dropPeer(p);
        peers.clear();
        LightLock_Unlock(&lock);
    }

    // ---- discovery: UDP trackers and DHT on one UDP socket ----

    struct UdpTracker {
        std::string host;
        uint16_t port = 0;
        sockaddr_in addr;
        bool resolved = false, dead = false;
        int stage = 0;  // 0 idle, 1 connecting, 2 announcing
        uint32_t tid = 0;
        uint64_t conn = 0;
        u64 sentAt = 0, nextAt = 0;
        int tries = 0;
    };
    struct DhtNode {
        uint8_t dist[20];
        uint32_t ip;
        uint16_t port;
        bool queried = false;
    };

    void udpSend(int fd, const sockaddr_in& to, const std::string& s) { sendto(fd, s.data(), s.size(), 0, (const sockaddr*)&to, sizeof to); }

    void trackerSend(int fd, UdpTracker& t, u64 now) {
        t.tid = rnd32();
        t.sentAt = now;
        ++t.tries;
        std::string s;
        if (t.stage == 1) {
            put64(s, 0x41727101980ULL);
            put32(s, 0);
            put32(s, t.tid);
        } else {
            LightLock_Lock(&lock);
            int64_t left = haveMeta ? fileLen : 1 << 30;
            uint64_t down = downloaded, up = uploaded;
            LightLock_Unlock(&lock);
            put64(s, t.conn);
            put32(s, 1);
            put32(s, t.tid);
            s.append((const char*)hash, 20);
            s.append((const char*)peerId, 20);
            put64(s, down);
            put64(s, (uint64_t)left);
            put64(s, up);
            put32(s, 2);  // started
            put32(s, 0);
            put32(s, rnd32());
            put32(s, 0xFFFFFFFFu);  // as many peers as it will give
            put16(s, kOurPort);
        }
        udpSend(fd, t.addr, s);
    }

    void udpRun() {
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
        if (fd < 0) return;
        sockaddr_in local;
        memset(&local, 0, sizeof local);
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = 0;
        bind(fd, (sockaddr*)&local, sizeof local);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

        std::vector<UdpTracker> trackersU;
        std::set<std::string> seen;
        for (const std::string& url : trackers) {
            UdpTracker t;
            if (url.compare(0, 6, "udp://") != 0 || !splitHostPort(url, 6, t.host, t.port)) continue;
            if (!seen.insert(t.host + ":" + std::to_string(t.port)).second) continue;
            trackersU.push_back(t);
        }

        uint8_t nodeId[20];
        for (uint8_t& b : nodeId) b = (uint8_t)rnd32();
        std::vector<DhtNode> nodes;
        std::set<uint64_t> nodeAddrs;
        struct Inflight {
            size_t node;
            u64 at;
        };
        std::map<uint16_t, Inflight> inflight;
        uint16_t nextT = (uint16_t)rnd32();
        size_t bootIdx = 0;
        int queries = 0;
        u64 lookupDoneAt = 0;
        bool lookupDone = false;

        auto addNode = [&](const uint8_t* id, uint32_t ip, uint16_t port) {
            if (!ip || !port || nodes.size() >= 600) return;
            uint64_t key = (uint64_t)ip << 16 | port;
            if (!nodeAddrs.insert(key).second) return;
            DhtNode n;
            for (int i = 0; i < 20; ++i) n.dist[i] = id ? (uint8_t)(id[i] ^ hash[i]) : 0;
            n.ip = ip;
            n.port = port;
            nodes.push_back(n);
        };

        static char buf[2048];
        while (!quit) {
            u64 now = nowMs();

            // One DNS lookup per round, so a slow one doesn't hold up the rest.
            bool resolvedOne = false;
            for (UdpTracker& t : trackersU)
                if (!t.resolved && !t.dead) {
                    if (resolveHost(t.host, t.port, t.addr)) t.resolved = true;
                    else t.dead = true;
                    resolvedOne = true;
                    break;
                }
            if (!resolvedOne && bootIdx < sizeof kDhtBootstrap / sizeof kDhtBootstrap[0]) {
                sockaddr_in a;
                if (resolveHost(kDhtBootstrap[bootIdx].host, kDhtBootstrap[bootIdx].port, a))
                    addNode(nullptr, a.sin_addr.s_addr, kDhtBootstrap[bootIdx].port);
                ++bootIdx;
            }
            if (quit) break;

            LightLock_Lock(&lock);
            int connected = connectedCount();
            size_t knownCount = known.size();
            bool meta = haveMeta;
            LightLock_Unlock(&lock);
            bool hungry = connected < 6 || !meta;

            // Trackers.
            for (UdpTracker& t : trackersU) {
                if (!t.resolved) continue;
                if (t.stage == 0 && now >= t.nextAt) {
                    t.stage = 1;
                    t.tries = 0;
                    trackerSend(fd, t, now);
                } else if (t.stage != 0 && now - t.sentAt > 4000) {
                    if (t.tries < 3) trackerSend(fd, t, now);
                    else {
                        t.stage = 0;
                        t.nextAt = now + 300000;
                    }
                }
            }

            // DHT lookup for peers of this torrent.
            for (auto it = inflight.begin(); it != inflight.end();)
                it = now - it->second.at > 3000 ? inflight.erase(it) : std::next(it);
            if (lookupDone && hungry && now - lookupDoneAt > (knownCount < 30 ? 30000 : 120000)) {
                for (DhtNode& n : nodes) n.queried = false;
                lookupDone = false;
                queries = 0;
            }
            if (!lookupDone && !nodes.empty()) {
                std::vector<size_t> order(nodes.size());
                for (size_t i = 0; i < order.size(); ++i) order[i] = i;
                size_t consider = std::min<size_t>(order.size(), 24);
                std::partial_sort(order.begin(), order.begin() + consider, order.end(),
                                  [&](size_t a, size_t b) { return memcmp(nodes[a].dist, nodes[b].dist, 20) < 0; });
                bool pending = false;
                for (size_t k = 0; k < consider && inflight.size() < 8 && queries < 250; ++k) {
                    DhtNode& n = nodes[order[k]];
                    if (n.queried) continue;
                    pending = true;
                    n.queried = true;
                    ++queries;
                    uint16_t t = nextT++;
                    inflight[t] = {order[k], now};
                    std::string tid;
                    put16(tid, t);
                    std::string q = "d1:ad2:id20:" + std::string((const char*)nodeId, 20) + "9:info_hash20:" +
                                    std::string((const char*)hash, 20) + "e1:q9:get_peers2:roi1e1:t2:" + tid + "1:y1:qe";
                    sockaddr_in to;
                    memset(&to, 0, sizeof to);
                    to.sin_family = AF_INET;
                    to.sin_addr.s_addr = n.ip;
                    to.sin_port = htons(n.port);
                    udpSend(fd, to, q);
                }
                for (size_t k = 0; k < consider && !pending; ++k) pending = !nodes[order[k]].queried;
                if (!pending && inflight.empty()) {
                    lookupDone = true;
                    lookupDoneAt = now;
                    // Keep the closest nodes for the next round.
                    std::sort(nodes.begin(), nodes.end(), [](const DhtNode& a, const DhtNode& b) { return memcmp(a.dist, b.dist, 20) < 0; });
                    if (nodes.size() > 200) nodes.resize(200);
                    inflight.clear();
                }
            }

            pollfd pf;
            pf.fd = fd;
            pf.events = POLLIN;
            pf.revents = 0;
            poll(&pf, 1, 100);
            for (int round = 0; round < 64; ++round) {
                sockaddr_in from;
                socklen_t fromLen = sizeof from;
                int n = recvfrom(fd, buf, sizeof buf, 0, (sockaddr*)&from, &fromLen);
                if (n <= 0) break;
                const uint8_t* d = (const uint8_t*)buf;
                if (buf[0] == 'd') {  // DHT
                    BValue msg;
                    if (!bdecode(buf, n, msg) || msg["y"].str() != "r") continue;
                    const std::string& t = msg["t"].str();
                    if (t.size() != 2) continue;
                    auto it = inflight.find(rd16((const uint8_t*)t.data()));
                    if (it == inflight.end()) continue;
                    inflight.erase(it);
                    const BValue& r = msg["r"];
                    const std::string& compact = r["nodes"].str();
                    for (size_t i = 0; i + 26 <= compact.size(); i += 26) {
                        uint32_t ip;
                        memcpy(&ip, compact.data() + i + 20, 4);
                        addNode((const uint8_t*)compact.data() + i, ip, rd16((const uint8_t*)compact.data() + i + 24));
                    }
                    if (r["values"].isList()) {
                        LightLock_Lock(&lock);
                        for (const BValue& v : r["values"].list) addCompactPeers(v.str());
                        LightLock_Unlock(&lock);
                    }
                    continue;
                }
                if (n < 8) continue;
                uint32_t action = rd32(d), tid = rd32(d + 4);
                for (UdpTracker& t : trackersU) {
                    if (t.stage == 0 || t.tid != tid) continue;
                    if (action == 0 && t.stage == 1 && n >= 16) {
                        t.conn = rd64(d + 8);
                        t.stage = 2;
                        t.tries = 0;
                        trackerSend(fd, t, now);
                    } else if (action == 1 && t.stage == 2 && n >= 20) {
                        uint32_t interval = rd32(d + 8);
                        LightLock_Lock(&lock);
                        addCompactPeers(std::string(buf + 20, n - 20));
                        LightLock_Unlock(&lock);
                        t.stage = 0;
                        u64 wait = std::min<uint32_t>(std::max<uint32_t>(interval, 120), 1800) * 1000ULL;
                        if (hungry) wait = 60000;
                        t.nextAt = now + wait;
                    } else {
                        t.stage = 0;
                        t.nextAt = now + 300000;
                    }
                    break;
                }
            }
        }
        closesocket(fd);
    }

    // ---- discovery: HTTP(S) trackers ----

    static int curlAbort(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<Impl*>(user)->quit ? 1 : 0;
    }
    static size_t curlWrite(char* data, size_t size, size_t nmemb, void* user) {
        std::string* s = static_cast<std::string*>(user);
        if (s->size() > 512 * 1024) return 0;
        s->append(data, size * nmemb);
        return size * nmemb;
    }

    void httpRun() {
        std::vector<std::string> urls;
        for (const std::string& u : trackers)
            if (u.compare(0, 7, "http://") == 0 || u.compare(0, 8, "https://") == 0) urls.push_back(u);
        std::vector<u64> nextAt(urls.size(), 0);
        while (!quit && !urls.empty()) {
            for (size_t i = 0; i < urls.size() && !quit; ++i) {
                u64 now = nowMs();
                if (now < nextAt[i]) continue;
                LightLock_Lock(&lock);
                int64_t left = haveMeta ? fileLen : 1 << 30;
                bool hungry = connectedCount() < 6 || !haveMeta;
                LightLock_Unlock(&lock);
                std::string url = urls[i] + (urls[i].find('?') == std::string::npos ? "?" : "&") +
                                  "info_hash=" + urlEncode(hash, 20) + "&peer_id=" + urlEncode(peerId, 20) +
                                  "&port=" + std::to_string(kOurPort) + "&uploaded=0&downloaded=0&left=" +
                                  std::to_string(left) + "&compact=1&numwant=100&event=started";
                std::string body;
                CURL* c = curl_easy_init();
                if (!c) break;
                curl_easy_setopt(c, CURLOPT_URL, url.c_str());
                curl_easy_setopt(c, CURLOPT_USERAGENT, APP_NAME "/0.3");
                curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
                curl_easy_setopt(c, CURLOPT_CAINFO, "romfs:/cacert.pem");
                curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
                curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
                curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curlAbort);
                curl_easy_setopt(c, CURLOPT_XFERINFODATA, this);
                CURLcode rc = curl_easy_perform(c);
                curl_easy_cleanup(c);
                BValue resp;
                u64 wait = 300000;
                if (rc == CURLE_OK && bdecode(body.data(), body.size(), resp) && resp.isDict()) {
                    LightLock_Lock(&lock);
                    const BValue& p = resp["peers"];
                    if (p.isStr()) addCompactPeers(p.str());
                    else
                        for (const BValue& e : p.list) {
                            in_addr a;
                            if (inet_pton(AF_INET, e["ip"].str().c_str(), &a) == 1) addPeer(a.s_addr, (uint16_t)e["port"].num());
                        }
                    LightLock_Unlock(&lock);
                    int64_t interval = resp["interval"].num(1800);
                    wait = (u64)std::min<int64_t>(std::max<int64_t>(interval, 120), 1800) * 1000;
                    if (hungry) wait = 60000;
                }
                nextAt[i] = nowMs() + wait;
            }
            for (int k = 0; k < 10 && !quit; ++k) svcSleepThread(100000000LL);
        }
    }

    static void engineMain(void* a) { static_cast<Impl*>(a)->engineRun(); }
    static void udpMain(void* a) { static_cast<Impl*>(a)->udpRun(); }
    static void httpMain(void* a) { static_cast<Impl*>(a)->httpRun(); }

    ~Impl() {
        for (auto& kv : partial) free(kv.second.data);
        for (auto& kv : cache) free(kv.second.data);
    }
};

// ---------------------------------------------------------------- the stream --

TorrentStream::TorrentStream() { LightLock_Init(&life_); }
TorrentStream::~TorrentStream() { close(); }

static Thread startThread(ThreadFunc f, void* arg, size_t stack, int prio) {
    // The system core keeps core 0 free for decoding; fall back to core 0.
    Thread t = threadCreate(f, arg, stack, prio, 1, false);
    if (!t) t = threadCreate(f, arg, stack, prio, 0, false);
    return t;
}

bool TorrentStream::open(const std::string& magnet, std::string& err, const volatile bool* cancel) {
    close();
    pos_ = 0;
    size_ = 0;
    waiting_ = false;

    Impl* d = new Impl();
    d->owner = this;
    LightLock_Init(&d->lock);
    CondVar_Init(&d->cond);

    bool haveHash = false;
    size_t q = magnet.find('?');
    std::string query = q == std::string::npos ? "" : magnet.substr(q + 1);
    for (size_t start = 0; start <= query.size();) {
        size_t amp = query.find('&', start);
        if (amp == std::string::npos) amp = query.size();
        std::string part = query.substr(start, amp - start);
        start = amp + 1;
        size_t eq = part.find('=');
        if (eq == std::string::npos) continue;
        std::string key = part.substr(0, eq), val = urlDecode(part.substr(eq + 1));
        if (key == "xt" && val.compare(0, 9, "urn:btih:") == 0) haveHash = parseInfoHash(val.substr(9), d->hash);
        else if (key == "tr") d->trackers.push_back(val);
        else if (key == "so" && !val.empty() && isdigit((unsigned char)val[0])) d->wantFile = atoi(val.c_str());
    }
    if (!haveHash) {
        delete d;
        err = "bad torrent link";
        return false;
    }
    for (const char* t : kDefaultTrackers) d->trackers.push_back(t);
    memcpy(d->peerId, "-S3D030-", 8);
    for (int i = 8; i < 20; ++i) d->peerId[i] = (uint8_t)('0' + rnd32() % 10);
    LightLock_Lock(&life_);
    d_ = d;
    LightLock_Unlock(&life_);

    d->engineThread = startThread(Impl::engineMain, d, 64 * 1024, 0x2F);
    d->udpThread = startThread(Impl::udpMain, d, 64 * 1024, 0x30);
    d->httpThread = startThread(Impl::httpMain, d, 64 * 1024, 0x30);
    if (!d->engineThread || !d->udpThread) {
        close();
        err = "couldn't start the torrent threads";
        return false;
    }

    u64 start = osGetTime();
    LightLock_Lock(&d->lock);
    while (!d->fileReady && !d->failed && !(cancel && *cancel) && osGetTime() - start < kOpenTimeoutMs)
        CondVar_WaitTimeout(&d->cond, &d->lock, 200000000LL);
    bool ready = d->fileReady && !d->failed;
    std::string why = d->error;
    size_t knownPeers = d->known.size();
    int connected = d->connectedCount();
    LightLock_Unlock(&d->lock);

    if (!ready) {
        if (cancel && *cancel) err = "canceled";
        else if (!why.empty()) err = why;
        else if (knownPeers == 0) err = "no peers found for this torrent";
        else if (connected == 0) err = "found " + std::to_string(knownPeers) + " peers but couldn't connect to any";
        else err = "peers didn't send the torrent's file list";
        close();
        return false;
    }
    size_ = d->fileLen;
    return true;
}

void TorrentStream::close() {
    Impl* d = d_;
    if (!d) return;
    LightLock_Lock(&d->lock);
    d->quit = true;
    d->aborted = true;
    CondVar_Broadcast(&d->cond);
    LightLock_Unlock(&d->lock);
    for (Thread* t : {&d->engineThread, &d->udpThread, &d->httpThread})
        if (*t) {
            threadJoin(*t, U64_MAX);
            threadFree(*t);
            *t = nullptr;
        }
    LightLock_Lock(&life_);
    d_ = nullptr;
    LightLock_Unlock(&life_);
    delete d;
}

void TorrentStream::abort() {
    if (!d_) return;
    LightLock_Lock(&d_->lock);
    d_->aborted = true;
    CondVar_Broadcast(&d_->cond);
    LightLock_Unlock(&d_->lock);
}

int TorrentStream::read(uint8_t* buf, int size) {
    Impl* d = d_;
    if (!d || size <= 0) return d ? 0 : -1;
    LightLock_Lock(&d->lock);
    int result = -1;
    for (;;) {
        if (d->aborted || d->failed) break;
        int64_t pos = pos_;
        if (pos >= size_) { result = 0; break; }
        int64_t abs = d->fileOff + pos;
        int idx = (int)(abs / d->pieceLen);
        auto it = d->cache.find(idx);
        if (it != d->cache.end()) {
            int off = (int)(abs - (int64_t)idx * d->pieceLen);
            int64_t n = std::min<int64_t>({(int64_t)size, (int64_t)it->second.len - off, size_ - pos});
            memcpy(buf, it->second.data + off, (size_t)n);
            it->second.lastUse = ++d->useCounter;
            pos_ = pos + n;
            result = (int)n;
            break;
        }
        waiting_ = true;
        CondVar_WaitTimeout(&d->cond, &d->lock, 200000000LL);
    }
    waiting_ = false;
    LightLock_Unlock(&d->lock);
    return result;
}

int64_t TorrentStream::seek(int64_t pos) {
    if (!d_ || pos < 0 || pos > size_) return -1;
    LightLock_Lock(&d_->lock);
    pos_ = pos;
    LightLock_Unlock(&d_->lock);
    return pos;
}

int TorrentStream::bufferedAheadKB() {
    Impl* d = d_;
    if (!d || !d->pieceLen) return 0;
    LightLock_Lock(&d->lock);
    int64_t abs = d->fileOff + pos_;
    int64_t end = d->fileOff + size_;
    int64_t bytes = 0;
    for (int idx = (int)(abs / d->pieceLen);; ++idx) {
        auto it = d->cache.find(idx);
        if (it == d->cache.end()) break;
        int64_t pieceStart = (int64_t)idx * d->pieceLen;
        int64_t from = std::max(abs, pieceStart), to = std::min(end, pieceStart + it->second.len);
        if (to > from) bytes += to - from;
        if (to >= end) break;
    }
    LightLock_Unlock(&d->lock);
    return (int)(bytes / 1024);
}

std::string TorrentStream::error() {
    if (!d_) return "";
    LightLock_Lock(&d_->lock);
    std::string e = d_->error;
    LightLock_Unlock(&d_->lock);
    return e;
}

std::string TorrentStream::status() {
    LightLock_Lock(&life_);
    Impl* d = d_;
    if (!d) {
        LightLock_Unlock(&life_);
        return "";
    }
    LightLock_Lock(&d->lock);
    int connected = d->connectedCount();
    size_t knownPeers = d->known.size();
    bool meta = d->haveMeta;
    int64_t got = 0;
    if (meta) got = d->metaSize;
    int metaPct = 0;
    if (!meta && !d->metaGot.empty()) {
        size_t have = 0;
        for (uint8_t g : d->metaGot) have += g;
        metaPct = (int)(have * 100 / d->metaGot.size());
    }
    int speed = d->speedKBs;
    LightLock_Unlock(&d->lock);
    LightLock_Unlock(&life_);
    (void)got;
    char buf[128];
    if (!meta) {
        if (knownPeers == 0) snprintf(buf, sizeof buf, "Torrent: looking for peers...");
        else if (connected == 0) snprintf(buf, sizeof buf, "Torrent: connecting to peers (%u found)...", (unsigned)knownPeers);
        else snprintf(buf, sizeof buf, "Torrent: getting the file list (%d peers, %d%%)...", connected, metaPct);
    } else {
        snprintf(buf, sizeof buf, "Torrent: %d peers, %d KB/s", connected, speed);
    }
    return buf;
}
