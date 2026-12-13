# webp2p

A small signaling server for a peer-to-peer WebRTC mesh, and the static client
that runs on top of it. Rooms hold several people. Chat text and map moves
travel directly between browsers over WebRTC DataChannels. The server never
sees a message.

The server does two jobs and nothing else:

1. Hand out short-lived TURN credentials over `GET /turn-creds`, computed from
   the secret coturn shares.
2. Relay the WebRTC handshake (offers, answers, ICE candidates) over a
   WebSocket, and track who is in each room.

Everything after the handshake is peer to peer. A full mesh: in a room of N
people each browser holds N-1 peer connections. coturn only relays traffic for a
pair of peers that cannot reach each other directly.

This is the demo for the article [Browsers Talking Directly](../). It carries
two apps on one transport: a chat page and a shared tabletop map. The published
page points at a live signaling server, so it works without any setup. The rest
of this file is for running your own.

# Prerequisites

- A C toolchain, libwebsockets, and OpenSSL. On Debian or Ubuntu:

  ```
  sudo apt install -y build-essential libssl-dev libwebsockets-dev
  ```

- coturn, for the STUN and TURN relay. Run it in `use-auth-secret` mode with a
  `static-auth-secret`. The server signs credentials with that same secret, so
  coturn accepts them without a shared user database.
- A way to serve `static/` over HTTPS. A browser refuses `ws://` from an HTTPS
  page, so once the page is HTTPS the signaling host needs HTTPS too, usually a
  reverse proxy that terminates TLS and forwards to the server on localhost.

# Building

```
make
```

`make install` copies the binary to `/usr/local/bin/webp2p-server`. `make
clean` removes the build. Set `PREFIX` to install elsewhere.

# Running

The server reads its configuration from the environment. Nothing is compiled
in.

| Variable        | Required | Default     | Meaning                                              |
|-----------------|----------|-------------|------------------------------------------------------|
| `TURN_SECRET`   | yes      | --          | coturn `static-auth-secret`. Signs the credentials.  |
| `TURN_URL`      | yes      | --          | TURN URL handed to clients, e.g. `turn:turn.example:3478`. |
| `TURNS_URL`     | no       | (none)      | TURNS (TLS) URL, e.g. `turns:turn.example:5349`. Offered with `TURN_URL` under one credential. |
| `STUN_URL`      | no       | (none)      | STUN URL, e.g. `stun:turn.example:3478`.             |
| `ALLOW_ORIGINS` | yes      | --          | Comma-separated origin allowlist for CORS and the WebSocket origin check, e.g. `https://you.github.io`. |
| `TURN_TTL`      | no       | `3600`      | Credential lifetime in seconds.                      |
| `WEBP2P_BIND`   | no       | `127.0.0.1` | Address to bind. Keep it on localhost behind a proxy. |
| `WEBP2P_PORT`   | no       | `8080`      | Port to bind.                                        |
| `REQUIRE_ROOM_KEY` | no    | `0`         | When set, a room cannot be opened with an empty key. See Room secrets. |

For a quick test by hand:

```
export TURN_SECRET="your-coturn-static-auth-secret"
export TURN_URL="turn:turn.example:3478"
export STUN_URL="stun:turn.example:3478"
export ALLOW_ORIGINS="https://you.github.io"
./server
```

Then set `SIGNAL_ORIGIN` at the top of `static/transport.js` to your signaling
host and serve `static/` from an origin that appears in `ALLOW_ORIGINS`.

# Launch order

1. Start coturn with a `static-auth-secret`.
2. Start the server with that same secret in `TURN_SECRET` and your coturn URLs
   in `TURN_URL` and `STUN_URL`. Put a reverse proxy in front for TLS, or test
   over plain HTTP on localhost.
3. Set `SIGNAL_ORIGIN` in `static/transport.js` and serve `static/`.
4. Open the chat page in two browsers and join the same room. The roster marks a
   peer once its DataChannel opens, and a line typed in one window appears in the
   other. Open `map.html` to drag shared tokens in the same room.

