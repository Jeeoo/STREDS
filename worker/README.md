# STREDS's server (a Cloudflare Worker): YouTube's keys and watch party rooms

STREDS's watch parties work without this on the same Wi-Fi, and over the internet with codes (each console's
STUN address, typed by the other). This Worker adds **room codes**: the host gets a 6-letter code, guests type it,
and the Worker swaps everyone's addresses. Nothing else passes through it (no video, show, chat or reactions).
Any number of guests, no relay.

Files: `worker.js` (the Worker), `schema.sql` (its tables, as ONE line: the dashboard's D1 console joins what is
pasted into one line).

## YouTube's keys

`GET /v1/youtube` -> `{v: 1, key, clientId, clientSecret}`: what STREDS's YouTube needs, downloaded once on the
console when the user agrees. The values are the Worker's secrets `YT_KEY`, `YT_CLIENT_ID` and `YT_CLIENT_SECRET`
(Settings -> Variables and Secrets), not in this code. The rooms below aren't needed for it.

## Setting it up (Cloudflare dashboard, free plan)

1. Storage & Databases -> D1 -> Create a database, e.g. `s3ds-rooms`. Open it -> Console: paste `schema.sql`, run.
2. Workers & Pages -> Create -> a Worker (Hello World), name it e.g. `s3ds-rooms`. Deploy, then Edit code: replace
   everything with `worker.js`, Deploy.
3. The Worker -> Settings -> Bindings -> Add -> D1 database: variable name `DB`, the database from step 1.
4. Its address is `https://s3ds-rooms.<your subdomain>.workers.dev` (opening it shows "STREDS watch party
   rooms"). On the 3DS: Settings -> Watch party -> Rooms service: type that address.

## The requests

    POST /v1/host  {v:1, name, addrs}        -> {code, key}
    POST /v1/poll  {code, key}               -> {guests: [{name, addrs}]}   (the host, every 2 s)
    POST /v1/join  {v:1, code, name, addrs}  -> {host: {name, addrs}}       (404: no such room)
    POST /v1/leave {code, key}               -> {}

Rooms go 10 minutes after the host stops polling. Limits per address: 20 rooms and 200 joins an hour.
