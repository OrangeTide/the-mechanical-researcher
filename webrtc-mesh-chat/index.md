---
title: "Browsers Talking Directly: WebRTC Peer-to-Peer with STUN and TURN"
date: 2026-12-13
abstract: "A browser-to-browser WebRTC DataChannel mesh where STUN and TURN exist only to get through NAT and the signaling server never sees a message. One reusable transport carries two apps: a chat widget and a shared tabletop map. The property that the server reads nothing is what makes it private, scalable, and generic at once, and a security audit shows where that property stops."
category: networking
license: CC0-1.0
---

## Introduction

Two people open a web page and start typing to each other. The text goes from
one browser straight to the other. No server in the middle stores it, reads it,
or even relays it in the usual case. That is the shape of a WebRTC peer-to-peer
app, and this article is about building one and living with the consequences.

WebRTC gives a browser a direct data path to another browser. But a browser
cannot open that path alone. It does not know the other browser's address, it
sits behind a NAT that rewrites its address, and it has no way to hand the first
packet to a peer it has never met. So a WebRTC connection needs three helpers
before the two sides can talk:

1. Signaling. A channel to swap the opening offer and answer, and the network
   candidates each side gathers. The two peers have no path to each other yet,
   so something they can both reach has to carry this handshake.
2. STUN. A way for a browser to learn its own public address, the one a NAT
   presents to the world, so it can tell the other side where to send packets.
3. TURN. A relay for the case where no direct path exists at all, because the
   NATs or firewalls on both ends refuse every candidate.

The interesting design choice is how little the server has to do. It carries the
handshake and hands out relay credentials, and that is all. It never sees a
DataChannel message. That one property runs through the whole project, so it is
worth saying plainly up front what it buys and, later, what it does not.