To confirm the relay works, fetch credentials through the proxy from an allowed
origin. A JSON `iceServers` object means the server, proxy, and coturn secret
all agree:

```
curl -H "Origin: https://you.github.io" https://your-signaling-host/turn-creds
```

A request with no allowed `Origin` gets a 403 and no credential, which is the
point: the credential is minted only for a page served from an allowed origin.

# The client

`static/transport.js` is the reusable spine. It owns the signaling socket, the
mesh, and the presence roster, and exposes a `webp2p` object. It knows nothing
about any app. Every DataChannel message is a small JSON envelope tagged with a
channel, and the transport dispatches by channel.

On top of it sit the apps:

- `chatui.js` is the chat app as a reusable component: a message log and a
  composer on the `chat` channel. `index.html` with `chat.js` is the chat page,
  which adds the join gate, roster, and status pill.
- `map.html` with `map.js` is a grid of tokens everyone can drag, built on the
  host-authoritative helper in `hoststate.js`. It mounts the same chat component
  beneath the board, so a room can talk while it plays.

Any other app registers its own channels the same way, with no change to the
server.

# Room secrets

By default a room is open: anyone who loads the client from an allowed origin
and knows the room name is in. To close a room, give it a secret. The first
client in a room sets the room's key, and every later client must present the
same key or the server refuses the socket. When the room empties the key is
forgotten, so the next first client sets it again.

The key rides the URL fragment, not the query string, so it stays out of the
page host's logs and `Referer` headers:

```
https://your-page/#room=standup&key=4f9c2a
```

The client reads `key` from the fragment and sends it to the signaling server
with the room. Share the full link out of band with the people you want in the
room. Set `REQUIRE_ROOM_KEY=1` on the server to forbid opening any room with an
empty key, so every room must be closed.

This stops another participant from joining on the name alone. It does not
defend against a compromised signaling server, which brokers every connection
and sees the key. Defending against the server itself would need end-to-end
authentication between peers, which is not built.

# Internal Architecture

The server keeps a fixed array of client slots. Each slot holds the WebSocket
handle, an assigned id, the room name, the nickname, a ring buffer of outbound
messages, and a token bucket for rate limiting.

Room and nickname arrive as query arguments on the WebSocket URL
(`?room=lobby&name=jon`). The server keeps only letters, digits, dash,
underscore, and space, and caps the length. That lets it build every JSON
message from already-safe strings without a JSON escaper: no quote, brace, or
control character can reach the hand-built JSON.

Messages the server generates: `welcome` (your id, to you), `roster` (everyone
already in the room, to you), `peer-joined` and `peer-left` (to the room).
Messages it relays without reading: `offer`, `answer`, `ice`, each broadcast to
every other socket in the room. The browser ignores any whose `to` field is not
its own id. The server never inspects the body, so it cannot misroute a
handshake or read a chat message.

The newcomer is the only side that sends offers. On receiving the roster it
offers to each listed peer, and they answer. One initiator per pair, so two
offers never collide.

# Bugs, Missing Features

- No chat history. The server holds no messages, so a late joiner sees only what
  is sent after it arrives. This is a property of the P2P design, not a server
  bug.
- A room has no owner and no moderation. Anyone who knows the name, and the room
  secret when one is set, is in. See Room secrets.
- Map state is saved only to the host's own IndexedDB, so a room reopened in a
  different browser starts empty.
- The client slot array and per-room membership are linear scans. Fine for tens
  of people, which is the intended scale.
- On some libwebsockets versions the server ignores `WEBP2P_BIND` and listens on
  all interfaces. Rather than trust the bind, the server probes the address at
  startup and refuses to run when it finds the port already open on a wildcard
  listener. Keep the service port closed at the firewall so only the reverse
  proxy reaches it.
