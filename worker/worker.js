// STREDS's server: a Cloudflare Worker.
//   GET  /v1/youtube                       -> {v, key, clientId, clientSecret}   YouTube's keys (the Worker's secrets)
// Watch party rooms (need a D1 database, binding DB): it only swaps addresses for a short code; no video, chat or
// show passes through it.
//
//   POST /v1/host  {v, name, addrs}        -> {code, key}               a room; the host polls it
//   POST /v1/poll  {code, key}             -> {guests: [{name, addrs}]} who joined (every 2 s; keeps the room alive)
//   POST /v1/join  {v, code, name, addrs}  -> {host: {name, addrs}}     404 if there's no such room
//   POST /v1/leave {code, key}             -> {}
//   GET  /                                 -> a line of text (to check it's up)
//
// addrs: ["ip:port", ...] (what STUN saw, then the console's own address on its Wi-Fi). Any number of guests.
// A room is gone 10 minutes after its host stops polling. Limits: 20 rooms an hour and 200 joins an hour per address.

const ROOM_IDLE = 600;        // seconds without a poll
const CODE_CHARS = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";  // (no 0/O, 1/I/L)

function json(o, status = 200) {
    return new Response(JSON.stringify(o), {status, headers: {"content-type": "application/json"}});
}
function randomText(n, chars) {
    const b = new Uint8Array(n);
    crypto.getRandomValues(b);
    let s = "";
    for (const x of b) s += chars[x % chars.length];
    return s;
}
function cleanAddrs(a) {
    if (!Array.isArray(a)) return [];
    return a.filter(x => typeof x === "string" && /^\d{1,3}(\.\d{1,3}){3}:\d{1,5}$/.test(x)).slice(0, 4);
}
function cleanName(n) {
    return (typeof n === "string" ? n : "3DS").replace(/[\x00-\x1f]/g, " ").slice(0, 24);
}
async function limited(env, ip, what, max, now) {
    const slot = Math.floor(now / 3600);
    const r = await env.DB.prepare("SELECT n FROM used WHERE what = ? AND slot = ?").bind(what + ":" + ip, slot).first();
    if (r && r.n >= max) return true;
    await env.DB.prepare("INSERT INTO used (what, slot, n) VALUES (?, ?, 1) ON CONFLICT(what, slot) DO UPDATE SET n = n + 1")
        .bind(what + ":" + ip, slot).run();
    return false;
}

export default {
    async fetch(request, env) {
        const url = new URL(request.url);
        if (request.method === "GET" && url.pathname === "/") return new Response("STREDS\n");
        // YouTube's keys for STREDS, downloaded once when the user agrees on the console. They live in this Worker's
        // secrets (Settings -> Variables and Secrets: YT_KEY, YT_CLIENT_ID, YT_CLIENT_SECRET), never in any file, so
        // they can be changed here without a new release.
        if (request.method === "GET" && url.pathname === "/v1/youtube") {
            if (!env.YT_KEY) return json({error: "not set up"}, 503);
            return json({v: 1, key: env.YT_KEY, clientId: env.YT_CLIENT_ID || "", clientSecret: env.YT_CLIENT_SECRET || ""});
        }
        if (!env.DB) return json({error: "watch party rooms aren't set up on this server"}, 503);
        if (request.method !== "POST" || !url.pathname.startsWith("/v1/")) return json({error: "not here"}, 404);
        let body;
        try {
            body = await request.json();
        } catch {
            return json({error: "not JSON"}, 400);
        }
        const now = Math.floor(Date.now() / 1000);
        const ip = request.headers.get("CF-Connecting-IP") || "?";
        const what = url.pathname.slice(4);
        // rooms nobody polls any more are removed now and then
        if (Math.random() < 0.1) {
            await env.DB.prepare("DELETE FROM guests WHERE code IN (SELECT code FROM rooms WHERE touched < ?)").bind(now - ROOM_IDLE).run();
            await env.DB.prepare("DELETE FROM rooms WHERE touched < ?").bind(now - ROOM_IDLE).run();
            await env.DB.prepare("DELETE FROM used WHERE slot < ?").bind(Math.floor(now / 3600) - 2).run();
        }
        if (what === "host") {
            if (body.v !== 1) return json({error: "this version of STREDS is not known here"}, 400);
            if (await limited(env, ip, "host", 20, now)) return json({error: "too many rooms from here this hour"}, 429);
            const key = randomText(24, CODE_CHARS);
            for (let k = 0; k < 8; k++) {
                const code = randomText(6, CODE_CHARS);
                const r = await env.DB.prepare("INSERT OR IGNORE INTO rooms (code, made, touched, host_key, host_name, host_addrs) VALUES (?, ?, ?, ?, ?, ?)")
                    .bind(code, now, now, key, cleanName(body.name), JSON.stringify(cleanAddrs(body.addrs))).run();
                if (r.meta.changes === 1) return json({code, key});
            }
            return json({error: "no free code, try again"}, 503);
        }
        if (what === "poll" || what === "leave") {
            const room = await env.DB.prepare("SELECT * FROM rooms WHERE code = ?").bind(String(body.code || "")).first();
            if (!room || room.host_key !== body.key) return json({error: "no such room"}, 404);
            if (what === "leave") {
                await env.DB.prepare("DELETE FROM guests WHERE code = ?").bind(room.code).run();
                await env.DB.prepare("DELETE FROM rooms WHERE code = ?").bind(room.code).run();
                return json({});
            }
            await env.DB.prepare("UPDATE rooms SET touched = ? WHERE code = ?").bind(now, room.code).run();
            const g = await env.DB.prepare("SELECT name, addrs FROM guests WHERE code = ? AND made > ? ORDER BY made DESC LIMIT 200")
                .bind(room.code, now - 120).all();
            return json({guests: (g.results || []).map(x => ({name: x.name, addrs: JSON.parse(x.addrs)}))});
        }
        if (what === "join") {
            if (body.v !== 1) return json({error: "this version of STREDS is not known here"}, 400);
            if (await limited(env, ip, "join", 200, now)) return json({error: "too many joins from here this hour"}, 429);
            const code = String(body.code || "").toUpperCase().replace(/[^A-Z0-9]/g, "");
            const room = await env.DB.prepare("SELECT * FROM rooms WHERE code = ? AND touched >= ?").bind(code, now - ROOM_IDLE).first();
            if (!room) return json({error: "no such room"}, 404);
            await env.DB.prepare("INSERT INTO guests (code, made, name, addrs) VALUES (?, ?, ?, ?)")
                .bind(code, now, cleanName(body.name), JSON.stringify(cleanAddrs(body.addrs))).run();
            return json({host: {name: room.host_name, addrs: JSON.parse(room.host_addrs)}});
        }
        return json({error: "not here"}, 404);
    },
};