This is the demo for the ideas below: a signaling server in about 650 lines of
C, a reusable client transport, and two apps on top of it. The Source ZIP button
at the top of this page holds the code, and the [live demo](#demo) runs a copy.

## Abstract

webp2p is a signaling server and a static client. The server does two jobs. It
hands out short-lived TURN credentials over `GET /turn-creds`, and it relays the
WebRTC handshake over a WebSocket while tracking who is in each room. Everything
after the handshake is a full mesh of WebRTC DataChannels: in a room of N people
each browser holds N-1 connections, and application data rides them peer to
peer. The server never reads that data.

The client splits into a transport and the apps built on it. `transport.js` owns
the signaling socket, the mesh, and the presence roster, and exposes a small
`webp2p` object. It knows nothing about any particular app. Every DataChannel
message is a JSON envelope tagged with a channel, and the transport dispatches
by channel. Chat is one app on this spine, rebuilt as a reusable component. A
shared tabletop map is a second app, with host-authoritative state and
late-joiner sync, that reuses the same transport and the same mesh without
changing the server.

The claim to test is that keeping the server ignorant of content is what makes
the design private, cheap to run, and able to carry any app at once. A security
audit of the spike, included below, shows where that claim holds and the three
places it stops.

## Findings

### Three Hosts, Three Jobs

<img src="arch.svg" alt="Architecture diagram: three browsers in one room are joined pairwise by WebRTC DataChannels forming a full mesh. Each browser holds a dashed WSS link to the signaling server, which also serves GET /turn-creds. The signaling server shares a secret with coturn. A dotted line from a browser to coturn is used only when NAT blocks the direct path.">

Three hosts carry the system, and each does one job. The page host serves the
HTML, CSS, and client JavaScript over HTTPS. Any static host does: GitHub Pages,
GitLab Pages, a plain directory behind a web server. The signaling server
relays the handshake and mints credentials. coturn provides STUN and TURN. In
the demo the signaling server and coturn share a box, but the two roles stay
separate in the code because they could run apart.

The browser fetches TURN credentials from the signaling server, opens a
WebSocket to it to swap handshakes, then connects to the other people in the
room directly. After that the WebSocket sits idle except for presence events.
The data path does not touch any server.

The signaling server binds plain HTTP on localhost, and a reverse proxy
terminates TLS in front of it. A page served over HTTPS cannot open a plain
`ws://` or fetch plain `http://`, so the signaling host needs its own
certificate, separate from the page host's. Keeping TLS in the proxy rather than
the daemon means no long-running network service holds a readable copy of the
private key.

### STUN and TURN: Two Jobs, Often Confused

STUN and TURN travel together in the credentials, and both deal with NAT, so
they are easy to run together in one's head. They do different jobs.

STUN answers one question: what is my public address? A browser asks a STUN
server, which simply reports the address and port it saw the request come from.
Armed with that, two peers behind ordinary NATs can usually open a direct path
by each telling the other where to aim. STUN carries no user traffic. It is a
cheap lookup, and a public STUN server costs its operator almost nothing.

TURN is the fallback for when no direct path exists. Some NATs and firewalls
refuse every direct candidate, so the two peers relay through a TURN server that
both can reach. Unlike STUN, TURN carries every byte of the session. It costs
bandwidth, so a TURN server guards access with credentials and quotas.

| | STUN | TURN | TURNS |
|---|---|---|---|
| Job | report a peer's public address | relay traffic a peer cannot send directly | the same, over TLS on 5349 |
| Carries user data | no | yes | yes |
| Cost to operator | negligible | bandwidth per session | bandwidth per session |
| Needs credentials | no | yes | yes |
| When it is the one that connects | most ordinary NATs | symmetric NAT, strict firewall | networks that block UDP and plain ports but allow TLS out on 5349 |

The `turns:` entry on port 5349 earns its keep more often than it looks. Many
corporate and mobile networks block UDP and the plain 3478 port but let a TLS
connection out on 5349, where it reads as ordinary HTTPS. On those networks the
`turns:` candidate is the one that connects. The server offers it alongside
`turn:` under one credential whenever `TURNS_URL` is set.

The credential itself is short-lived. coturn's `use-auth-secret` mode accepts a
username of the form `<expiry>:guest` with a password that is the base64 of
HMAC-SHA1 over that username, keyed by a secret coturn and the signaling server
share. The server computes one on each request:

```c
snprintf(out_user, user_sz, "%ld:guest", (long)(time(NULL) + cfg.turn_ttl));
HMAC(EVP_sha1(), cfg.turn_secret, strlen(cfg.turn_secret),
     (unsigned char *)out_user, strlen(out_user), digest, &digest_len);
EVP_EncodeBlock((unsigned char *)out_pass, digest, digest_len);
```

coturn recomputes the same HMAC and checks it, so there is no shared user
database. A one-hour TTL is plenty. The credential is public the moment a
browser holds it, and the quotas cap what a leaked one can do, but a short life
closes the window.

### The Mesh

After the handshake every pair of peers holds its own DataChannel. A room of N
people is a full mesh of N-1 connections per browser. One DataChannel per peer
carries every app's envelopes.

The join is ordered so that offers never collide. The newcomer is the only side
that sends offers. When it joins, the server sends it the roster of everyone
already there, and it offers to each of them; they answer. One initiator per
pair. A peer already in the room does nothing until the newcomer's offer
arrives.

A mesh on data is fine for tens of people, which is the intended scale. The
warning is for anyone tempted to add audio or video later. Text over a mesh is
nothing. Media over a ten-person mesh is each person sending nine streams at
once, which saturates a home uplink and a TURN relay fast. The cost of a mesh
grows with the square of the room, and media is where that bites. The widget is
text and small state by design.

### One Transport, Many Apps

The client is split along a single seam. `transport.js` holds the mesh, the
presence roster, the signaling socket, and the envelope dispatch. It exposes a
narrow API and nothing about any app:

```
webp2p.join(room, name)            connect and enter a room
webp2p.send(channel, payload)      broadcast an envelope to every peer
webp2p.sendTo(id, channel, payload) send to one peer, for a sync reply
webp2p.on(channel, handler)        register an app
webp2p.onPeer(join, leave)         presence
```

Every DataChannel message is a JSON envelope with a channel tag in its `c`
field. The transport reads only that tag and hands the envelope to whatever app
registered the channel. Chat stops being special. It is the app that registers
`chat`:

```js
webp2p.on("chat", (msg, fromId) => {
    const peer = webp2p.peers.get(fromId);
    addMessage(peer ? peer.name : "peer", msg.text, false);
});
```

The chat UI is a reusable component. The chat page mounts one, and so does the
map page, which puts a chat log under the board so a room can talk while it
plays. A new app registers its own channels and never touches WebRTC. The server
does not change at all, because it never reads the envelopes in the first place.

### The Server Never Sees a Message

That last point is the spine of the design, and it has three layers. The first
is the obvious one. The other two are why the approach is worth the trouble.

**Privacy.** The server relays the handshake and reads none of the DataChannel
traffic. For chat, the messages never reach the relay host. For the map, the
board and token positions never reach it either. The property is not a feature
bolted onto one app. It holds for every app on the transport, because the
server's ignorance is structural: it relays `offer`, `answer`, and `ice` without
parsing them, and it has no code path that touches an envelope.

**Scalability.** Because peers talk directly, the server passes no user traffic
in the common case. It carries the handshake, a few hundred bytes, and then the
WebSocket goes idle. A box that never carries the payload serves far more rooms
than one that proxies every message, because its cost per room is a slot in an
array and an idle socket, not a share of bandwidth. The only time the operator
pays for traffic is the TURN fallback, for the fraction of peers that cannot
connect directly, and that cost is bounded by quotas.

**Generality.** A server that neither reads nor routes application data is not
tied to any application. The same signaling server and the same transport carry
chat, a shared map, or anything a reader cares to write, with no server-side
change and no new deployment. One generic relay stands behind many apps. The
work of a new app is all on the client, where the data already lives.

### The Hard Part: Late-Joiner State Sync

Chat has no state to miss. A late joiner simply sees messages from the moment it
arrives. A shared map is different. Someone who joins mid-game has to catch up to
a board they were not present to build. A full mesh has no natural place to keep
that state, so the app has to choose a model. There are three, in rising order
of robustness and cost.

| Model | How a joiner catches up | Conflict resolution | Cost | Fits |
|---|---|---|---|---|
| Host-authoritative | the host sends a snapshot, then live deltas | the host decides, by fiat | one trusted writer, host migration on leave | a tabletop with a natural arbiter |
| CRDT (Yjs) | state-vector exchange sends only the missing updates | automatic merge, no arbiter | a CRDT library and its memory | collaborative text, freeform drawing |
| Naive last-writer-wins | a joiner asks the lowest-id peer for a snapshot | per object, newest stamp wins | trivial to write, breaks on structural edits | independent objects only |

The map uses the host-authoritative model, and the transport ships a reference
helper for it in `hoststate.js`. One peer owns the canonical state. Others send
intents ("move goblin3 to 12,7"), the host turns each into a delta, applies it,
and broadcasts the delta to everyone. A joiner asks the host for a snapshot and
applies deltas only after the snapshot lands, so it never applies a change to a
board it has not yet received.

The host is the lowest peer id in the room. Ids are handed out in order, so the
lowest is the earliest joiner still present. That needs no election: every peer
computes it locally, and when the host leaves, the next lowest id promotes
itself and already holds the replica. The genuinely hard cases, a structural
edit like "delete all" or a layer reorder, are where a CRDT earns its
complexity, and the transport leaves the door open: a conflict-heavy app can run
Yjs over its own channel without disturbing anything else.

The transport bakes in none of these models. That is deliberate. Baking one in
would make the transport care about app state, which is exactly the property the
whole design avoids.

### Where "The Server Sees Nothing" Stops

The spike went through a security and privacy audit before this writeup. The
audit is the interesting part, because the findings are not a generic web
checklist. They map onto the architecture, and three of them mark the edges of
the central property. The server seeing nothing is real, and it is also narrower
than it first sounds.

**CORS is not access control.** The first finding was an open relay. The
`/turn-creds` handler set the CORS header against the allowlist but returned the
credential in the body regardless of origin. A browser honors CORS, so the app
worked. But `curl` ignores CORS entirely, so anyone could fetch a working TURN
credential and use coturn as an open relay within its quota. The fix is to gate
the body, not the header: return 403 unless the request carries an allowed
Origin.

```c
if (!allow) {
    lws_return_http_status(wsi, HTTP_STATUS_FORBIDDEN, NULL);
    return lws_http_transaction_completed(wsi);
}
```

But the honest follow-up is that this is a CSRF defense, not authentication. A
browser sends its Origin truthfully, so the gate stops a random page from
spending your relay. A non-browser client forges any Origin it likes and is
admitted. The real limits on a leaked credential are coturn's own quotas and the
short TTL, not the Origin check. It is worth knowing which control is doing the
work.

**Whoever controls signaling controls who you meet.** The server never reads a
message, but it still introduces the peers. The client once took its signaling
origin from a `?signal=` query argument with no gate. A crafted link could point
a victim's credential fetch and signaling socket at an attacker's server, which
could then broker the whole mesh and sit in the middle of it. The server reading
nothing does not help here, because the attack is upstream of the data path: it
decides who connects to whom. The fix ships the override off, so a production
page ignores `?signal=`, and the deploy forces it off.

That trust in the signaling host also bounds what a room secret can do. A room
is open by default: anyone who loads the client from an allowed origin and knows
the name is in, which is the open side of the Origin note and what feeds the
address exposure below. A room secret closes that. The first client in a room
sets a key, every later client must present the same key or the server refuses
the socket, and the key rides the URL fragment so it stays out of the page
host's logs and `Referer` headers. It is a bearer capability: whoever holds the
link gets in. But it closes the room against other clients, not against the
server. The signaling host brokers every connection and sees the key, so the
secret rests on the same trust as the rest. Defending against the server itself
would need end-to-end authentication between the peers, which this does not
attempt.

**Direct means your peers learn your address.** This is the sharpest edge.
"Peer to peer" means the packets go directly, which means each peer learns the
others' addresses. Joining a room hands every other participant your public IP,
and often your local-network IP as well, through the ICE candidates. The
signaling server seeing no message content does nothing to hide this, because
the exposure is the direct connection itself, not anything the server relays.
The audit accepted this as a known property, with a mitigation noted: forcing
`iceTransportPolicy: "relay"` makes peers exchange only relay candidates, hiding
the addresses behind TURN, at the cost of routing all traffic through the relay
and giving up the savings that made the mesh attractive. So privacy of content
and privacy of metadata pull in opposite directions, and the design buys the
first cheaply while the second costs real money.

Two findings were plain implementation bugs rather than architecture. A dumb
relay still needs bounds, or one sender floods every other peer's queue and one
source fills the slot array, so the server grew a per-room cap and a per-sender
token-bucket rate limit. And a token color that arrived from an untrusted peer
was written straight to `style.background`; a value like `url(https://attacker/x)`
turned every peer's render into a request to the attacker, a quiet presence
beacon. In a P2P app every peer renders data authored by untrusted peers, so the
input needs a guard at the sink:

```js
const HEX_COLOR = /^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6})$/;
const safeColor = (c) => (typeof c === "string" && HEX_COLOR.test(c)) ? c : "#888";
```

## Conclusion

The one decision that shapes everything is to keep the server ignorant. It
relays the handshake, hands out relay credentials, and reads nothing else. That
is what makes the design private, because no message reaches the relay. It is
what makes it cheap, because the server passes no traffic in the common case and
its cost per room is an idle socket. And it is what makes it generic, because a
server that never reads application data is not tied to any application, so one
relay stands behind chat, a shared map, and whatever comes next.

The audit keeps the claim honest. The server sees no message content, and that
property holds structurally across every app. But it does not make the room
anonymous: direct connection hands your address to your peers, and that is the
price of not relaying. It does not remove trust from the signaling server, which
still decides who you meet. And a relay that carries no data still needs the
ordinary guards against flooding and against rendering untrusted input. The
useful version of "the server never sees a message" is specific. It is a
statement about content, not about metadata or trust, and knowing exactly how
far it reaches is what lets you rely on it.

The demo carries chat and a shared map on one transport, with host-authoritative
state and late-joiner sync for the map. Both are a few hundred lines on top of a
transport that neither knows about. That is the test of the seam: a second app
that reuses the mesh, the presence, and the relay, and asks nothing new of the
server.

## Demo

The Source ZIP holds the C signaling server, the reusable transport, and both
apps. Its README covers the build, a coturn setup, and the launch order to run
your own.

A live copy runs here, pointed at a signaling server kept up for the article.
Open the [chat](demo/static/index.html) in two windows and join the same room,
or open the [map](demo/static/map.html) and drag a token. Two windows on the
same machine still make two peers, so the mesh forms between them. The code is
also browsable under `demo/static/`. The demo rooms are open, so anyone else in
the same room at the same time connects to you directly and sees your IP
address, which is the direct-connection property described above.

## Bugs, Missing Features

- No chat history. The server holds nothing, so a late joiner sees only what is
  sent after it arrives. A property of the P2P design, not a server bug.
- A room has no owner and no moderation. It is open by default, so anyone who
  knows the name is in; a room secret closes it against other clients, but not
  against the signaling server.
- Map state is saved only to the host's own IndexedDB, so a room reopened in a
  different browser starts empty. An always-on peer or opt-in server storage
  would lift that, at the cost of the no-storage property.
- The mesh cost grows with the square of the room, so the design stops well
  short of a crowd, and well short of audio or video.
